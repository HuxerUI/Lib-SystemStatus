#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <huxerui/systemstatus.h>

namespace huxerui::systemstatus::detail {

using StopOperation = std::function<void()>;

/// Aggregated keep-awake target passed from the shared service to the active platform backend.
struct KeepAwakeTarget {
  bool keep_system = false;
  bool keep_display = false;
  std::string reason;
  std::optional<WindowHandle> owner;

  bool operator==(const KeepAwakeTarget&) const = default;
};

StatusError Error(StatusErrorCode code);
StatusError Error(StatusErrorCode code, std::string message);

bool ValidKeepAwakeMode(KeepAwakeMode mode) noexcept;
bool ValidUtf8Reason(std::string_view text) noexcept;
bool SameNetworkPayload(const NetworkStatus& left, const NetworkStatus& right) noexcept;
bool SamePowerPayload(const PowerStatus& left, const PowerStatus& right) noexcept;
std::optional<int> SanitizeBatteryPercent(std::optional<int> percent) noexcept;

/// Application-owned platform backend. Methods and returned stop closures are invoked on the application thread.
/// Completion and monitor callbacks may fire on any platform thread and must not retain strong references to Service.
class PlatformBackend {
public:
  virtual ~PlatformBackend() = default;

  virtual StatusResult<SystemStatusCapabilities> QueryCapabilities() = 0;

  virtual StopOperation QueryNetworkStatus(std::function<void(StatusResult<NetworkStatus>)> completion) = 0;

  virtual StatusResult<StopOperation> StartNetworkMonitor(NetworkCallback receiver) = 0;

  virtual StopOperation QueryPowerStatus(std::function<void(StatusResult<PowerStatus>)> completion) = 0;

  virtual StatusResult<StopOperation> StartPowerMonitor(PowerCallback receiver) = 0;

  virtual StopOperation SetKeepAwake(const KeepAwakeTarget& target,
                                     std::function<void(StatusResult<void>)> completion) = 0;

  virtual void ReleaseAllKeepAwake() noexcept = 0;

  virtual void OnLifecycleChanged(ApplicationLifecycleState) {}
};

using PlatformFactory = std::function<std::shared_ptr<PlatformBackend>(Runtime&)>;

void InstallService(ApplicationContext& context, PlatformFactory factory);

std::shared_ptr<PlatformBackend> CreatePlatformBackend(Runtime& runtime);

} // namespace huxerui::systemstatus::detail
