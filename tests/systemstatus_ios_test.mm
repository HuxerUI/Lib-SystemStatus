#include "platform_backend.h"
#include "systemstatus_test_runtime.h"

#include <iostream>
#include <optional>

namespace {

using namespace huxerui;
using namespace huxerui::systemstatus;
using huxerui::systemstatus::testing::Check;
using huxerui::systemstatus::testing::TestRuntime;

View DummyApp() {
  return View{};
}

void TestIosBackendContract() {
  const Application app{DummyApp, {.application_hooks = {huxerui::systemstatus::Install}}};
  TestRuntime runtime(app);

  const auto status = UseSystemStatus();
  const auto caps = status.GetCapabilities();
  Check(caps.Succeeded(), "iOS capabilities query must succeed.");
  Check(caps->network.can_query && caps->network.can_subscribe && caps->network.reports_constrained,
        "iOS network capabilities mismatch.");
  Check(caps->power.can_query && caps->power.can_subscribe && caps->power.reports_power_saver,
        "iOS power capabilities mismatch.");
  Check(!caps->keep_awake.supports_system && caps->keep_awake.supports_display,
        "iOS must support Display keep-awake and reject System keep-awake.");
  Check(caps->keep_awake.requires_foreground, "iOS Display keep-awake requires foreground.");

  const auto tasks = UseApplicationTaskScope();
  std::optional<StatusErrorCode> system_err;
  KeepAwakeGuard display_guard;
  std::optional<PowerStatus> power;

  tasks.Launch([status, &system_err, &display_guard, &power]() -> Task<void> {
    const auto sys = co_await status.AcquireKeepAwakeAsync(KeepAwakeMode::System);
    Check(!sys.Succeeded(), "iOS System keep-awake must fail.");
    system_err = sys.Error().code;

    auto disp = co_await status.AcquireKeepAwakeAsync(KeepAwakeMode::Display, {.reason = "iOS test"});
    Check(disp.Succeeded(), "iOS Display keep-awake should succeed.");
    display_guard = std::move(disp).Value();

    const auto pwr = co_await status.QueryPowerStatusAsync();
    Check(pwr.Succeeded(), "iOS power query should succeed.");
    power = pwr.Value();
  });
  runtime.Pump();

  Check(system_err == StatusErrorCode::Unsupported, "iOS System mode must return Unsupported.");
  Check(display_guard.IsActive(), "iOS Display guard must be active.");
  Check(power.has_value() && power->is_power_saver.has_value(), "iOS must report Low Power Mode.");
  display_guard.Release();
  Check(!status.IsKeepAwakeActive(KeepAwakeMode::Display), "iOS Display guard must release cleanly.");
}

} // namespace

int main() {
  try {
    TestIosBackendContract();
    std::cout << "systemstatus_ios_tests passed.\n";
    return 0;
  } catch (const std::exception& ex) {
    std::cerr << "systemstatus_ios_tests failed: " << ex.what() << "\n";
    return 1;
  }
}
