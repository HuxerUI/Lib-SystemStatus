#include "platform_backend.h"
#include "systemstatus_test_runtime.h"

#include <chrono>
#include <iostream>
#include <optional>
#include <thread>

namespace {

using namespace huxerui;
using namespace huxerui::systemstatus;
using huxerui::systemstatus::testing::Check;
using huxerui::systemstatus::testing::TestRuntime;

View DummyApp() {
  return View{};
}

void TestLiveMacBackend() {
  const Application app{DummyApp, {.application_hooks = {huxerui::systemstatus::Install}}};
  TestRuntime runtime(app);

  const auto status = UseSystemStatus();
  const auto caps = status.GetCapabilities();
  Check(caps.Succeeded(), "macOS capabilities query must succeed.");
  Check(caps->network.can_query && caps->network.can_subscribe && caps->network.reports_constrained,
        "macOS network capabilities mismatch.");
  Check(caps->power.can_query && caps->power.can_subscribe && caps->power.reports_power_saver,
        "macOS power capabilities mismatch.");
  Check(caps->keep_awake.supports_system && caps->keep_awake.supports_display,
        "macOS must support System and Display keep-awake.");

  const auto tasks = UseApplicationTaskScope();
  std::optional<NetworkStatus> net;
  std::optional<PowerStatus> pwr;
  KeepAwakeGuard sys_guard;
  KeepAwakeGuard disp_guard;

  tasks.Launch([status, &net, &pwr, &sys_guard, &disp_guard]() -> Task<void> {
    const auto n = co_await status.QueryNetworkStatusAsync();
    Check(n.Succeeded(), "macOS network query should succeed.");
    net = n.Value();

    const auto p = co_await status.QueryPowerStatusAsync();
    Check(p.Succeeded(), "macOS power query should succeed.");
    pwr = p.Value();

    auto g1 = co_await status.AcquireKeepAwakeAsync(KeepAwakeMode::System,
                                                    {.reason = "macOS test system"});
    Check(g1.Succeeded(), "macOS IOPMAssertion System should succeed.");
    sys_guard = std::move(g1).Value();

    auto g2 = co_await status.AcquireKeepAwakeAsync(KeepAwakeMode::Display,
                                                    {.reason = "macOS test display"});
    Check(g2.Succeeded(), "macOS IOPMAssertion Display should succeed.");
    disp_guard = std::move(g2).Value();
  });

  for (int i = 0; i < 60 && (!net.has_value() || !pwr.has_value() || !disp_guard.IsActive()); ++i) {
    runtime.Pump();
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
  }
  runtime.Pump();

  Check(net.has_value(), "Expected macOS NWPathMonitor snapshot.");
  Check(pwr.has_value(), "Expected macOS IOKit power snapshot.");
  Check(pwr->is_power_saver.has_value(), "macOS 12+ must report lowPowerModeEnabled.");
  Check(status.IsKeepAwakeActive(KeepAwakeMode::System) && status.IsKeepAwakeActive(KeepAwakeMode::Display),
        "Both keep-awake assertions must be active.");

  disp_guard.Release();
  sys_guard.Release();
  Check(!status.IsKeepAwakeActive(KeepAwakeMode::System), "Keep-awake assertions must release cleanly.");
}

} // namespace

int main() {
  try {
    TestLiveMacBackend();
    std::cout << "systemstatus_macos_tests passed.\n";
    return 0;
  } catch (const std::exception& ex) {
    std::cerr << "systemstatus_macos_tests failed: " << ex.what() << "\n";
    return 1;
  }
}
