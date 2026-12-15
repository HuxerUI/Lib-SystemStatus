#if defined(__EMSCRIPTEN__)

#include "../../../src/platform_backend.h"

#include <emscripten.h>

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace huxerui::systemstatus::detail {

namespace {

constexpr int kTriFalse = 0;
constexpr int kTriTrue = 1;

std::optional<bool> DecodeTri(int value) noexcept {
  if (value == kTriTrue) return true;
  if (value == kTriFalse) return false;
  return std::nullopt;
}

NetworkStatus DecodeWebNetwork(int online, int transport, int constrained) {
  NetworkStatus status;
  status.observed_at = std::chrono::steady_clock::now();
  status.connectivity = online != 0 ? NetworkConnectivity::Online : NetworkConnectivity::Offline;
  if (online == 0) {
    status.transport = NetworkTransport::None;
  } else {
    switch (transport) {
      case 2:
        status.transport = NetworkTransport::Wifi;
        break;
      case 3:
        status.transport = NetworkTransport::Cellular;
        break;
      case 4:
        status.transport = NetworkTransport::Ethernet;
        break;
      case 5:
        status.transport = NetworkTransport::Other;
        break;
      default:
        status.transport = NetworkTransport::Unknown;
        break;
    }
  }
  status.is_constrained = DecodeTri(constrained);
  return status;
}

PowerStatus DecodeWebPower(int charging, int percent) {
  PowerStatus status;
  status.observed_at = std::chrono::steady_clock::now();
  status.source = charging != 0 ? PowerSource::External : PowerSource::Battery;
  if (percent >= 0 && percent <= 100) {
    status.battery_percent = percent;
  }
  if (charging != 0) {
    status.battery_status = (percent == 100) ? BatteryStatus::Full : BatteryStatus::Charging;
  } else {
    status.battery_status = BatteryStatus::Discharging;
  }
  return status;
}

StatusErrorCode DecodeWebError(int code) noexcept {
  switch (code) {
    case 1:
      return StatusErrorCode::Unsupported;
    case 2:
      return StatusErrorCode::Unavailable;
    case 3:
      return StatusErrorCode::PermissionDenied;
    case 4:
      return StatusErrorCode::QueryFailed;
    case 5:
      return StatusErrorCode::AcquireFailed;
    default:
      return StatusErrorCode::QueryFailed;
  }
}

EM_JS(int, js_query_capabilities, (), {
  let mask = 0;
  const nav = typeof navigator !== 'undefined' ? navigator : null;
  const win = typeof window !== 'undefined' ? window : globalThis;
  if (nav && 'onLine' in nav) {
    mask |= 1;
  }
  if (nav && nav.connection) {
    if ('type' in nav.connection) mask |= 2;
    if ('saveData' in nav.connection) mask |= 4;
  }
  if (nav && typeof nav.getBattery === 'function') {
    mask |= 8;
  }
  if (win && win.isSecureContext && nav && nav.wakeLock && typeof nav.wakeLock.request === 'function') {
    mask |= 16;
  }
  return mask;
});

EM_JS(int, js_read_network_packed, (), {
  const nav = typeof navigator !== 'undefined' ? navigator : null;
  if (!nav || !('onLine' in nav)) return -1;
  const online = nav.onLine ? 1 : 0;
  let transport = 0;
  let constrained = 2;
  if (nav.connection) {
    const t = nav.connection.type;
    if (t === 'wifi') transport = 2;
    else if (t === 'cellular') transport = 3;
    else if (t === 'ethernet') transport = 4;
    else if (t === 'none') transport = 1;
    else if (t && t !== 'unknown') transport = 5;
    if (typeof nav.connection.saveData === 'boolean') {
      constrained = nav.connection.saveData ? 1 : 0;
    }
  }
  return online | (transport << 2) | (constrained << 6);
});

EM_JS(void, js_start_network_monitor, (int handle), {
  const store = (globalThis.__huxerui_sysstatus_net ||= new Map());
  if (store.has(handle)) return;
  const emit = () => {
    const nav = typeof navigator !== 'undefined' ? navigator : null;
    if (!nav || !('onLine' in nav)) return;
    const online = nav.onLine ? 1 : 0;
    let transport = 0;
    let constrained = -1;
    if (nav.connection) {
      const t = nav.connection.type;
      if (t === 'wifi') transport = 2;
      else if (t === 'cellular') transport = 3;
      else if (t === 'ethernet') transport = 4;
      else if (t === 'none') transport = 1;
      else if (t && t !== 'unknown') transport = 5;
      if (typeof nav.connection.saveData === 'boolean') {
        constrained = nav.connection.saveData ? 1 : 0;
      }
    }
    Module._huxerui_web_systemstatus_network_event(handle, online, transport, constrained);
  };
  const win = typeof window !== 'undefined' ? window : globalThis;
  const nav = typeof navigator !== 'undefined' ? navigator : null;
  if (win && typeof win.addEventListener === 'function') {
    win.addEventListener('online', emit);
    win.addEventListener('offline', emit);
  }
  if (nav && nav.connection && typeof nav.connection.addEventListener === 'function') {
    nav.connection.addEventListener('change', emit);
  }
  store.set(handle, { emit });
  emit();
});

EM_JS(void, js_stop_network_monitor, (int handle), {
  const store = globalThis.__huxerui_sysstatus_net;
  if (!store || !store.has(handle)) return;
  const entry = store.get(handle);
  store.delete(handle);
  const win = typeof window !== 'undefined' ? window : globalThis;
  const nav = typeof navigator !== 'undefined' ? navigator : null;
  if (win && typeof win.removeEventListener === 'function') {
    win.removeEventListener('online', entry.emit);
    win.removeEventListener('offline', entry.emit);
  }
  if (nav && nav.connection && typeof nav.connection.removeEventListener === 'function') {
    nav.connection.removeEventListener('change', entry.emit);
  }
});

EM_JS(void, js_query_power, (int req_id), {
  const nav = typeof navigator !== 'undefined' ? navigator : null;
  if (!nav || typeof nav.getBattery !== 'function') {
    Module._huxerui_web_systemstatus_power_result(req_id, 1, 0, -1);
    return;
  }
  Promise.resolve(nav.getBattery()).then(
      (battery) => {
        const charging = battery && battery.charging ? 1 : 0;
        const pct = (battery && typeof battery.level === 'number' && !Number.isNaN(battery.level))
            ? Math.max(0, Math.min(100, Math.round(battery.level * 100)))
            : -1;
        Module._huxerui_web_systemstatus_power_result(req_id, 0, charging, pct);
      },
      () => {
        Module._huxerui_web_systemstatus_power_result(req_id, 4, 0, -1);
      });
});

EM_JS(void, js_start_power_monitor, (int handle), {
  const nav = typeof navigator !== 'undefined' ? navigator : null;
  if (!nav || typeof nav.getBattery !== 'function') {
    Module._huxerui_web_systemstatus_power_event(handle, 1, 0, -1);
    return;
  }
  const store = (globalThis.__huxerui_sysstatus_pwr ||= new Map());
  const state = { active: true, battery: null, emit: null };
  store.set(handle, state);
  Promise.resolve(nav.getBattery()).then(
      (battery) => {
        if (!state.active) return;
        const emit = () => {
          if (!state.active) return;
          const charging = battery && battery.charging ? 1 : 0;
          const pct = (battery && typeof battery.level === 'number' && !Number.isNaN(battery.level))
              ? Math.max(0, Math.min(100, Math.round(battery.level * 100)))
              : -1;
          Module._huxerui_web_systemstatus_power_event(handle, 0, charging, pct);
        };
        state.battery = battery;
        state.emit = emit;
        if (battery && typeof battery.addEventListener === 'function') {
          battery.addEventListener('chargingchange', emit);
          battery.addEventListener('levelchange', emit);
        }
        emit();
      },
      () => {
        if (!state.active) return;
        Module._huxerui_web_systemstatus_power_event(handle, 4, 0, -1);
      });
});

EM_JS(void, js_stop_power_monitor, (int handle), {
  const store = globalThis.__huxerui_sysstatus_pwr;
  if (!store || !store.has(handle)) return;
  const state = store.get(handle);
  state.active = false;
  store.delete(handle);
  if (state.battery && state.emit && typeof state.battery.removeEventListener === 'function') {
    state.battery.removeEventListener('chargingchange', state.emit);
    state.battery.removeEventListener('levelchange', state.emit);
  }
});

EM_JS(void, js_set_wake_lock, (int handle, int req_id, int keep_display), {
  const store = (globalThis.__huxerui_sysstatus_wake ||= new Map());
  let entry = store.get(handle);
  if (!entry) {
    entry = { desired: false, sentinel: null, onVisibility: null };
    store.set(handle, entry);
  }
  const nav = typeof navigator !== 'undefined' ? navigator : null;
  const win = typeof window !== 'undefined' ? window : globalThis;
  const doc = typeof document !== 'undefined' ? document : null;

  const detachVisibility = () => {
    if (entry.onVisibility && doc && typeof doc.removeEventListener === 'function') {
      doc.removeEventListener('visibilitychange', entry.onVisibility);
      entry.onVisibility = null;
    }
  };

  const releaseSentinel = () => {
    const s = entry.sentinel;
    entry.sentinel = null;
    if (s && typeof s.release === 'function') {
      try {
        Promise.resolve(s.release()).catch(() => {});
      } catch (e) {
      }
    }
  };

  if (!keep_display) {
    entry.desired = false;
    detachVisibility();
    releaseSentinel();
    if (req_id !== 0) {
      Module._huxerui_web_systemstatus_wakelock_result(req_id, 0);
    }
    return;
  }

  if (!win || !win.isSecureContext) {
    if (req_id !== 0) Module._huxerui_web_systemstatus_wakelock_result(req_id, 2);
    return;
  }
  if (!nav || !nav.wakeLock || typeof nav.wakeLock.request !== 'function') {
    if (req_id !== 0) Module._huxerui_web_systemstatus_wakelock_result(req_id, 1);
    return;
  }

  entry.desired = true;
  if (entry.sentinel && !entry.sentinel.released) {
    if (req_id !== 0) Module._huxerui_web_systemstatus_wakelock_result(req_id, 0);
    return;
  }

  const ensureVisibilityHook = () => {
    if (entry.onVisibility || !doc || typeof doc.addEventListener !== 'function') return;
    entry.onVisibility = () => {
      if (entry.desired && doc.visibilityState === 'visible' && (!entry.sentinel || entry.sentinel.released)) {
        if (nav && nav.wakeLock && typeof nav.wakeLock.request === 'function') {
          Promise.resolve(nav.wakeLock.request('screen')).then(
              (sentinel) => {
                if (!entry.desired) {
                  if (sentinel && typeof sentinel.release === 'function') {
                    Promise.resolve(sentinel.release()).catch(() => {});
                  }
                  return;
                }
                entry.sentinel = sentinel;
              },
              () => {});
        }
      }
    };
    doc.addEventListener('visibilitychange', entry.onVisibility);
  };

  Promise.resolve(nav.wakeLock.request('screen')).then(
      (sentinel) => {
        if (!entry.desired) {
          if (sentinel && typeof sentinel.release === 'function') {
            Promise.resolve(sentinel.release()).catch(() => {});
          }
          if (req_id !== 0) Module._huxerui_web_systemstatus_wakelock_result(req_id, 0);
          return;
        }
        entry.sentinel = sentinel;
        ensureVisibilityHook();
        if (req_id !== 0) Module._huxerui_web_systemstatus_wakelock_result(req_id, 0);
      },
      (err) => {
        entry.desired = false;
        let code = 5;
        if (err && err.name === 'NotAllowedError') {
          if (doc && doc.visibilityState && doc.visibilityState !== 'visible') {
            code = 2;
          } else {
            code = 3;
          }
        }
        if (req_id !== 0) Module._huxerui_web_systemstatus_wakelock_result(req_id, code);
      });
});

EM_JS(void, js_release_all_wake_lock, (int handle), {
  const store = globalThis.__huxerui_sysstatus_wake;
  if (!store || !store.has(handle)) return;
  const entry = store.get(handle);
  entry.desired = false;
  store.delete(handle);
  const doc = typeof document !== 'undefined' ? document : null;
  if (entry.onVisibility && doc && typeof doc.removeEventListener === 'function') {
    doc.removeEventListener('visibilitychange', entry.onVisibility);
  }
  if (entry.sentinel && typeof entry.sentinel.release === 'function') {
    try {
      Promise.resolve(entry.sentinel.release()).catch(() => {});
    } catch (e) {
    }
  }
});

std::mutex g_web_mutex;
int g_next_web_id = 1;
std::map<int, NetworkCallback> g_network_monitors;
std::map<int, PowerCallback> g_power_monitors;
std::map<int, std::function<void(StatusResult<PowerStatus>)>> g_power_queries;
std::map<int, std::function<void(StatusResult<void>)>> g_wakelock_requests;

class WebPlatformBackend final : public PlatformBackend {
public:
  WebPlatformBackend() {
    std::lock_guard lock(g_web_mutex);
    wake_handle_ = g_next_web_id++;
  }

  ~WebPlatformBackend() override { ReleaseAllKeepAwake(); }

  StatusResult<SystemStatusCapabilities> QueryCapabilities() override {
    const int mask = js_query_capabilities();
    SystemStatusCapabilities caps;
    caps.network.can_query = (mask & 1) != 0;
    caps.network.can_subscribe = (mask & 1) != 0;
    caps.network.reports_transport = (mask & 2) != 0;
    caps.network.reports_metered = false;
    caps.network.reports_constrained = (mask & 4) != 0;

    const bool has_battery = (mask & 8) != 0;
    caps.power.can_query = has_battery;
    caps.power.can_subscribe = has_battery;
    caps.power.reports_source = has_battery;
    caps.power.reports_battery_status = has_battery;
    caps.power.reports_battery_percent = has_battery;
    caps.power.reports_power_saver = false;

    caps.keep_awake.supports_system = false;
    caps.keep_awake.supports_display = (mask & 16) != 0;
    caps.keep_awake.requires_foreground = true;
    caps.keep_awake.releases_on_background = true;
    return StatusResult<SystemStatusCapabilities>::Success(caps);
  }

  StopOperation QueryNetworkStatus(std::function<void(StatusResult<NetworkStatus>)> completion) override {
    const int packed = js_read_network_packed();
    if (packed < 0) {
      completion(StatusResult<NetworkStatus>::Failure(Error(StatusErrorCode::Unsupported)));
      return {};
    }
    const int online = packed & 1;
    const int transport = (packed >> 2) & 0xF;
    const int constrained_raw = (packed >> 6) & 0x3;
    const int constrained = constrained_raw == 2 ? -1 : constrained_raw;
    completion(StatusResult<NetworkStatus>::Success(DecodeWebNetwork(online, transport, constrained)));
    return {};
  }

  StatusResult<StopOperation> StartNetworkMonitor(NetworkCallback receiver) override {
    int handle = 0;
    {
      std::lock_guard lock(g_web_mutex);
      handle = g_next_web_id++;
      g_network_monitors[handle] = std::move(receiver);
    }
    js_start_network_monitor(handle);
    return StatusResult<StopOperation>::Success([handle] {
      {
        std::lock_guard lock(g_web_mutex);
        g_network_monitors.erase(handle);
      }
      js_stop_network_monitor(handle);
    });
  }

  StopOperation QueryPowerStatus(std::function<void(StatusResult<PowerStatus>)> completion) override {
    int req_id = 0;
    {
      std::lock_guard lock(g_web_mutex);
      req_id = g_next_web_id++;
      g_power_queries[req_id] = std::move(completion);
    }
    js_query_power(req_id);
    return [req_id] {
      std::lock_guard lock(g_web_mutex);
      g_power_queries.erase(req_id);
    };
  }

  StatusResult<StopOperation> StartPowerMonitor(PowerCallback receiver) override {
    int handle = 0;
    {
      std::lock_guard lock(g_web_mutex);
      handle = g_next_web_id++;
      g_power_monitors[handle] = std::move(receiver);
    }
    js_start_power_monitor(handle);
    return StatusResult<StopOperation>::Success([handle] {
      {
        std::lock_guard lock(g_web_mutex);
        g_power_monitors.erase(handle);
      }
      js_stop_power_monitor(handle);
    });
  }

  StopOperation SetKeepAwake(const KeepAwakeTarget& target,
                             std::function<void(StatusResult<void>)> completion) override {
    if (target.keep_system) {
      completion(StatusResult<void>::Failure(
          Error(StatusErrorCode::Unsupported, "KeepAwakeMode::System is unsupported on Web.")));
      return {};
    }
    int req_id = 0;
    {
      std::lock_guard lock(g_web_mutex);
      req_id = g_next_web_id++;
      g_wakelock_requests[req_id] = std::move(completion);
    }
    js_set_wake_lock(wake_handle_, req_id, target.keep_display ? 1 : 0);
    return [req_id] {
      std::lock_guard lock(g_web_mutex);
      g_wakelock_requests.erase(req_id);
    };
  }

  void ReleaseAllKeepAwake() noexcept override {
    js_release_all_wake_lock(wake_handle_);
  }

private:
  int wake_handle_ = 0;
};

} // namespace

std::shared_ptr<PlatformBackend> CreatePlatformBackend(Runtime&) {
  return std::make_shared<WebPlatformBackend>();
}

} // namespace huxerui::systemstatus::detail

extern "C" {

EMSCRIPTEN_KEEPALIVE
void huxerui_web_systemstatus_network_event(int handle, int online, int transport, int constrained) {
  huxerui::systemstatus::NetworkCallback cb;
  {
    std::lock_guard lock(huxerui::systemstatus::detail::g_web_mutex);
    const auto found = huxerui::systemstatus::detail::g_network_monitors.find(handle);
    if (found != huxerui::systemstatus::detail::g_network_monitors.end()) cb = found->second;
  }
  if (cb) {
    cb(huxerui::systemstatus::StatusResult<huxerui::systemstatus::NetworkStatus>::Success(
        huxerui::systemstatus::detail::DecodeWebNetwork(online, transport, constrained)));
  }
}

EMSCRIPTEN_KEEPALIVE
void huxerui_web_systemstatus_power_result(int req_id, int error_code, int charging, int percent) {
  std::function<void(huxerui::systemstatus::StatusResult<huxerui::systemstatus::PowerStatus>)> cb;
  {
    std::lock_guard lock(huxerui::systemstatus::detail::g_web_mutex);
    const auto found = huxerui::systemstatus::detail::g_power_queries.find(req_id);
    if (found != huxerui::systemstatus::detail::g_power_queries.end()) {
      cb = std::move(found->second);
      huxerui::systemstatus::detail::g_power_queries.erase(found);
    }
  }
  if (!cb) return;
  if (error_code != 0) {
    cb(huxerui::systemstatus::StatusResult<huxerui::systemstatus::PowerStatus>::Failure(
        huxerui::systemstatus::detail::Error(huxerui::systemstatus::detail::DecodeWebError(error_code))));
  } else {
    cb(huxerui::systemstatus::StatusResult<huxerui::systemstatus::PowerStatus>::Success(
        huxerui::systemstatus::detail::DecodeWebPower(charging, percent)));
  }
}

EMSCRIPTEN_KEEPALIVE
void huxerui_web_systemstatus_power_event(int handle, int error_code, int charging, int percent) {
  huxerui::systemstatus::PowerCallback cb;
  {
    std::lock_guard lock(huxerui::systemstatus::detail::g_web_mutex);
    const auto found = huxerui::systemstatus::detail::g_power_monitors.find(handle);
    if (found != huxerui::systemstatus::detail::g_power_monitors.end()) cb = found->second;
  }
  if (!cb) return;
  if (error_code != 0) {
    cb(huxerui::systemstatus::StatusResult<huxerui::systemstatus::PowerStatus>::Failure(
        huxerui::systemstatus::detail::Error(huxerui::systemstatus::detail::DecodeWebError(error_code))));
  } else {
    cb(huxerui::systemstatus::StatusResult<huxerui::systemstatus::PowerStatus>::Success(
        huxerui::systemstatus::detail::DecodeWebPower(charging, percent)));
  }
}

EMSCRIPTEN_KEEPALIVE
void huxerui_web_systemstatus_wakelock_result(int req_id, int error_code) {
  std::function<void(huxerui::systemstatus::StatusResult<void>)> cb;
  {
    std::lock_guard lock(huxerui::systemstatus::detail::g_web_mutex);
    const auto found = huxerui::systemstatus::detail::g_wakelock_requests.find(req_id);
    if (found != huxerui::systemstatus::detail::g_wakelock_requests.end()) {
      cb = std::move(found->second);
      huxerui::systemstatus::detail::g_wakelock_requests.erase(found);
    }
  }
  if (!cb) return;
  if (error_code != 0) {
    cb(huxerui::systemstatus::StatusResult<void>::Failure(
        huxerui::systemstatus::detail::Error(huxerui::systemstatus::detail::DecodeWebError(error_code))));
  } else {
    cb(huxerui::systemstatus::StatusResult<void>::Success());
  }
}

} // extern "C"

#endif
