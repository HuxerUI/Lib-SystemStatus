#if defined(__linux__) && !defined(__ANDROID__)

#include "../../../src/platform_backend.h"
#include "systemstatus_linux_internal.h"

#include <gio/gio.h>

#include <atomic>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

namespace huxerui::systemstatus::detail::linux_status {

namespace {

std::string Trim(std::string_view input) {
  std::size_t start = 0;
  while (start < input.size() &&
         (input[start] == ' ' || input[start] == '\t' || input[start] == '\r' || input[start] == '\n')) {
    ++start;
  }
  std::size_t end = input.size();
  while (end > start &&
         (input[end - 1] == ' ' || input[end - 1] == '\t' || input[end - 1] == '\r' ||
          input[end - 1] == '\n')) {
    --end;
  }
  return std::string(input.substr(start, end - start));
}

} // namespace

NetworkConnectivity MapGioConnectivity(int gio_connectivity) noexcept {
  switch (gio_connectivity) {
    case G_NETWORK_CONNECTIVITY_FULL:
      return NetworkConnectivity::Online;
    case G_NETWORK_CONNECTIVITY_LOCAL:
    case G_NETWORK_CONNECTIVITY_LIMITED:
    case G_NETWORK_CONNECTIVITY_PORTAL:
      return NetworkConnectivity::LocalOnly;
    default:
      return NetworkConnectivity::Offline;
  }
}

std::string ParseDefaultRouteInterface(std::string_view proc_net_route_contents) {
  std::istringstream stream{std::string(proc_net_route_contents)};
  std::string line;
  bool first = true;
  while (std::getline(stream, line)) {
    if (first) {
      first = false;
      continue;
    }
    std::istringstream cols(line);
    std::string iface;
    std::string destination;
    if (!(cols >> iface >> destination)) continue;
    if (destination == "00000000") {
      return iface;
    }
  }
  return {};
}

bool IsVpnInterfaceName(std::string_view iface) noexcept {
  return iface.starts_with("tun") || iface.starts_with("tap") || iface.starts_with("wg") ||
         iface.starts_with("ppp") || iface.starts_with("tailscale") || iface.starts_with("zt");
}

NetworkTransport ClassifyLinuxInterface(std::string_view iface, bool has_wireless_dir,
                                        std::string_view uevent_text,
                                        std::optional<int> arp_type) noexcept {
  if (iface.empty()) return NetworkTransport::None;
  if (has_wireless_dir || uevent_text.find("DEVTYPE=wlan") != std::string_view::npos) {
    return NetworkTransport::Wifi;
  }
  if (uevent_text.find("DEVTYPE=wwan") != std::string_view::npos || iface.starts_with("wwan") ||
      iface.starts_with("wwp")) {
    return NetworkTransport::Cellular;
  }
  if (iface.starts_with("wl")) return NetworkTransport::Wifi;
  if (iface.starts_with("en") || iface.starts_with("eth")) return NetworkTransport::Ethernet;
  if (IsVpnInterfaceName(iface)) return NetworkTransport::Other;
  if (arp_type && *arp_type == 1) return NetworkTransport::Ethernet;
  return NetworkTransport::Other;
}

PowerStatus ConvertUPowerSample(const UPowerSample& sample) noexcept {
  PowerStatus status;
  status.observed_at = std::chrono::steady_clock::now();
  status.is_power_saver = sample.power_saver;

  if (!sample.is_present) {
    status.source = PowerSource::External;
    status.battery_status = BatteryStatus::NoBattery;
    return status;
  }

  status.source = sample.on_battery ? PowerSource::Battery : PowerSource::External;
  if (sample.percentage >= 0.0 && sample.percentage <= 100.0) {
    status.battery_percent = SanitizeBatteryPercent(static_cast<int>(std::lround(sample.percentage)));
  }

  switch (sample.upower_state) {
    case 1:
      status.battery_status = BatteryStatus::Charging;
      status.source = PowerSource::External;
      break;
    case 2:
    case 6:
      status.battery_status = BatteryStatus::Discharging;
      status.source = PowerSource::Battery;
      break;
    case 3:
      status.battery_status = BatteryStatus::Discharging;
      break;
    case 4:
      status.battery_status = BatteryStatus::Full;
      status.source = PowerSource::External;
      break;
    case 5:
      status.battery_status = BatteryStatus::NotCharging;
      status.source = PowerSource::External;
      break;
    default:
      status.battery_status = BatteryStatus::Unknown;
      break;
  }
  return status;
}

PowerStatus ConvertSysfsSample(const SysfsSupplySample& sample,
                               std::optional<bool> power_saver) noexcept {
  PowerStatus status;
  status.observed_at = std::chrono::steady_clock::now();
  status.is_power_saver = power_saver;

  if (!sample.has_battery) {
    status.source = sample.has_mains ? PowerSource::External : PowerSource::Unknown;
    status.battery_status = BatteryStatus::NoBattery;
    return status;
  }

  const std::string text = Trim(sample.battery_status_text);
  if (text == "Charging") {
    status.battery_status = BatteryStatus::Charging;
    status.source = PowerSource::External;
  } else if (text == "Discharging") {
    status.battery_status = BatteryStatus::Discharging;
    status.source = PowerSource::Battery;
  } else if (text == "Full") {
    status.battery_status = BatteryStatus::Full;
    status.source = PowerSource::External;
  } else if (text == "Not charging") {
    status.battery_status = BatteryStatus::NotCharging;
    status.source = PowerSource::External;
  } else {
    status.battery_status = BatteryStatus::Unknown;
    if (sample.has_mains) {
      status.source = sample.mains_online ? PowerSource::External : PowerSource::Battery;
    }
  }

  status.battery_percent = SanitizeBatteryPercent(sample.battery_capacity);
  return status;
}

std::optional<bool> ParsePowerProfile(std::string_view profile) noexcept {
  if (profile.empty()) return std::nullopt;
  if (profile == "power-saver") return true;
  if (profile == "balanced" || profile == "performance") return false;
  return std::nullopt;
}

std::uint32_t ComputePortalInhibitFlags(bool keep_system, bool keep_display) noexcept {
  constexpr std::uint32_t kPortalSuspend = 4;
  constexpr std::uint32_t kPortalIdle = 8;
  std::uint32_t flags = 0;
  if (keep_system) flags |= kPortalSuspend;
  if (keep_display) flags |= (kPortalSuspend | kPortalIdle);
  return flags;
}

} // namespace huxerui::systemstatus::detail::linux_status

namespace huxerui::systemstatus::detail {

namespace {

std::string ReadSmallFile(const std::filesystem::path& path) {
  std::ifstream file(path);
  if (!file.is_open()) return {};
  std::ostringstream ss;
  ss << file.rdbuf();
  return ss.str();
}

NetworkStatus ReadLinuxNetworkStatus(GNetworkMonitor* monitor) {
  NetworkStatus status;
  status.observed_at = std::chrono::steady_clock::now();
  if (!monitor) return status;

  const gboolean available = g_network_monitor_get_network_available(monitor);
  if (!available) {
    status.connectivity = NetworkConnectivity::Offline;
    status.transport = NetworkTransport::None;
    status.is_vpn = false;
    status.is_metered = false;
    return status;
  }

  status.connectivity = linux_status::MapGioConnectivity(
      static_cast<int>(g_network_monitor_get_connectivity(monitor)));
  status.is_metered = g_network_monitor_get_network_metered(monitor) ? true : false;

  const std::string route_text = ReadSmallFile("/proc/net/route");
  const std::string default_iface = linux_status::ParseDefaultRouteInterface(route_text);
  bool has_vpn = linux_status::IsVpnInterfaceName(default_iface);

  std::error_code ec;
  if (!has_vpn && std::filesystem::exists("/sys/class/net", ec)) {
    for (const auto& entry : std::filesystem::directory_iterator("/sys/class/net", ec)) {
      const std::string name = entry.path().filename().string();
      if (linux_status::IsVpnInterfaceName(name)) {
        const std::string oper = ReadSmallFile(entry.path() / "operstate");
        if (oper.find("up") != std::string::npos || oper.find("unknown") != std::string::npos) {
          has_vpn = true;
          break;
        }
      }
    }
  }
  status.is_vpn = has_vpn;

  if (!default_iface.empty()) {
    const std::filesystem::path iface_dir = std::filesystem::path("/sys/class/net") / default_iface;
    const bool has_wireless = std::filesystem::exists(iface_dir / "wireless", ec);
    const std::string uevent = ReadSmallFile(iface_dir / "uevent");
    std::optional<int> arp_type;
    const std::string type_text = ReadSmallFile(iface_dir / "type");
    if (!type_text.empty()) {
      try {
        arp_type = std::stoi(type_text);
      } catch (...) {
      }
    }
    status.transport =
        linux_status::ClassifyLinuxInterface(default_iface, has_wireless, uevent, arp_type);
  } else {
    status.transport = NetworkTransport::Unknown;
  }

  return status;
}

std::optional<bool> QueryPowerProfilesSaver(GDBusConnection* system_bus) {
  if (!system_bus) return std::nullopt;
  const char* services[2][2] = {
      {"org.freedesktop.UPower.PowerProfiles", "/org/freedesktop/UPower/PowerProfiles"},
      {"net.hadess.PowerProfiles", "/net/hadess/PowerProfiles"},
  };
  for (const auto& svc : services) {
    GVariant* reply = g_dbus_connection_call_sync(
        system_bus, svc[0], svc[1], "org.freedesktop.DBus.Properties", "Get",
        g_variant_new("(ss)", svc[0], "ActiveProfile"), G_VARIANT_TYPE("(v)"),
        G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, nullptr);
    if (!reply) continue;
    GVariant* inner = nullptr;
    g_variant_get(reply, "(v)", &inner);
    std::optional<bool> saver;
    if (inner && g_variant_is_of_type(inner, G_VARIANT_TYPE_STRING)) {
      saver = linux_status::ParsePowerProfile(g_variant_get_string(inner, nullptr));
    }
    if (inner) g_variant_unref(inner);
    g_variant_unref(reply);
    if (saver.has_value()) return saver;
  }
  return std::nullopt;
}

std::optional<PowerStatus> QueryUPowerStatus(GDBusConnection* system_bus,
                                             std::optional<bool> power_saver) {
  if (!system_bus) return std::nullopt;
  GVariant* reply = g_dbus_connection_call_sync(
      system_bus, "org.freedesktop.UPower", "/org/freedesktop/UPower/devices/DisplayDevice",
      "org.freedesktop.DBus.Properties", "GetAll",
      g_variant_new("(s)", "org.freedesktop.UPower.Device"), G_VARIANT_TYPE("(a{sv})"),
      G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, nullptr);
  if (!reply) return std::nullopt;

  GVariant* dict = nullptr;
  g_variant_get(reply, "(@a{sv})", &dict);
  if (!dict) {
    g_variant_unref(reply);
    return std::nullopt;
  }

  linux_status::UPowerSample sample;
  sample.power_saver = power_saver;

  gboolean present = FALSE;
  if (g_variant_lookup(dict, "IsPresent", "b", &present)) {
    sample.is_present = present != FALSE;
  }
  guint32 state = 0;
  if (g_variant_lookup(dict, "State", "u", &state)) {
    sample.upower_state = state;
  }
  gdouble pct = -1.0;
  if (g_variant_lookup(dict, "Percentage", "d", &pct)) {
    sample.percentage = pct;
  }
  g_variant_unref(dict);
  g_variant_unref(reply);

  GVariant* on_bat_reply = g_dbus_connection_call_sync(
      system_bus, "org.freedesktop.UPower", "/org/freedesktop/UPower",
      "org.freedesktop.DBus.Properties", "Get",
      g_variant_new("(ss)", "org.freedesktop.UPower", "OnBattery"), G_VARIANT_TYPE("(v)"),
      G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, nullptr);
  if (on_bat_reply) {
    GVariant* val = nullptr;
    g_variant_get(on_bat_reply, "(v)", &val);
    if (val && g_variant_is_of_type(val, G_VARIANT_TYPE_BOOLEAN)) {
      sample.on_battery = g_variant_get_boolean(val) != FALSE;
    }
    if (val) g_variant_unref(val);
    g_variant_unref(on_bat_reply);
  }

  return linux_status::ConvertUPowerSample(sample);
}

PowerStatus ReadSysfsPowerStatus(std::optional<bool> power_saver) {
  linux_status::SysfsSupplySample sample;
  std::error_code ec;
  const std::filesystem::path root("/sys/class/power_supply");
  if (std::filesystem::exists(root, ec)) {
    for (const auto& entry : std::filesystem::directory_iterator(root, ec)) {
      const std::string type = ReadSmallFile(entry.path() / "type");
      if (type.find("Mains") != std::string::npos || type.find("USB") != std::string::npos) {
        sample.has_mains = true;
        const std::string online = ReadSmallFile(entry.path() / "online");
        if (online.find('1') != std::string::npos) sample.mains_online = true;
      } else if (type.find("Battery") != std::string::npos && !sample.has_battery) {
        sample.has_battery = true;
        sample.battery_status_text = ReadSmallFile(entry.path() / "status");
        const std::string cap = ReadSmallFile(entry.path() / "capacity");
        if (!cap.empty()) {
          try {
            sample.battery_capacity = std::stoi(cap);
          } catch (...) {
          }
        }
      }
    }
  }
  return linux_status::ConvertSysfsSample(sample, power_saver);
}

PowerStatus ReadLinuxPowerStatus(GDBusConnection* system_bus) {
  const auto saver = QueryPowerProfilesSaver(system_bus);
  if (auto upower = QueryUPowerStatus(system_bus, saver)) {
    return *upower;
  }
  return ReadSysfsPowerStatus(saver);
}

struct LinuxNetworkSignalContext {
  GNetworkMonitor* monitor = nullptr;
  NetworkCallback receiver;
  std::atomic<bool> active{true};
};

void OnLinuxNetworkChanged(GNetworkMonitor* monitor, gboolean, gpointer user_data) {
  auto* ctx = static_cast<LinuxNetworkSignalContext*>(user_data);
  if (!ctx || !ctx->active.load(std::memory_order_acquire)) return;
  if (ctx->receiver) {
    ctx->receiver(StatusResult<NetworkStatus>::Success(ReadLinuxNetworkStatus(monitor)));
  }
}

struct LinuxPowerSignalContext {
  GDBusConnection* system_bus = nullptr;
  PowerCallback receiver;
  std::atomic<bool> active{true};
};

void OnLinuxPowerPropertiesChanged(GDBusConnection*, const gchar*, const gchar*, const gchar*,
                                   const gchar*, GVariant*, gpointer user_data) {
  auto* ctx = static_cast<LinuxPowerSignalContext*>(user_data);
  if (!ctx || !ctx->active.load(std::memory_order_acquire)) return;
  if (ctx->receiver) {
    ctx->receiver(StatusResult<PowerStatus>::Success(ReadLinuxPowerStatus(ctx->system_bus)));
  }
}

class LinuxPlatformBackend final : public PlatformBackend {
public:
  LinuxPlatformBackend() {
    system_bus_ = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, nullptr);
    session_bus_ = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
  }

  ~LinuxPlatformBackend() override {
    ReleaseAllKeepAwake();
    if (session_bus_) g_object_unref(session_bus_);
    if (system_bus_) g_object_unref(system_bus_);
  }

  StatusResult<SystemStatusCapabilities> QueryCapabilities() override {
    SystemStatusCapabilities caps;
    GNetworkMonitor* monitor = g_network_monitor_get_default();
    caps.network.can_query = (monitor != nullptr);
    caps.network.can_subscribe = (monitor != nullptr);
    caps.network.reports_transport = (monitor != nullptr);
    caps.network.reports_metered = (monitor != nullptr);
    caps.network.reports_constrained = false;

    const bool has_sysfs = std::filesystem::exists("/sys/class/power_supply");
    const bool has_power = (system_bus_ != nullptr) || has_sysfs;
    caps.power.can_query = has_power;
    caps.power.can_subscribe = (system_bus_ != nullptr);
    caps.power.reports_source = has_power;
    caps.power.reports_battery_status = has_power;
    caps.power.reports_battery_percent = has_power;
    caps.power.reports_power_saver = QueryPowerProfilesSaver(system_bus_).has_value();

    const bool has_session_bus = (session_bus_ != nullptr);
    caps.keep_awake.supports_system = has_session_bus;
    caps.keep_awake.supports_display = has_session_bus;
    caps.keep_awake.requires_foreground = false;
    caps.keep_awake.releases_on_background = false;
    return StatusResult<SystemStatusCapabilities>::Success(caps);
  }

  StopOperation QueryNetworkStatus(std::function<void(StatusResult<NetworkStatus>)> completion) override {
    GNetworkMonitor* monitor = g_network_monitor_get_default();
    if (!monitor) {
      completion(StatusResult<NetworkStatus>::Failure(
          Error(StatusErrorCode::Unavailable, "GNetworkMonitor is unavailable.")));
      return {};
    }
    completion(StatusResult<NetworkStatus>::Success(ReadLinuxNetworkStatus(monitor)));
    return {};
  }

  StatusResult<StopOperation> StartNetworkMonitor(NetworkCallback receiver) override {
    GNetworkMonitor* monitor = g_network_monitor_get_default();
    if (!monitor) {
      return StatusResult<StopOperation>::Failure(
          Error(StatusErrorCode::Unavailable, "GNetworkMonitor is unavailable."));
    }
    auto ctx = std::make_shared<LinuxNetworkSignalContext>();
    ctx->monitor = monitor;
    ctx->receiver = std::move(receiver);
    const gulong handler_id =
        g_signal_connect(monitor, "network-changed", G_CALLBACK(OnLinuxNetworkChanged), ctx.get());

    if (ctx->receiver) {
      ctx->receiver(StatusResult<NetworkStatus>::Success(ReadLinuxNetworkStatus(monitor)));
    }

    return StatusResult<StopOperation>::Success([ctx, monitor, handler_id] {
      if (!ctx->active.exchange(false, std::memory_order_acq_rel)) return;
      if (handler_id != 0) g_signal_handler_disconnect(monitor, handler_id);
    });
  }

  StopOperation QueryPowerStatus(std::function<void(StatusResult<PowerStatus>)> completion) override {
    completion(StatusResult<PowerStatus>::Success(ReadLinuxPowerStatus(system_bus_)));
    return {};
  }

  StatusResult<StopOperation> StartPowerMonitor(PowerCallback receiver) override {
    if (!system_bus_) {
      return StatusResult<StopOperation>::Failure(
          Error(StatusErrorCode::Unavailable, "System D-Bus is unavailable for power monitoring."));
    }
    auto ctx = std::make_shared<LinuxPowerSignalContext>();
    ctx->system_bus = system_bus_;
    ctx->receiver = std::move(receiver);

    const guint upower_sub = g_dbus_connection_signal_subscribe(
        system_bus_, "org.freedesktop.UPower", "org.freedesktop.DBus.Properties", "PropertiesChanged",
        nullptr, nullptr, G_DBUS_SIGNAL_FLAGS_NONE, OnLinuxPowerPropertiesChanged, ctx.get(), nullptr);
    const guint profile_sub = g_dbus_connection_signal_subscribe(
        system_bus_, "org.freedesktop.UPower.PowerProfiles", "org.freedesktop.DBus.Properties",
        "PropertiesChanged", nullptr, nullptr, G_DBUS_SIGNAL_FLAGS_NONE, OnLinuxPowerPropertiesChanged,
        ctx.get(), nullptr);
    const guint hadess_sub = g_dbus_connection_signal_subscribe(
        system_bus_, "net.hadess.PowerProfiles", "org.freedesktop.DBus.Properties", "PropertiesChanged",
        nullptr, nullptr, G_DBUS_SIGNAL_FLAGS_NONE, OnLinuxPowerPropertiesChanged, ctx.get(), nullptr);

    if (ctx->receiver) {
      ctx->receiver(StatusResult<PowerStatus>::Success(ReadLinuxPowerStatus(system_bus_)));
    }

    GDBusConnection* bus = system_bus_;
    g_object_ref(bus);
    return StatusResult<StopOperation>::Success([ctx, bus, upower_sub, profile_sub, hadess_sub] {
      if (!ctx->active.exchange(false, std::memory_order_acq_rel)) return;
      if (upower_sub != 0) g_dbus_connection_signal_unsubscribe(bus, upower_sub);
      if (profile_sub != 0) g_dbus_connection_signal_unsubscribe(bus, profile_sub);
      if (hadess_sub != 0) g_dbus_connection_signal_unsubscribe(bus, hadess_sub);
      g_object_unref(bus);
    });
  }

  StopOperation SetKeepAwake(const KeepAwakeTarget& target,
                             std::function<void(StatusResult<void>)> completion) override {
    completion(ApplyKeepAwake(target));
    return {};
  }

  void ReleaseAllKeepAwake() noexcept override {
    std::lock_guard lock(inhibit_mutex_);
    ReleaseCurrentInhibitLocked();
  }

private:
  void ReleaseCurrentInhibitLocked() noexcept {
    if (!session_bus_) {
      portal_request_path_.clear();
      screensaver_cookie_ = 0;
      return;
    }
    if (!portal_request_path_.empty()) {
      GVariant* res = g_dbus_connection_call_sync(
          session_bus_, "org.freedesktop.portal.Desktop", portal_request_path_.c_str(),
          "org.freedesktop.portal.Request", "Close", nullptr, nullptr, G_DBUS_CALL_FLAGS_NONE, 1000,
          nullptr, nullptr);
      if (res) g_variant_unref(res);
      portal_request_path_.clear();
    }
    if (screensaver_cookie_ != 0) {
      GVariant* res = g_dbus_connection_call_sync(
          session_bus_, "org.freedesktop.ScreenSaver", "/org/freedesktop/ScreenSaver",
          "org.freedesktop.ScreenSaver", "UnInhibit", g_variant_new("(u)", screensaver_cookie_),
          nullptr, G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, nullptr);
      if (res) g_variant_unref(res);
      screensaver_cookie_ = 0;
    }
    applied_flags_ = 0;
    applied_reason_.clear();
  }

  StatusResult<void> ApplyKeepAwake(const KeepAwakeTarget& target) {
    std::lock_guard lock(inhibit_mutex_);
    if (!target.keep_system && !target.keep_display) {
      ReleaseCurrentInhibitLocked();
      return StatusResult<void>::Success();
    }
    if (!session_bus_) {
      return StatusResult<void>::Failure(
          Error(StatusErrorCode::Unavailable, "Linux session D-Bus is unavailable for keep-awake."));
    }

    const std::uint32_t flags =
        linux_status::ComputePortalInhibitFlags(target.keep_system, target.keep_display);
    const std::string reason = target.reason.empty() ? "HuxerUI KeepAwake" : target.reason;

    if (flags == applied_flags_ && reason == applied_reason_ &&
        (!portal_request_path_.empty() || screensaver_cookie_ != 0)) {
      return StatusResult<void>::Success();
    }

    GVariantBuilder options_builder;
    g_variant_builder_init(&options_builder, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&options_builder, "{sv}", "reason", g_variant_new_string(reason.c_str()));

    GVariant* portal_reply = g_dbus_connection_call_sync(
        session_bus_, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
        "org.freedesktop.portal.Inhibit", "Inhibit",
        g_variant_new("(su@a{sv})", "", flags, g_variant_builder_end(&options_builder)),
        G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
    if (portal_reply) {
      const gchar* path = nullptr;
      g_variant_get(portal_reply, "(&o)", &path);
      std::string next_path = path ? std::string(path) : std::string{};
      g_variant_unref(portal_reply);
      if (!next_path.empty()) {
        ReleaseCurrentInhibitLocked();
        portal_request_path_ = std::move(next_path);
        applied_flags_ = flags;
        applied_reason_ = reason;
        return StatusResult<void>::Success();
      }
    }

    GVariant* ss_reply = g_dbus_connection_call_sync(
        session_bus_, "org.freedesktop.ScreenSaver", "/org/freedesktop/ScreenSaver",
        "org.freedesktop.ScreenSaver", "Inhibit",
        g_variant_new("(ss)", "HuxerUI", reason.c_str()), G_VARIANT_TYPE("(u)"),
        G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
    if (ss_reply) {
      guint32 cookie = 0;
      g_variant_get(ss_reply, "(u)", &cookie);
      g_variant_unref(ss_reply);
      if (cookie != 0) {
        ReleaseCurrentInhibitLocked();
        screensaver_cookie_ = cookie;
        applied_flags_ = flags;
        applied_reason_ = reason;
        return StatusResult<void>::Success();
      }
    }

    return StatusResult<void>::Failure(Error(
        StatusErrorCode::AcquireFailed,
        "Neither org.freedesktop.portal.Inhibit nor org.freedesktop.ScreenSaver accepted the inhibit request."));
  }

  GDBusConnection* system_bus_ = nullptr;
  GDBusConnection* session_bus_ = nullptr;
  std::mutex inhibit_mutex_;
  std::string portal_request_path_;
  guint32 screensaver_cookie_ = 0;
  std::uint32_t applied_flags_ = 0;
  std::string applied_reason_;
};

} // namespace

std::shared_ptr<PlatformBackend> CreatePlatformBackend(Runtime&) {
  return std::make_shared<LinuxPlatformBackend>();
}

} // namespace huxerui::systemstatus::detail

#endif
