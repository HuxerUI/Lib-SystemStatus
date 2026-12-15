#include "platform_backend.h"
#include "systemstatus_linux_internal.h"
#include "systemstatus_test_runtime.h"

#include <gio/gio.h>

#include <iostream>
#include <optional>

namespace {

using namespace huxerui;
using namespace huxerui::systemstatus;
using namespace huxerui::systemstatus::detail::linux_status;
using huxerui::systemstatus::testing::Check;
using huxerui::systemstatus::testing::TestRuntime;

View DummyApp() {
  return View{};
}

void TestLinuxParsers() {
  Check(MapGioConnectivity(G_NETWORK_CONNECTIVITY_FULL) == NetworkConnectivity::Online,
        "GIO FULL should map to Online.");
  Check(MapGioConnectivity(G_NETWORK_CONNECTIVITY_LOCAL) == NetworkConnectivity::LocalOnly,
        "GIO LOCAL should map to LocalOnly.");
  Check(MapGioConnectivity(G_NETWORK_CONNECTIVITY_PORTAL) == NetworkConnectivity::LocalOnly,
        "GIO PORTAL should map to LocalOnly.");

  const std::string route_table =
      "Iface\tDestination\tGateway\tFlags\n"
      "lo\t0000007F\t00000000\t0001\n"
      "wlan0\t00000000\t0101A8C0\t0003\n";
  Check(ParseDefaultRouteInterface(route_table) == "wlan0", "Expected wlan0 default route.");

  Check(IsVpnInterfaceName("wg0") && IsVpnInterfaceName("tun0") && !IsVpnInterfaceName("eth0"),
        "VPN interface classification mismatch.");
  Check(ClassifyLinuxInterface("wlan0", true, "", std::nullopt) == NetworkTransport::Wifi,
        "Wireless dir should classify as Wifi.");
  Check(ClassifyLinuxInterface("enp3s0", false, "", 1) == NetworkTransport::Ethernet,
        "Ethernet interface should classify as Ethernet.");
  Check(ClassifyLinuxInterface("wwan0", false, "DEVTYPE=wwan\n", std::nullopt) == NetworkTransport::Cellular,
        "WWAN should classify as Cellular.");

  const auto upower_charging = ConvertUPowerSample({.is_present = true,
                                                    .on_battery = false,
                                                    .upower_state = 1,
                                                    .percentage = 64.4,
                                                    .power_saver = false});
  Check(upower_charging.source == PowerSource::External, "UPower charging must be External.");
  Check(upower_charging.battery_status == BatteryStatus::Charging, "UPower state 1 must be Charging.");
  Check(upower_charging.battery_percent == 64, "Expected rounded 64%.");

  const auto upower_desktop = ConvertUPowerSample({.is_present = false,
                                                   .on_battery = false,
                                                   .upower_state = 0,
                                                   .percentage = 0.0,
                                                   .power_saver = std::nullopt});
  Check(upower_desktop.battery_status == BatteryStatus::NoBattery, "Absent UPower battery must report NoBattery.");
  Check(!upower_desktop.battery_percent.has_value(), "NoBattery must omit percentage.");

  const auto sysfs_discharging = ConvertSysfsSample({.has_mains = true,
                                                     .mains_online = false,
                                                     .has_battery = true,
                                                     .battery_status_text = "Discharging\n",
                                                     .battery_capacity = 41},
                                                    true);
  Check(sysfs_discharging.source == PowerSource::Battery, "Sysfs discharging must report Battery.");
  Check(sysfs_discharging.battery_status == BatteryStatus::Discharging, "Expected Discharging.");
  Check(sysfs_discharging.battery_percent == 41, "Expected 41%.");
  Check(sysfs_discharging.is_power_saver == true, "Expected power saver true.");

  Check(ParsePowerProfile("power-saver") == true, "power-saver must map to true.");
  Check(ParsePowerProfile("balanced") == false, "balanced must map to false.");
  Check(!ParsePowerProfile("").has_value(), "Empty profile must map to nullopt.");

  Check(ComputePortalInhibitFlags(true, false) == 4U, "System keep-awake must inhibit Suspend (4).");
  Check(ComputePortalInhibitFlags(false, true) == 12U, "Display keep-awake must inhibit Suspend|Idle (12).");
  Check(ComputePortalInhibitFlags(false, false) == 0U, "Empty keep-awake must produce 0 flags.");
}

void TestLiveLinuxBackend() {
  const Application app{DummyApp, {.application_hooks = {huxerui::systemstatus::Install}}};
  TestRuntime runtime(app);

  const auto status = UseSystemStatus();
  const auto caps = status.GetCapabilities();
  Check(caps.Succeeded(), "Linux capabilities query must succeed.");
  Check(caps->network.can_query && caps->network.can_subscribe, "Linux GIO network monitor should be available.");

  const auto tasks = UseApplicationTaskScope();
  std::optional<NetworkStatus> net;
  tasks.Launch([status, &net]() -> Task<void> {
    const auto res = co_await status.QueryNetworkStatusAsync();
    Check(res.Succeeded(), "Linux network query should succeed.");
    net = res.Value();
  });
  runtime.Pump();
  Check(net.has_value(), "Expected Linux network snapshot.");
}

} // namespace

int main() {
  try {
    TestLinuxParsers();
    TestLiveLinuxBackend();
    std::cout << "systemstatus_linux_tests passed.\n";
    return 0;
  } catch (const std::exception& ex) {
    std::cerr << "systemstatus_linux_tests failed: " << ex.what() << "\n";
    return 1;
  }
}
