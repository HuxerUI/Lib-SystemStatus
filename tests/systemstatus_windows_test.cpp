#include "platform_backend.h"
#include "systemstatus_test_runtime.h"
#include "systemstatus_windows_internal.h"

#include <netlistmgr.h>
#include <ipifcons.h>

#include <chrono>
#include <iostream>
#include <optional>
#include <thread>

namespace {

using namespace huxerui;
using namespace huxerui::systemstatus;
using namespace huxerui::systemstatus::detail::win;
using huxerui::systemstatus::testing::Check;
using huxerui::systemstatus::testing::TestRuntime;

View DummyApp() {
  return View{};
}

void TestPowerAndNetworkMappingHelpers() {
  const auto desktop = ConvertPowerSample({.ac_line_status = 1,
                                           .battery_flag = 128,
                                           .battery_life_percent = 255,
                                           .power_saver = false});
  Check(desktop.source == PowerSource::External, "Desktop should report External power.");
  Check(desktop.battery_status == BatteryStatus::NoBattery, "Desktop should report NoBattery.");
  Check(!desktop.battery_percent.has_value(), "Desktop must omit battery_percent.");
  Check(desktop.is_power_saver == false, "Power saver false expected.");

  const auto laptop_saver = ConvertPowerSample({.ac_line_status = 0,
                                                .battery_flag = 2,
                                                .battery_life_percent = 18,
                                                .power_saver = true});
  Check(laptop_saver.source == PowerSource::Battery, "Unplugged laptop should report Battery.");
  Check(laptop_saver.battery_status == BatteryStatus::Discharging, "Expected Discharging.");
  Check(laptop_saver.battery_percent == 18, "Expected 18% battery.");
  Check(laptop_saver.is_power_saver == true, "Expected power saver active.");

  const auto charging = ConvertPowerSample({.ac_line_status = 1,
                                            .battery_flag = 8,
                                            .battery_life_percent = 85,
                                            .power_saver = false});
  Check(charging.source == PowerSource::External, "Charging laptop should report External.");
  Check(charging.battery_status == BatteryStatus::Charging, "Expected Charging.");
  Check(charging.battery_percent == 85, "Expected 85% battery.");

  const auto full = ConvertPowerSample({.ac_line_status = 1,
                                        .battery_flag = 1,
                                        .battery_life_percent = 100,
                                        .power_saver = false});
  Check(full.battery_status == BatteryStatus::Full, "Expected Full at 100% on AC.");

  Check(ClassifyNlmConnectivity(NLM_CONNECTIVITY_IPV4_INTERNET) == NetworkConnectivity::Online,
        "IPv4 Internet should map to Online.");
  Check(ClassifyNlmConnectivity(NLM_CONNECTIVITY_IPV4_LOCALNETWORK) == NetworkConnectivity::LocalOnly,
        "Local network should map to LocalOnly.");
  Check(ClassifyNlmConnectivity(NLM_CONNECTIVITY_DISCONNECTED) == NetworkConnectivity::Offline,
        "Disconnected should map to Offline.");

  Check(ClassifyNlmCost(NLM_CONNECTION_COST_FIXED) == true, "Fixed plan should be metered.");
  Check(ClassifyNlmCost(NLM_CONNECTION_COST_UNRESTRICTED) == false, "Unrestricted should be unmetered.");
  Check(!ClassifyNlmCost(NLM_CONNECTION_COST_UNKNOWN).has_value(), "Unknown cost should be nullopt.");

  Check(ClassifyAdapterIfType(IF_TYPE_IEEE80211) == NetworkTransport::Wifi, "802.11 should map to Wifi.");
  Check(ClassifyAdapterIfType(IF_TYPE_ETHERNET_CSMACD) == NetworkTransport::Ethernet,
        "Ethernet should map to Ethernet.");
  Check(ClassifyAdapterIfType(IF_TYPE_WWANPP) == NetworkTransport::Cellular, "WWAN should map to Cellular.");
  Check(IsVpnAdapterIfType(IF_TYPE_TUNNEL) && IsVpnAdapterIfType(IF_TYPE_PPP),
        "Tunnel/PPP adapters should classify as VPN.");
}

void TestLiveWindowsBackend() {
  const Application app{DummyApp, {.application_hooks = {huxerui::systemstatus::Install}}};
  TestRuntime runtime(app);

  auto service = UseService<SystemStatus>();
  const auto caps = service->GetCapabilities();
  Check(caps.Succeeded(), "Windows capabilities query must succeed.");
  Check(caps->network.can_query && caps->network.can_subscribe && caps->network.reports_metered,
        "Windows network capabilities mismatch.");
  Check(caps->power.can_query && caps->power.can_subscribe && caps->power.reports_source,
        "Windows power capabilities mismatch.");
  Check(caps->keep_awake.supports_system && caps->keep_awake.supports_display,
        "Windows keep-awake must support both System and Display.");

  const auto tasks = UseApplicationTaskScope();
  std::optional<NetworkStatus> live_net;
  std::optional<PowerStatus> live_pwr;
  KeepAwakeGuard sys_guard;
  KeepAwakeGuard disp_guard;

  tasks.Launch([service, &live_net, &live_pwr, &sys_guard, &disp_guard]() -> Task<void> {
    const auto net = co_await service->QueryNetworkStatusAsync();
    Check(net.Succeeded(), "Live Windows network query should succeed.");
    live_net = net.Value();

    const auto pwr = co_await service->QueryPowerStatusAsync();
    Check(pwr.Succeeded(), "Live Windows power query should succeed.");
    live_pwr = pwr.Value();

    auto g1 = co_await service->AcquireKeepAwakeAsync(KeepAwakeMode::System,
                                                      {.reason = "Windows test system"});
    Check(g1.Succeeded(), "Windows System keep-awake should succeed.");
    sys_guard = std::move(g1).Value();

    auto g2 = co_await service->AcquireKeepAwakeAsync(KeepAwakeMode::Display,
                                                      {.reason = "Windows test display"});
    Check(g2.Succeeded(), "Windows Display keep-awake should succeed.");
    disp_guard = std::move(g2).Value();
  });
  runtime.Pump();

  Check(live_net.has_value(), "Expected live network snapshot.");
  Check(live_pwr.has_value(), "Expected live power snapshot.");
  if (live_pwr->battery_percent.has_value()) {
    Check(*live_pwr->battery_percent >= 0 && *live_pwr->battery_percent <= 100,
          "Battery percent out of range.");
  }
  Check(service->IsKeepAwakeActive(KeepAwakeMode::System), "System keep-awake must be active.");
  Check(service->IsKeepAwakeActive(KeepAwakeMode::Display), "Display keep-awake must be active.");

  bool got_net_event = false;
  bool got_pwr_event = false;
  auto net_sub = service->SubscribeNetwork([&](StatusResult<NetworkStatus> update) {
    if (update.Succeeded()) got_net_event = true;
  });
  auto pwr_sub = service->SubscribePower([&](StatusResult<PowerStatus> update) {
    if (update.Succeeded()) got_pwr_event = true;
  });
  Check(net_sub.Succeeded() && pwr_sub.Succeeded(), "Windows live subscriptions must succeed.");

  for (int i = 0; i < 40 && (!got_net_event || !got_pwr_event); ++i) {
    runtime.Pump();
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
  }
  runtime.Pump();
  Check(got_net_event, "Windows network monitor must emit initial snapshot.");
  Check(got_pwr_event, "Windows power monitor must emit initial snapshot.");

  net_sub.Value().Stop();
  pwr_sub.Value().Stop();
  disp_guard.Release();
  Check(service->IsKeepAwakeActive(KeepAwakeMode::System), "System lock must remain active after display release.");
  sys_guard.Release();
  Check(!service->IsKeepAwakeActive(KeepAwakeMode::System), "All locks must clear cleanly.");
}

} // namespace

int main() {
  try {
    TestPowerAndNetworkMappingHelpers();
    TestLiveWindowsBackend();
    std::cout << "systemstatus_windows_tests passed.\n";
    return 0;
  } catch (const std::exception& ex) {
    std::cerr << "systemstatus_windows_tests failed: " << ex.what() << "\n";
    return 1;
  }
}
