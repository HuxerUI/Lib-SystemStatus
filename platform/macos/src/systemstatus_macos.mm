#if defined(__APPLE__)

#include <TargetConditionals.h>

#if TARGET_OS_OSX

#include "../../../src/platform_backend.h"

#import <Foundation/Foundation.h>
#import <IOKit/ps/IOPSKeys.h>
#import <IOKit/ps/IOPowerSources.h>
#import <IOKit/pwr_mgt/IOPMLib.h>
#import <Network/Network.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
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

PowerStatus ReadMacPowerStatus() {
  PowerStatus status;
  status.observed_at = std::chrono::steady_clock::now();
  status.is_power_saver = [NSProcessInfo processInfo].lowPowerModeEnabled ? true : false;

  CFTypeRef blob = IOPSCopyPowerSourcesInfo();
  if (!blob) {
    status.source = PowerSource::External;
    status.battery_status = BatteryStatus::NoBattery;
    return status;
  }

  CFArrayRef list = IOPSCopyPowerSourcesList(blob);
  const CFIndex count = list ? CFArrayGetCount(list) : 0;
  bool found_battery = false;

  for (CFIndex i = 0; i < count; ++i) {
    CFTypeRef source = CFArrayGetValueAtIndex(list, i);
    CFDictionaryRef desc = IOPSGetPowerSourceDescription(blob, source);
    if (!desc) continue;

    CFStringRef type = static_cast<CFStringRef>(CFDictionaryGetValue(desc, CFSTR(kIOPSTypeKey)));
    if (type && CFStringCompare(type, CFSTR(kIOPSInternalBatteryType), 0) != kCFCompareEqualTo) {
      continue;
    }
    found_battery = true;

    CFStringRef power_state =
        static_cast<CFStringRef>(CFDictionaryGetValue(desc, CFSTR(kIOPSPowerSourceStateKey)));
    if (power_state) {
      if (CFStringCompare(power_state, CFSTR(kIOPSACPowerValue), 0) == kCFCompareEqualTo) {
        status.source = PowerSource::External;
      } else if (CFStringCompare(power_state, CFSTR(kIOPSBatteryPowerValue), 0) == kCFCompareEqualTo) {
        status.source = PowerSource::Battery;
      }
    }

    int current_capacity = -1;
    int max_capacity = -1;
    CFNumberRef cur_num =
        static_cast<CFNumberRef>(CFDictionaryGetValue(desc, CFSTR(kIOPSCurrentCapacityKey)));
    CFNumberRef max_num =
        static_cast<CFNumberRef>(CFDictionaryGetValue(desc, CFSTR(kIOPSMaxCapacityKey)));
    if (cur_num) CFNumberGetValue(cur_num, kCFNumberIntType, &current_capacity);
    if (max_num) CFNumberGetValue(max_num, kCFNumberIntType, &max_capacity);
    if (current_capacity >= 0 && max_capacity > 0) {
      const int percent = (current_capacity * 100 + max_capacity / 2) / max_capacity;
      status.battery_percent = SanitizeBatteryPercent(percent);
    }

    bool is_charging = false;
    bool is_charged = false;
    CFBooleanRef charging_ref =
        static_cast<CFBooleanRef>(CFDictionaryGetValue(desc, CFSTR(kIOPSIsChargingKey)));
    CFBooleanRef charged_ref =
        static_cast<CFBooleanRef>(CFDictionaryGetValue(desc, CFSTR(kIOPSIsChargedKey)));
    if (charging_ref) is_charging = CFBooleanGetValue(charging_ref);
    if (charged_ref) is_charged = CFBooleanGetValue(charged_ref);

    if (is_charged) {
      status.battery_status = BatteryStatus::Full;
    } else if (is_charging) {
      status.battery_status = BatteryStatus::Charging;
    } else if (status.source == PowerSource::External) {
      status.battery_status = BatteryStatus::NotCharging;
    } else if (status.source == PowerSource::Battery) {
      status.battery_status = BatteryStatus::Discharging;
    } else {
      status.battery_status = BatteryStatus::Unknown;
    }
    break;
  }

  if (!found_battery) {
    status.source = PowerSource::External;
    status.battery_status = BatteryStatus::NoBattery;
  }

  if (list) CFRelease(list);
  CFRelease(blob);
  return status;
}

struct MacPowerMonitorContext {
  PowerCallback receiver;
  std::atomic<bool> active{true};
};

void MacPowerSourceChangedCallback(void* context) {
  auto* ctx = static_cast<MacPowerMonitorContext*>(context);
  if (!ctx || !ctx->active.load(std::memory_order_acquire)) return;
  if (ctx->receiver) {
    ctx->receiver(StatusResult<PowerStatus>::Success(ReadMacPowerStatus()));
  }
}

class MacPlatformBackend final : public PlatformBackend {
public:
  ~MacPlatformBackend() override { ReleaseAllKeepAwake(); }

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

    caps.keep_awake.supports_system = true;
    caps.keep_awake.supports_display = true;
    caps.keep_awake.requires_foreground = false;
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
    completion(StatusResult<PowerStatus>::Success(ReadMacPowerStatus()));
    return {};
  }

  StatusResult<StopOperation> StartPowerMonitor(PowerCallback receiver) override {
    auto ctx = std::make_shared<MacPowerMonitorContext>();
    ctx->receiver = std::move(receiver);

    CFRunLoopSourceRef source = IOPSNotificationCreateRunLoopSource(MacPowerSourceChangedCallback, ctx.get());
    if (source) {
      CFRunLoopAddSource(CFRunLoopGetMain(), source, kCFRunLoopCommonModes);
    }

    id observer = [[NSNotificationCenter defaultCenter]
        addObserverForName:NSProcessInfoPowerStateDidChangeNotification
                    object:nil
                     queue:[NSOperationQueue mainQueue]
                usingBlock:^(NSNotification*) {
                  if (!ctx->active.load(std::memory_order_acquire)) return;
                  if (ctx->receiver) {
                    ctx->receiver(StatusResult<PowerStatus>::Success(ReadMacPowerStatus()));
                  }
                }];

    if (ctx->receiver) {
      ctx->receiver(StatusResult<PowerStatus>::Success(ReadMacPowerStatus()));
    }

    return StatusResult<StopOperation>::Success([ctx, source, observer] {
      if (!ctx->active.exchange(false, std::memory_order_acq_rel)) return;
      if (observer) {
        [[NSNotificationCenter defaultCenter] removeObserver:observer];
      }
      if (source) {
        CFRunLoopRemoveSource(CFRunLoopGetMain(), source, kCFRunLoopCommonModes);
        CFRelease(source);
      }
    });
  }

  StopOperation SetKeepAwake(const KeepAwakeTarget& target,
                             std::function<void(StatusResult<void>)> completion) override {
    completion(ApplyKeepAwake(target));
    return {};
  }

  void ReleaseAllKeepAwake() noexcept override {
    std::lock_guard lock(assertion_mutex_);
    if (has_display_assertion_) {
      IOPMAssertionRelease(display_assertion_id_);
      has_display_assertion_ = false;
      display_assertion_id_ = kIOPMNullAssertionID;
    }
    if (has_system_assertion_) {
      IOPMAssertionRelease(system_assertion_id_);
      has_system_assertion_ = false;
      system_assertion_id_ = kIOPMNullAssertionID;
    }
    applied_reason_.clear();
  }

private:
  StatusResult<void> UpdateSingleAssertion(bool desired, CFStringRef assertion_type,
                                           const std::string& reason, bool reason_changed,
                                           bool& has_id, IOPMAssertionID& id) {
    if (!desired) {
      if (has_id) {
        IOPMAssertionRelease(id);
        has_id = false;
        id = kIOPMNullAssertionID;
      }
      return StatusResult<void>::Success();
    }

    if (has_id && !reason_changed) {
      return StatusResult<void>::Success();
    }

    CFStringRef cf_reason = CFStringCreateWithBytes(
        kCFAllocatorDefault, reinterpret_cast<const UInt8*>(reason.data()),
        static_cast<CFIndex>(reason.size()), kCFStringEncodingUTF8, false);
    if (!cf_reason) {
      cf_reason = CFSTR("HuxerUI KeepAwake");
      CFRetain(cf_reason);
    }

    IOPMAssertionID next_id = kIOPMNullAssertionID;
    const IOReturn ret =
        IOPMAssertionCreateWithName(assertion_type, kIOPMAssertionLevelOn, cf_reason, &next_id);
    CFRelease(cf_reason);

    if (ret != kIOReturnSuccess) {
      return StatusResult<void>::Failure(
          Error(StatusErrorCode::AcquireFailed, "IOPMAssertionCreateWithName failed."));
    }

    if (has_id) {
      IOPMAssertionRelease(id);
    }
    id = next_id;
    has_id = true;
    return StatusResult<void>::Success();
  }

  StatusResult<void> ApplyKeepAwake(const KeepAwakeTarget& target) {
    std::lock_guard lock(assertion_mutex_);
    const std::string effective_reason = target.reason.empty() ? "HuxerUI KeepAwake" : target.reason;
    const bool reason_changed = (effective_reason != applied_reason_);

    auto sys_res = UpdateSingleAssertion(target.keep_system, kIOPMAssertionTypePreventUserIdleSystemSleep,
                                         effective_reason, reason_changed, has_system_assertion_,
                                         system_assertion_id_);
    if (!sys_res.Succeeded()) return sys_res;

    auto disp_res = UpdateSingleAssertion(target.keep_display, kIOPMAssertionTypePreventUserIdleDisplaySleep,
                                          effective_reason, reason_changed, has_display_assertion_,
                                          display_assertion_id_);
    if (!disp_res.Succeeded()) return disp_res;

    applied_reason_ = (has_system_assertion_ || has_display_assertion_) ? effective_reason : std::string{};
    return StatusResult<void>::Success();
  }

  std::mutex assertion_mutex_;
  bool has_system_assertion_ = false;
  IOPMAssertionID system_assertion_id_ = kIOPMNullAssertionID;
  bool has_display_assertion_ = false;
  IOPMAssertionID display_assertion_id_ = kIOPMNullAssertionID;
  std::string applied_reason_;
};

} // namespace

std::shared_ptr<PlatformBackend> CreatePlatformBackend(Runtime&) {
  return std::make_shared<MacPlatformBackend>();
}

} // namespace huxerui::systemstatus::detail

#endif
#endif
