#include "platform_backend.h"
#include "systemstatus_test_runtime.h"

#include <emscripten.h>

#include <iostream>
#include <memory>
#include <optional>
#include <vector>

namespace {

using namespace huxerui;
using namespace huxerui::systemstatus;
using huxerui::systemstatus::testing::Check;
using huxerui::systemstatus::testing::TestRuntime;

View DummyApp() {
  return View{};
}

struct WebTestContext {
  std::unique_ptr<Application> app;
  std::unique_ptr<TestRuntime> runtime;
  std::optional<SystemStatus> status;
  std::vector<NetworkStatus> net_events;
  std::vector<PowerStatus> power_events;
  Subscription net_sub;
  Subscription power_sub;
  KeepAwakeGuard display_guard;
  std::optional<NetworkStatus> queried_net;
  std::optional<PowerStatus> queried_power;
  std::optional<StatusErrorCode> system_mode_error;
  bool keep_awake_acquired = false;
};

std::unique_ptr<WebTestContext> g_ctx;

} // namespace

extern "C" {

EMSCRIPTEN_KEEPALIVE
int huxerui_systemstatus_run_web_tests(int phase) {
  try {
    if (phase == 0) {
      g_ctx = std::make_unique<WebTestContext>();
      g_ctx->app = std::make_unique<Application>(
          DummyApp, AppOptions{.application_hooks = {huxerui::systemstatus::Install}});
      g_ctx->runtime = std::make_unique<TestRuntime>(*g_ctx->app);
      g_ctx->status = UseSystemStatus();

      const auto caps = g_ctx->status->GetCapabilities();
      Check(caps.Succeeded(), "Web capabilities query must succeed.");
      Check(caps->network.can_query && caps->network.can_subscribe, "Web network caps expected.");
      Check(caps->network.reports_transport && caps->network.reports_constrained,
            "Mocked navigator.connection capabilities expected.");
      Check(caps->power.can_query && caps->power.can_subscribe && !caps->power.reports_power_saver,
            "Mocked navigator.getBattery capabilities expected.");
      Check(!caps->keep_awake.supports_system && caps->keep_awake.supports_display &&
                caps->keep_awake.releases_on_background,
            "Web keep-awake capabilities mismatch.");

      auto net_sub = g_ctx->status->SubscribeNetwork([](StatusResult<NetworkStatus> update) {
        Check(update.Succeeded(), "Web network update should succeed.");
        g_ctx->net_events.push_back(update.Value());
      });
      Check(net_sub.Succeeded(), "Web network subscribe must succeed.");
      g_ctx->net_sub = std::move(net_sub).Value();

      auto pwr_sub = g_ctx->status->SubscribePower([](StatusResult<PowerStatus> update) {
        Check(update.Succeeded(), "Web power update should succeed.");
        g_ctx->power_events.push_back(update.Value());
      });
      Check(pwr_sub.Succeeded(), "Web power subscribe must succeed.");
      g_ctx->power_sub = std::move(pwr_sub).Value();

      const auto tasks = UseApplicationTaskScope();
      tasks.Launch([]() -> Task<void> {
        const auto net = co_await g_ctx->status->QueryNetworkStatusAsync();
        Check(net.Succeeded(), "Web network query should succeed.");
        g_ctx->queried_net = net.Value();

        const auto pwr = co_await g_ctx->status->QueryPowerStatusAsync();
        Check(pwr.Succeeded(), "Web power query should succeed.");
        g_ctx->queried_power = pwr.Value();

        auto sys = co_await g_ctx->status->AcquireKeepAwakeAsync(KeepAwakeMode::System);
        Check(!sys.Succeeded(), "Web System mode must fail.");
        g_ctx->system_mode_error = sys.Error().code;

        auto disp = co_await g_ctx->status->AcquireKeepAwakeAsync(KeepAwakeMode::Display,
                                                                  {.reason = "Web test"});
        Check(disp.Succeeded(), "Web Display WakeLock should succeed.");
        g_ctx->display_guard = std::move(disp).Value();
        g_ctx->keep_awake_acquired = true;
      });
      g_ctx->runtime->Pump();
      return 0;
    }

    if (phase == 100) {
      if (g_ctx && g_ctx->runtime) g_ctx->runtime->Pump();
      return 0;
    }

    if (phase == 1) {
      g_ctx->runtime->Pump();
      Check(g_ctx->queried_net.has_value() && g_ctx->queried_net->IsOnline(),
            "Expected initial online network.");
      Check(g_ctx->queried_net->transport == NetworkTransport::Wifi, "Expected Wifi transport.");
      Check(g_ctx->queried_power.has_value() && g_ctx->queried_power->battery_percent == 80,
            "Expected 80% battery.");
      Check(g_ctx->system_mode_error == StatusErrorCode::Unsupported,
            "Web System mode must return Unsupported.");
      Check(g_ctx->keep_awake_acquired && g_ctx->display_guard.IsActive(),
            "Web Display guard must be active.");
      Check(g_ctx->net_events.size() == 1 && g_ctx->power_events.size() == 1,
            "Expected initial network and power events.");
      return 0;
    }

    if (phase == 2) {
      g_ctx->runtime->Pump();
      Check(g_ctx->net_events.size() == 2 && !g_ctx->net_events.back().IsOnline(),
            "Expected offline transition event.");
      Check(g_ctx->power_events.size() == 2 && g_ctx->power_events.back().battery_percent == 45 &&
                g_ctx->power_events.back().source == PowerSource::Battery,
            "Expected discharging 45% power transition event.");

      g_ctx->display_guard.Release();
      g_ctx->net_sub.Stop();
      g_ctx->power_sub.Stop();
      g_ctx->runtime->Pump();
      g_ctx.reset();
      return 0;
    }

    return 2;
  } catch (const std::exception& ex) {
    std::cerr << "systemstatus_web_tests failed (phase " << phase << "): " << ex.what() << "\n";
    return 1;
  }
}

} // extern "C"

int main() {
  return 0;
}
