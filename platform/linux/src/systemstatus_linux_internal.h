#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include <huxerui/systemstatus.h>

namespace huxerui::systemstatus::detail::linux_status {

struct UPowerSample {
  bool is_present = false;
  bool on_battery = false;
  std::uint32_t upower_state = 0;
  double percentage = -1.0;
  std::optional<bool> power_saver;
};

struct SysfsSupplySample {
  bool has_mains = false;
  bool mains_online = false;
  bool has_battery = false;
  std::string battery_status_text;
  std::optional<int> battery_capacity;
};

NetworkConnectivity MapGioConnectivity(int gio_connectivity) noexcept;

std::string ParseDefaultRouteInterface(std::string_view proc_net_route_contents);

bool IsVpnInterfaceName(std::string_view iface) noexcept;

NetworkTransport ClassifyLinuxInterface(std::string_view iface, bool has_wireless_dir,
                                        std::string_view uevent_text,
                                        std::optional<int> arp_type) noexcept;

PowerStatus ConvertUPowerSample(const UPowerSample& sample) noexcept;

PowerStatus ConvertSysfsSample(const SysfsSupplySample& sample,
                               std::optional<bool> power_saver) noexcept;

std::optional<bool> ParsePowerProfile(std::string_view profile) noexcept;

std::uint32_t ComputePortalInhibitFlags(bool keep_system, bool keep_display) noexcept;

} // namespace huxerui::systemstatus::detail::linux_status
