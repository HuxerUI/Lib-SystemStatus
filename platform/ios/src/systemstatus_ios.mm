#if defined(__APPLE__)

#include <TargetConditionals.h>

#if TARGET_OS_IPHONE

#include "../../../src/platform_backend.h"

#import <Foundation/Foundation.h>
#import <Network/Network.h>
#import <UIKit/UIKit.h>

#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <utility>

namespace huxerui::systemstatus::detail {

namespace {

bool IsVpnInterfaceName(const char* name) noexcept {
  if (!name) return false;
  return std::strncmp(name, "utun", 4) == 0 || std::strncmp(name, "ipsec", 5) == 0 ||
         std::strncmp(name, "ppp", 3) == 0 || std::strncmp(name, "tun", 3) == 0 ||
         std::strncmp(name, "wg", 2) == 0;
}

NetworkStatus ConvertNwPath(nw_path_t path) {
  NetworkStatus status;
  status.observed_at = std::chrono::steady_clock::now();
  if (!path) return status;

  const nw_path_status_t nw_status = nw_path_get_status(path);
  switch (nw_status) {
    case nw_path_status_satisfied:
      status.connectivity = NetworkConnectivity::Online;
      break;
    case nw_path_status_satisfiable:
      status.connectivity = NetworkConnectivity::LocalOnly;
      break;
    case nw_path_status_unsatisfied:
    case nw_path_status_invalid:
    default:
      status.connectivity = NetworkConnectivity::Offline;
      break;
  }

  if (status.connectivity == NetworkConnectivity::Offline) {
    status.transport = NetworkTransport::None;
    status.is_vpn = false;
    status.is_metered = false;
    status.is_constrained = false;
    return status;
  }

  if (nw_path_uses_interface_type(path, nw_interface_type_wired)) {
    status.transport = NetworkTransport::Ethernet;
  } else if (nw_path_uses_interface_type(path, nw_interface_type_wifi)) {
    status.transport = NetworkTransport::Wifi;
  } else if (nw_path_uses_interface_type(path, nw_interface_type_cellular)) {
    status.transport = NetworkTransport::Cellular;
  } else if (nw_path_uses_interface_type(path, nw_interface_type_other)) {
    status.transport = NetworkTransport::Other;
  } else {
    status.transport = NetworkTransport::Unknown;
  }

  __block bool has_vpn = false;
  nw_path_enumerate_interfaces(path, ^bool(nw_interface_t interface) {
    if (IsVpnInterfaceName(nw_interface_get_name(interface))) {
      has_vpn = true;
    }
    return true;
  });
  status.is_vpn = has_vpn;
  status.is_metered = nw_path_is_expensive(path);
  status.is_constrained = nw_path_is_constrained(path);
  return status;
}

PowerStatus ReadIosPowerStatusOnMain() {
  PowerStatus status;
  status.observed_at = std::chrono::steady_clock::now();
  status.is_power_saver = [NSProcessInfo processInfo].lowPowerModeEnabled ? true : false;

  UIDevice* device = [UIDevice currentDevice];
  const UIDeviceBatteryState battery = device.batteryState;
  switch (battery) {
    case UIDeviceBatteryStateUnplugged:
      status.source = PowerSource::Battery;
      status.battery_status = BatteryStatus::Discharging;
      break;
    case UIDeviceBatteryStateCharging:
      status.source = PowerSource::External;
      status.battery_status = BatteryStatus::Charging;
      break;
    case UIDeviceBatteryStateFull:
      status.source = PowerSource::External;
      status.battery_status = BatteryStatus::Full;
      break;
    case UIDeviceBatteryStateUnknown:
    default:
      status.source = PowerSource::Unknown;
      status.battery_status = BatteryStatus::Unknown;
      break;
  }

  const float level = device.batteryLevel;
  if (level >= 0.0F && level <= 1.0F) {
    status.battery_percent = SanitizeBatteryPercent(static_cast<int>(std::lround(level * 100.0F)));
  }
  return status;
}

void RunOnMainSync(void (^block)(void)) {
  if ([NSThread isMainThread]) {
    block();
  } else {
    dispatch_sync(dispatch_get_main_queue(), block);
  }
}

class IosPlatformBackend final : public PlatformBackend {
public:
  ~IosPlatformBackend() override { ReleaseAllKeepAwake(); }

  StatusResult<SystemStatusCapabilities> QueryCapabilities() override {
    SystemStatusCapabilities caps;
    caps.network.can_query = true;
    caps.network.can_subscribe = true;
    caps.network.reports_transport = true;
    caps.network.reports_metered = true;
    caps.network.reports_constrained = true;

    caps.power.can_query = true;
    caps.power.can_subscribe = true;
    caps.power.reports_source = true;
    caps.power.reports_battery_status = true;
    caps.power.reports_battery_percent = true;
    caps.power.reports_power_saver = true;

    caps.keep_awake.supports_system = false;
    caps.keep_awake.supports_display = true;
    caps.keep_awake.requires_foreground = true;
    caps.keep_awake.releases_on_background = false;
    return StatusResult<SystemStatusCapabilities>::Success(caps);
  }

  StopOperation QueryNetworkStatus(std::function<void(StatusResult<NetworkStatus>)> completion) override {
    nw_path_monitor_t monitor = nw_path_monitor_create();
    if (!monitor) {
      completion(StatusResult<NetworkStatus>::Failure(
          Error(StatusErrorCode::QueryFailed, "Failed to create NWPathMonitor.")));
      return {};
    }

    auto done = std::make_shared<std::atomic<bool>>(false);
    auto shared_completion =
        std::make_shared<std::function<void(StatusResult<NetworkStatus>)>>(std::move(completion));
    dispatch_queue_t queue =
        dispatch_queue_create("org.huxerui.systemstatus.network.query", DISPATCH_QUEUE_SERIAL);

    nw_path_monitor_set_queue(monitor, queue);
    nw_path_monitor_set_update_handler(monitor, ^(nw_path_t path) {
      if (done->exchange(true, std::memory_order_acq_rel)) return;
      nw_path_monitor_cancel(monitor);
      (*shared_completion)(StatusResult<NetworkStatus>::Success(ConvertNwPath(path)));
    });
    nw_path_monitor_start(monitor);

    return [monitor, done] {
      done->store(true, std::memory_order_release);
      nw_path_monitor_cancel(monitor);
    };
  }

  StatusResult<StopOperation> StartNetworkMonitor(NetworkCallback receiver) override {
    nw_path_monitor_t monitor = nw_path_monitor_create();
    if (!monitor) {
      return StatusResult<StopOperation>::Failure(
          Error(StatusErrorCode::SubscribeFailed, "Failed to create NWPathMonitor."));
    }

    auto active = std::make_shared<std::atomic<bool>>(true);
    auto shared_receiver = std::make_shared<NetworkCallback>(std::move(receiver));
    dispatch_queue_t queue =
        dispatch_queue_create("org.huxerui.systemstatus.network.monitor", DISPATCH_QUEUE_SERIAL);

    nw_path_monitor_set_queue(monitor, queue);
    nw_path_monitor_set_update_handler(monitor, ^(nw_path_t path) {
      if (!active->load(std::memory_order_acquire)) return;
      (*shared_receiver)(StatusResult<NetworkStatus>::Success(ConvertNwPath(path)));
    });
    nw_path_monitor_start(monitor);

    return StatusResult<StopOperation>::Success([monitor, active] {
      if (!active->exchange(false, std::memory_order_acq_rel)) return;
      nw_path_monitor_cancel(monitor);
    });
  }

  StopOperation QueryPowerStatus(std::function<void(StatusResult<PowerStatus>)> completion) override {
    PowerStatus snapshot;
    RunOnMainSync(^{
      UIDevice* device = [UIDevice currentDevice];
      const BOOL was_enabled = device.batteryMonitoringEnabled;
      if (!was_enabled) device.batteryMonitoringEnabled = YES;
      snapshot = ReadIosPowerStatusOnMain();
      if (!was_enabled && battery_monitor_refs_ == 0) {
        device.batteryMonitoringEnabled = NO;
      }
    });
    completion(StatusResult<PowerStatus>::Success(snapshot));
    return {};
  }

  StatusResult<StopOperation> StartPowerMonitor(PowerCallback receiver) override {
    auto active = std::make_shared<std::atomic<bool>>(true);
    auto shared_receiver = std::make_shared<PowerCallback>(std::move(receiver));

    RunOnMainSync(^{
      if (battery_monitor_refs_++ == 0) {
        [UIDevice currentDevice].batteryMonitoringEnabled = YES;
      }
    });

    auto emit = ^{
      if (!active->load(std::memory_order_acquire)) return;
      (*shared_receiver)(StatusResult<PowerStatus>::Success(ReadIosPowerStatusOnMain()));
    };

    NSNotificationCenter* center = [NSNotificationCenter defaultCenter];
    id state_obs = [center addObserverForName:UIDeviceBatteryStateDidChangeNotification
                                       object:nil
                                        queue:[NSOperationQueue mainQueue]
                                   usingBlock:^(NSNotification*) { emit(); }];
    id level_obs = [center addObserverForName:UIDeviceBatteryLevelDidChangeNotification
                                       object:nil
                                        queue:[NSOperationQueue mainQueue]
                                   usingBlock:^(NSNotification*) { emit(); }];
    id saver_obs = [center addObserverForName:NSProcessInfoPowerStateDidChangeNotification
                                       object:nil
                                        queue:[NSOperationQueue mainQueue]
                                   usingBlock:^(NSNotification*) { emit(); }];

    RunOnMainSync(emit);

    return StatusResult<StopOperation>::Success([this, active, state_obs, level_obs, saver_obs] {
      if (!active->exchange(false, std::memory_order_acq_rel)) return;
      NSNotificationCenter* center = [NSNotificationCenter defaultCenter];
      if (state_obs) [center removeObserver:state_obs];
      if (level_obs) [center removeObserver:level_obs];
      if (saver_obs) [center removeObserver:saver_obs];
      RunOnMainSync(^{
        if (battery_monitor_refs_ > 0 && --battery_monitor_refs_ == 0) {
          [UIDevice currentDevice].batteryMonitoringEnabled = NO;
        }
      });
    });
  }

  StopOperation SetKeepAwake(const KeepAwakeTarget& target,
                             std::function<void(StatusResult<void>)> completion) override {
    if (target.keep_system) {
      completion(StatusResult<void>::Failure(
          Error(StatusErrorCode::Unsupported, "KeepAwakeMode::System is unsupported on iOS.")));
      return {};
    }

    RunOnMainSync(^{
      [UIApplication sharedApplication].idleTimerDisabled = target.keep_display ? YES : NO;
      display_awake_applied_ = target.keep_display;
    });
    completion(StatusResult<void>::Success());
    return {};
  }

  void ReleaseAllKeepAwake() noexcept override {
    if (!display_awake_applied_) return;
    RunOnMainSync(^{
      [UIApplication sharedApplication].idleTimerDisabled = NO;
      display_awake_applied_ = false;
    });
  }

private:
  int battery_monitor_refs_ = 0;
  bool display_awake_applied_ = false;
};

} // namespace

std::shared_ptr<PlatformBackend> CreatePlatformBackend(Runtime&) {
  return std::make_shared<IosPlatformBackend>();
}

} // namespace huxerui::systemstatus::detail

#endif
#endif
