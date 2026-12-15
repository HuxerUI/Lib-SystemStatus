#include "platform_backend.h"
#include "systemstatus_test_runtime.h"

#include <iostream>
#include <memory>
#include <optional>

namespace {

using namespace huxerui;
using namespace huxerui::systemstatus;
using namespace huxerui::systemstatus::detail;
using huxerui::systemstatus::testing::Check;
using huxerui::systemstatus::testing::TestRuntime;

View DummyApp() {
  return View{};
}

class AndroidContractBackend final : public PlatformBackend {
public:
  bool has_wake_lock_permission = false;
  bool has_network_permission = true;
  bool display_flag_on = false;
  bool partial_wake_lock_held = false;

  StatusResult<SystemStatusCapabilities> QueryCapabilities() override {
    SystemStatusCapabilities caps;
    caps.network = {.can_query = true,
                    .can_subscribe = true,
                    .reports_transport = true,
                    .reports_metered = true,
                    .reports_constrained = true};
    caps.power = {.can_query = true,
                  .can_subscribe = true,
                  .reports_source = true,
                  .reports_battery_status = true,
                  .reports_battery_percent = true,
                  .reports_power_saver = true};
    caps.keep_awake = {.supports_system = true,
                       .supports_display = true,
                       .requires_foreground = true,
                       .releases_on_background = false};
    return StatusResult<SystemStatusCapabilities>::Success(caps);
  }

  StopOperation QueryNetworkStatus(std::function<void(StatusResult<NetworkStatus>)> completion) override {
    if (!has_network_permission) {
      completion(StatusResult<NetworkStatus>::Failure(Error(StatusErrorCode::ConfigurationMissing)));
      return {};
    }
    completion(StatusResult<NetworkStatus>::Success(NetworkStatus{
        .connectivity = NetworkConnectivity::Online,
        .transport = NetworkTransport::Wifi,
        .is_vpn = false,
        .is_metered = false,
        .is_constrained = false,
    }));
    return {};
  }

  StatusResult<StopOperation> StartNetworkMonitor(NetworkCallback receiver) override {
    if (!has_network_permission) {
      return StatusResult<StopOperation>::Failure(Error(StatusErrorCode::ConfigurationMissing));
    }
    receiver(StatusResult<NetworkStatus>::Success(NetworkStatus{
        .connectivity = NetworkConnectivity::Online,
        .transport = NetworkTransport::Wifi,
        .is_vpn = false,
        .is_metered = false,
        .is_constrained = false,
    }));
    return StatusResult<StopOperation>::Success([] {});
  }

  StopOperation QueryPowerStatus(std::function<void(StatusResult<PowerStatus>)> completion) override {
    completion(StatusResult<PowerStatus>::Success(PowerStatus{
        .source = PowerSource::Battery,
        .battery_status = BatteryStatus::Discharging,
        .battery_percent = 54,
        .is_power_saver = true,
    }));
    return {};
  }

  StatusResult<StopOperation> StartPowerMonitor(PowerCallback receiver) override {
    receiver(StatusResult<PowerStatus>::Success(PowerStatus{
        .source = PowerSource::Battery,
        .battery_status = BatteryStatus::Discharging,
        .battery_percent = 54,
        .is_power_saver = true,
    }));
    return StatusResult<StopOperation>::Success([] {});
  }

  StopOperation SetKeepAwake(const KeepAwakeTarget& target,
                             std::function<void(StatusResult<void>)> completion) override {
    if (target.keep_system && !has_wake_lock_permission) {
      completion(StatusResult<void>::Failure(Error(StatusErrorCode::ConfigurationMissing)));
      return {};
    }
    partial_wake_lock_held = target.keep_system;
    display_flag_on = target.keep_display;
    completion(StatusResult<void>::Success());
    return {};
  }

  void ReleaseAllKeepAwake() noexcept override {
    partial_wake_lock_held = false;
    display_flag_on = false;
  }
};

void TestAndroidPermissionAndKeepAwakeContract() {
  auto backend = std::make_shared<AndroidContractBackend>();
  const Application app{DummyApp, {.application_hooks = {[backend](ApplicationContext& ctx) {
                          InstallService(ctx, [backend](Runtime&) { return backend; });
                        }}}};
  TestRuntime runtime(app);

  const auto status = UseSystemStatus();
  const auto tasks = UseApplicationTaskScope();

  std::optional<StatusErrorCode> missing_wake_err;
  KeepAwakeGuard display_guard;
  KeepAwakeGuard system_guard;

  tasks.Launch([status, backend, &missing_wake_err, &display_guard, &system_guard]() -> Task<void> {
    auto sys_fail = co_await status.AcquireKeepAwakeAsync(KeepAwakeMode::System);
    Check(!sys_fail.Succeeded(), "Missing WAKE_LOCK must fail.");
    missing_wake_err = sys_fail.Error().code;

    auto disp = co_await status.AcquireKeepAwakeAsync(KeepAwakeMode::Display, {.reason = "Video"});
    Check(disp.Succeeded(), "Display keep-awake needs no WAKE_LOCK permission.");
    display_guard = std::move(disp).Value();

    backend->has_wake_lock_permission = true;
    auto sys_ok = co_await status.AcquireKeepAwakeAsync(KeepAwakeMode::System, {.reason = "Download"});
    Check(sys_ok.Succeeded(), "System keep-awake should succeed when WAKE_LOCK is declared.");
    system_guard = std::move(sys_ok).Value();
  });
  runtime.Pump();

  Check(missing_wake_err == StatusErrorCode::ConfigurationMissing,
        "Expected ConfigurationMissing without WAKE_LOCK.");
  Check(backend->display_flag_on && backend->partial_wake_lock_held,
        "Both Display flag and PARTIAL_WAKE_LOCK should be held.");

  display_guard.Release();
  Check(!backend->display_flag_on && backend->partial_wake_lock_held,
        "Releasing Display must keep PARTIAL_WAKE_LOCK active.");
  system_guard.Release();
  Check(!backend->partial_wake_lock_held, "All Android locks must clear.");
}

} // namespace

int main() {
  try {
    TestAndroidPermissionAndKeepAwakeContract();
    std::cout << "systemstatus_android_tests passed.\n";
    return 0;
  } catch (const std::exception& ex) {
    std::cerr << "systemstatus_android_tests failed: " << ex.what() << "\n";
    return 1;
  }
}
