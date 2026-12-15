#include "platform_backend.h"
#include "systemstatus_test_runtime.h"

#include <atomic>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace huxerui;
using namespace huxerui::systemstatus;
using namespace huxerui::systemstatus::detail;
using huxerui::systemstatus::testing::Check;
using huxerui::systemstatus::testing::TestRuntime;

View DummyApp() {
  return View{};
}

class FakeBackend final : public PlatformBackend {
public:
  SystemStatusCapabilities capabilities = [] {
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
                       .requires_foreground = false,
                       .releases_on_background = false};
    return caps;
  }();

  NetworkStatus current_network{
      .connectivity = NetworkConnectivity::Online,
      .transport = NetworkTransport::Wifi,
      .is_vpn = false,
      .is_metered = false,
      .is_constrained = false,
  };

  PowerStatus current_power{
      .source = PowerSource::Battery,
      .battery_status = BatteryStatus::Discharging,
      .battery_percent = 72,
      .is_power_saver = false,
  };

  bool defer_keep_awake = false;
  std::optional<StatusError> fail_keep_awake_error;

  int network_monitor_starts = 0;
  int network_monitor_stops = 0;
  int power_monitor_starts = 0;
  int power_monitor_stops = 0;
  int release_all_calls = 0;
  int network_queries = 0;
  int power_queries = 0;
  std::vector<KeepAwakeTarget> applied_targets;
  std::vector<ApplicationLifecycleState> lifecycle_events;

  NetworkCallback active_network_receiver;
  PowerCallback active_power_receiver;
  std::function<void(StatusResult<void>)> pending_keep_awake_completion;

  StatusResult<SystemStatusCapabilities> QueryCapabilities() override {
    return StatusResult<SystemStatusCapabilities>::Success(capabilities);
  }

  StopOperation QueryNetworkStatus(std::function<void(StatusResult<NetworkStatus>)> completion) override {
    ++network_queries;
    completion(StatusResult<NetworkStatus>::Success(current_network));
    return {};
  }

  StatusResult<StopOperation> StartNetworkMonitor(NetworkCallback receiver) override {
    ++network_monitor_starts;
    active_network_receiver = std::move(receiver);
    active_network_receiver(StatusResult<NetworkStatus>::Success(current_network));
    return StatusResult<StopOperation>::Success([this] {
      ++network_monitor_stops;
      active_network_receiver = {};
    });
  }

  StopOperation QueryPowerStatus(std::function<void(StatusResult<PowerStatus>)> completion) override {
    ++power_queries;
    completion(StatusResult<PowerStatus>::Success(current_power));
    return {};
  }

  StatusResult<StopOperation> StartPowerMonitor(PowerCallback receiver) override {
    ++power_monitor_starts;
    active_power_receiver = std::move(receiver);
    active_power_receiver(StatusResult<PowerStatus>::Success(current_power));
    return StatusResult<StopOperation>::Success([this] {
      ++power_monitor_stops;
      active_power_receiver = {};
    });
  }

  StopOperation SetKeepAwake(const KeepAwakeTarget& target,
                             std::function<void(StatusResult<void>)> completion) override {
    applied_targets.push_back(target);
    if (defer_keep_awake) {
      pending_keep_awake_completion = std::move(completion);
      return [this] { pending_keep_awake_completion = {}; };
    }
    if (fail_keep_awake_error) {
      completion(StatusResult<void>::Failure(*fail_keep_awake_error));
      return {};
    }
    completion(StatusResult<void>::Success());
    return {};
  }

  void ReleaseAllKeepAwake() noexcept override { ++release_all_calls; }

  void OnLifecycleChanged(ApplicationLifecycleState lifecycle) override {
    lifecycle_events.push_back(lifecycle);
  }
};

void TestDualAcquisitionAndCapabilities() {
  auto backend = std::make_shared<FakeBackend>();
  const Application app{DummyApp, {.application_hooks = {[backend](ApplicationContext& ctx) {
                          InstallService(ctx, [backend](Runtime&) { return backend; });
                        }}}};
  TestRuntime runtime(app);

  auto by_service = UseService<SystemStatus>();
  auto by_helper = UseSystemStatus();

  const auto caps1 = by_service->GetCapabilities();
  const auto caps2 = by_helper.GetCapabilities();
  Check(caps1.Succeeded() && caps2.Succeeded(), "Capabilities query should succeed.");
  Check(caps1.Value() == caps2.Value(), "UseService<SystemStatus> and UseSystemStatus should match.");
  Check(caps1->network.can_query && caps1->network.reports_metered, "Network caps mismatch.");
  Check(caps1->power.reports_battery_percent && caps1->power.reports_power_saver, "Power caps mismatch.");
  Check(caps1->keep_awake.supports_system && caps1->keep_awake.supports_display, "KeepAwake caps mismatch.");
}

void TestQueriesAndSharedDeduplicatedSubscriptions() {
  auto backend = std::make_shared<FakeBackend>();
  const Application app{DummyApp, {.application_hooks = {[backend](ApplicationContext& ctx) {
                          InstallService(ctx, [backend](Runtime&) { return backend; });
                        }}}};
  TestRuntime runtime(app);

  const auto status = UseSystemStatus();
  const auto tasks = UseApplicationTaskScope();

  std::optional<NetworkStatus> queried_net;
  std::optional<PowerStatus> queried_pwr;
  tasks.Launch([status, &queried_net, &queried_pwr]() -> Task<void> {
    const auto net = co_await status.QueryNetworkStatusAsync();
    Check(net.Succeeded(), "Network query should succeed.");
    queried_net = net.Value();

    const auto pwr = co_await status.QueryPowerStatusAsync();
    Check(pwr.Succeeded(), "Power query should succeed.");
    queried_pwr = pwr.Value();
  });
  runtime.Pump();

  Check(queried_net.has_value() && queried_net->IsOnline(), "Expected initial online status.");
  Check(queried_net->transport == NetworkTransport::Wifi, "Expected Wifi transport.");
  Check(queried_pwr.has_value() && queried_pwr->battery_percent == 72, "Expected 72% battery.");

  std::vector<NetworkStatus> net_events_1;
  std::vector<NetworkStatus> net_events_2;

  auto sub1_res = status.SubscribeNetwork([&](StatusResult<NetworkStatus> update) {
    Check(update.Succeeded(), "Sub1 should receive success.");
    net_events_1.push_back(update.Value());
  });
  Check(sub1_res.Succeeded(), "Sub1 admission should succeed.");
  auto sub1 = std::move(sub1_res).Value();
  runtime.Pump();
  Check(net_events_1.size() == 1, "Sub1 should receive initial snapshot.");
  Check(backend->network_monitor_starts == 1, "Single OS network monitor should start.");

  auto sub2_res = status.SubscribeNetwork(
      [&](StatusResult<NetworkStatus> update) {
        Check(update.Succeeded(), "Sub2 should receive success.");
        net_events_2.push_back(update.Value());
      },
      {.emit_initial = false});
  Check(sub2_res.Succeeded(), "Sub2 admission should succeed.");
  auto sub2 = std::move(sub2_res).Value();
  runtime.Pump();
  Check(backend->network_monitor_starts == 1, "Second subscriber must reuse existing OS monitor.");
  Check(net_events_2.empty(), "emit_initial=false should not replay initial snapshot.");

  backend->active_network_receiver(StatusResult<NetworkStatus>::Success(backend->current_network));
  runtime.Pump();
  Check(net_events_1.size() == 1 && net_events_2.empty(), "Identical snapshots must be deduplicated.");

  NetworkStatus cellular{
      .connectivity = NetworkConnectivity::Online,
      .transport = NetworkTransport::Cellular,
      .is_vpn = true,
      .is_metered = true,
      .is_constrained = true,
  };
  backend->active_network_receiver(StatusResult<NetworkStatus>::Success(cellular));
  runtime.Pump();
  Check(net_events_1.size() == 2 && net_events_2.size() == 1, "Distinct transition must reach both subscribers.");
  Check(net_events_2.back().transport == NetworkTransport::Cellular && net_events_2.back().is_vpn == true,
        "Cellular + VPN fields must propagate.");

  sub1.Stop();
  Check(!sub1.IsActive(), "Stopped subscription must report inactive.");
  Check(backend->network_monitor_stops == 0, "Monitor must stay alive while sub2 remains active.");

  sub2.Stop();
  Check(backend->network_monitor_stops == 1, "Monitor must stop when final subscriber stops.");
}

void TestKeepAwakeRefCountingAndDowngrade() {
  auto backend = std::make_shared<FakeBackend>();
  const Application app{DummyApp, {.application_hooks = {[backend](ApplicationContext& ctx) {
                          InstallService(ctx, [backend](Runtime&) { return backend; });
                        }}}};
  TestRuntime runtime(app);
  const auto status = UseSystemStatus();
  const auto tasks = UseApplicationTaskScope();

  KeepAwakeGuard sys_guard;
  KeepAwakeGuard disp_guard_1;
  KeepAwakeGuard disp_guard_2;

  tasks.Launch([status, &sys_guard, &disp_guard_1, &disp_guard_2]() -> Task<void> {
    auto r1 = co_await status.AcquireKeepAwakeAsync(KeepAwakeMode::System, {.reason = "Sync job"});
    Check(r1.Succeeded(), "System acquire should succeed.");
    sys_guard = std::move(r1).Value();

    auto r2 = co_await status.AcquireKeepAwakeAsync(KeepAwakeMode::Display, {.reason = "Video playback"});
    Check(r2.Succeeded(), "Display acquire #1 should succeed.");
    disp_guard_1 = std::move(r2).Value();

    auto r3 = co_await status.AcquireKeepAwakeAsync(KeepAwakeMode::Display, {.reason = "Video playback 2"});
    Check(r3.Succeeded(), "Display acquire #2 should succeed.");
    disp_guard_2 = std::move(r3).Value();
  });
  runtime.Pump();

  Check(status.IsKeepAwakeActive(KeepAwakeMode::System), "System mode should be active.");
  Check(status.IsKeepAwakeActive(KeepAwakeMode::Display), "Display mode should be active.");
  Check(backend->applied_targets.size() == 3, "Expected three acquire reconciliations.");
  Check(backend->applied_targets[0].keep_system && !backend->applied_targets[0].keep_display,
        "First target should be system-only.");
  Check(backend->applied_targets[1].keep_system && backend->applied_targets[1].keep_display,
        "Second target should hold both system and display.");

  disp_guard_1.Release();
  Check(!disp_guard_1.IsActive(), "Released guard must report inactive.");
  Check(status.IsKeepAwakeActive(KeepAwakeMode::Display), "Display must stay active while disp_guard_2 lives.");

  disp_guard_2.Release();
  Check(!status.IsKeepAwakeActive(KeepAwakeMode::Display), "Display must become inactive once both guards release.");
  Check(status.IsKeepAwakeActive(KeepAwakeMode::System), "System must remain active after display downgrade.");
  Check(backend->applied_targets.back().keep_system && !backend->applied_targets.back().keep_display,
        "Backend target should downgrade to system-only.");

  sys_guard.Release();
  Check(!status.IsKeepAwakeActive(KeepAwakeMode::System), "All modes must be inactive after final release.");
  Check(!backend->applied_targets.back().keep_system && !backend->applied_targets.back().keep_display,
        "Backend target should clear both flags.");
}

void TestCrossThreadGuardAndSubscriptionRelease() {
  auto backend = std::make_shared<FakeBackend>();
  const Application app{DummyApp, {.application_hooks = {[backend](ApplicationContext& ctx) {
                          InstallService(ctx, [backend](Runtime&) { return backend; });
                        }}}};
  TestRuntime runtime(app);
  const auto status = UseSystemStatus();
  const auto tasks = UseApplicationTaskScope();

  KeepAwakeGuard guard;
  tasks.Launch([status, &guard]() -> Task<void> {
    auto res = co_await status.AcquireKeepAwakeAsync(KeepAwakeMode::Display, {.reason = "Cross-thread"});
    Check(res.Succeeded(), "Acquire should succeed.");
    guard = std::move(res).Value();
  });
  runtime.Pump();

  auto sub_res = status.SubscribePower([](StatusResult<PowerStatus>) {});
  Check(sub_res.Succeeded(), "Power subscribe should succeed.");
  auto sub = std::move(sub_res).Value();
  runtime.Pump();

  std::thread worker([g = std::move(guard), s = std::move(sub)]() mutable {
    g.Release();
    s.Stop();
    Check(!g.IsActive(), "Worker release must immediately mark guard inactive.");
    Check(!s.IsActive(), "Worker stop must immediately mark subscription inactive.");
  });
  worker.join();

  runtime.Pump();
  Check(!status.IsKeepAwakeActive(KeepAwakeMode::Display), "Cross-thread release must reconcile on app thread.");
  Check(backend->power_monitor_stops == 1, "Cross-thread stop must release OS power monitor.");
}

void TestValidationUnsupportedAndCancellation() {
  auto backend = std::make_shared<FakeBackend>();
  backend->capabilities.keep_awake.supports_system = false;
  const Application app{DummyApp, {.application_hooks = {[backend](ApplicationContext& ctx) {
                          InstallService(ctx, [backend](Runtime&) { return backend; });
                        }}}};
  TestRuntime runtime(app);
  const auto status = UseSystemStatus();
  const auto tasks = UseApplicationTaskScope();

  auto bad_net = status.SubscribeNetwork({});
  Check(!bad_net.Succeeded() && bad_net.Error().code == StatusErrorCode::InvalidArgument,
        "Empty network callback must fail with InvalidArgument.");

  auto bad_pwr = status.SubscribePower({});
  Check(!bad_pwr.Succeeded() && bad_pwr.Error().code == StatusErrorCode::InvalidArgument,
        "Empty power callback must fail with InvalidArgument.");

  std::optional<StatusErrorCode> err_unsupported;
  std::optional<StatusErrorCode> err_long_reason;
  std::optional<StatusErrorCode> err_invalid_utf8;
  tasks.Launch([status, &err_unsupported, &err_long_reason, &err_invalid_utf8]() -> Task<void> {
    auto r1 = co_await status.AcquireKeepAwakeAsync(KeepAwakeMode::System);
    Check(!r1.Succeeded(), "Unsupported System mode must fail.");
    err_unsupported = r1.Error().code;

    auto r2 = co_await status.AcquireKeepAwakeAsync(
        KeepAwakeMode::Display, {.reason = std::string(kMaxKeepAwakeReasonBytes + 1, 'a')});
    Check(!r2.Succeeded(), "Oversized reason must fail.");
    err_long_reason = r2.Error().code;

    auto r3 = co_await status.AcquireKeepAwakeAsync(KeepAwakeMode::Display, {.reason = std::string("\xFF\xFE")});
    Check(!r3.Succeeded(), "Invalid UTF-8 reason must fail.");
    err_invalid_utf8 = r3.Error().code;
  });
  runtime.Pump();

  Check(err_unsupported == StatusErrorCode::Unsupported, "Expected Unsupported error code.");
  Check(err_long_reason == StatusErrorCode::InvalidArgument, "Expected InvalidArgument for long reason.");
  Check(err_invalid_utf8 == StatusErrorCode::InvalidArgument, "Expected InvalidArgument for invalid UTF-8.");

  backend->defer_keep_awake = true;
  bool completed_after_cancel = false;
  auto handle = tasks.Launch([status, &completed_after_cancel]() -> Task<void> {
    auto res = co_await status.AcquireKeepAwakeAsync(KeepAwakeMode::Display, {.reason = "Cancelable"});
    if (res.Succeeded()) completed_after_cancel = true;
  });
  runtime.Pump();
  Check(static_cast<bool>(backend->pending_keep_awake_completion), "Deferred acquire should be pending.");
  handle.Cancel();
  runtime.Pump();
  Check(!completed_after_cancel, "Canceled Task must not resume.");
  Check(!status.IsKeepAwakeActive(KeepAwakeMode::Display), "Canceled acquire must not leave active lease.");
}

void TestRuntimeShutdownReleasesAllLocks() {
  auto backend = std::make_shared<FakeBackend>();
  const Application app{DummyApp, {.application_hooks = {[backend](ApplicationContext& ctx) {
                          InstallService(ctx, [backend](Runtime&) { return backend; });
                        }}}};
  TestRuntime runtime(app);
  const auto status = UseSystemStatus();
  const auto tasks = UseApplicationTaskScope();

  KeepAwakeGuard guard;
  tasks.Launch([status, &guard]() -> Task<void> {
    auto res = co_await status.AcquireKeepAwakeAsync(KeepAwakeMode::Display, {.reason = "Shutdown test"});
    Check(res.Succeeded(), "Acquire should succeed.");
    guard = std::move(res).Value();
  });
  runtime.Pump();
  Check(guard.IsActive(), "Guard should be active before shutdown.");

  auto sub_res = status.SubscribeNetwork([](StatusResult<NetworkStatus>) {});
  Check(sub_res.Succeeded(), "Network subscribe should succeed.");
  auto sub = std::move(sub_res).Value();

  runtime.Shutdown();

  Check(backend->release_all_calls == 1, "Shutdown must invoke ReleaseAllKeepAwake.");
  Check(backend->network_monitor_stops == 1, "Shutdown must stop active network monitor.");
  Check(!guard.IsActive(), "Guard must become inactive immediately on Runtime shutdown.");
  Check(!sub.IsActive(), "Subscription must become inactive immediately on Runtime shutdown.");

  const auto after_caps = status.GetCapabilities();
  Check(!after_caps.Succeeded() && after_caps.Error().code == StatusErrorCode::Closed,
        "Operations after shutdown must report Closed.");
  guard.Release();
  sub.Stop();
}

} // namespace

int main() {
  try {
    TestDualAcquisitionAndCapabilities();
    TestQueriesAndSharedDeduplicatedSubscriptions();
    TestKeepAwakeRefCountingAndDowngrade();
    TestCrossThreadGuardAndSubscriptionRelease();
    TestValidationUnsupportedAndCancellation();
    TestRuntimeShutdownReleasesAllLocks();
    std::cout << "systemstatus_contract_tests passed.\n";
    return 0;
  } catch (const std::exception& ex) {
    std::cerr << "systemstatus_contract_tests failed: " << ex.what() << "\n";
    return 1;
  }
}
