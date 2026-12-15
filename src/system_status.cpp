#include "platform_backend.h"

#include <algorithm>
#include <atomic>
#include <deque>
#include <map>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include <huxerui/platform_registry.h>

namespace huxerui::systemstatus::detail {

namespace {

constexpr char kPlatformModuleName[] = "systemstatus/Platform";
constexpr char kDefaultKeepAwakeReason[] = "HuxerUI KeepAwake";

const char* DefaultErrorMessage(StatusErrorCode code) noexcept {
  switch (code) {
    case StatusErrorCode::InvalidArgument:
      return "Invalid system status argument.";
    case StatusErrorCode::Closed:
      return "The SystemStatus service has shut down.";
    case StatusErrorCode::Unsupported:
      return "This system status capability is unsupported on the current platform.";
    case StatusErrorCode::Unavailable:
      return "The system status capability is currently unavailable.";
    case StatusErrorCode::PermissionDenied:
      return "Permission to access this system status capability was denied.";
    case StatusErrorCode::ConfigurationMissing:
      return "Required host package configuration is missing for this operation.";
    case StatusErrorCode::QueryFailed:
      return "Failed to query system status.";
    case StatusErrorCode::SubscribeFailed:
      return "Failed to start system status subscription.";
    case StatusErrorCode::AcquireFailed:
      return "Failed to acquire or update the operating-system keep-awake lock.";
  }
  return "System status operation failed.";
}

bool IsValidUtf8(std::string_view text) noexcept {
  const auto* bytes = reinterpret_cast<const unsigned char*>(text.data());
  const std::size_t size = text.size();
  std::size_t i = 0;
  while (i < size) {
    const unsigned char c = bytes[i];
    if (c == 0x00) return false;
    if (c <= 0x7F) {
      ++i;
      continue;
    }
    if ((c & 0xE0) == 0xC0) {
      if (i + 1 >= size) return false;
      const unsigned char c1 = bytes[i + 1];
      if ((c1 & 0xC0) != 0x80) return false;
      const std::uint32_t cp = ((c & 0x1FU) << 6) | (c1 & 0x3FU);
      if (cp < 0x80) return false;
      i += 2;
      continue;
    }
    if ((c & 0xF0) == 0xE0) {
      if (i + 2 >= size) return false;
      const unsigned char c1 = bytes[i + 1];
      const unsigned char c2 = bytes[i + 2];
      if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80) return false;
      const std::uint32_t cp = ((c & 0x0FU) << 12) | ((c1 & 0x3FU) << 6) | (c2 & 0x3FU);
      if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
      i += 3;
      continue;
    }
    if ((c & 0xF8) == 0xF0) {
      if (i + 3 >= size) return false;
      const unsigned char c1 = bytes[i + 1];
      const unsigned char c2 = bytes[i + 2];
      const unsigned char c3 = bytes[i + 3];
      if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80) return false;
      const std::uint32_t cp =
          ((c & 0x07U) << 18) | ((c1 & 0x3FU) << 12) | ((c2 & 0x3FU) << 6) | (c3 & 0x3FU);
      if (cp < 0x10000 || cp > 0x10FFFF) return false;
      i += 4;
      continue;
    }
    return false;
  }
  return true;
}

template <class Snapshot>
struct PendingDelivery {
  std::optional<Snapshot> latest;
  std::optional<StatusError> error;
};

template <class Snapshot>
class StatusMailbox final {
public:
  explicit StatusMailbox(std::function<void()> schedule) : schedule_(std::move(schedule)) {}

  void Open(std::uint64_t generation) {
    std::lock_guard lock(mutex_);
    slots_[generation] = Slot{};
  }

  void Close(std::uint64_t generation) {
    std::lock_guard lock(mutex_);
    slots_.erase(generation);
  }

  void CloseAll() {
    std::lock_guard lock(mutex_);
    slots_.clear();
  }

  void Submit(std::uint64_t generation, StatusResult<Snapshot> result) {
    bool should_schedule = false;
    {
      std::lock_guard lock(mutex_);
      const auto found = slots_.find(generation);
      if (found == slots_.end() || found->second.completed) return;
      auto& slot = found->second;
      if (!result.Succeeded()) {
        slot.pending = PendingDelivery<Snapshot>{.error = std::move(result).Error()};
        slot.completed = true;
      } else {
        auto snapshot = std::move(result).Value();
        if (snapshot.observed_at == std::chrono::steady_clock::time_point{}) {
          snapshot.observed_at = std::chrono::steady_clock::now();
        }
        slot.pending.latest = std::move(snapshot);
      }
      should_schedule = !std::exchange(drain_pending_, true);
    }
    if (should_schedule && schedule_) schedule_();
  }

  std::vector<std::pair<std::uint64_t, PendingDelivery<Snapshot>>> Drain() {
    std::lock_guard lock(mutex_);
    drain_pending_ = false;
    std::vector<std::pair<std::uint64_t, PendingDelivery<Snapshot>>> ready;
    for (auto& [generation, slot] : slots_) {
      if (slot.pending.error || slot.pending.latest) {
        ready.emplace_back(generation, std::exchange(slot.pending, {}));
      }
    }
    return ready;
  }

private:
  struct Slot {
    PendingDelivery<Snapshot> pending;
    bool completed = false;
  };

  mutable std::mutex mutex_;
  std::function<void()> schedule_;
  std::map<std::uint64_t, Slot> slots_;
  bool drain_pending_ = false;
};

} // namespace

struct GuardControl final {
  std::uint64_t id = 0;
  std::atomic<bool> active{true};
};

StatusError Error(StatusErrorCode code) {
  return StatusError{code, DefaultErrorMessage(code)};
}

StatusError Error(StatusErrorCode code, std::string message) {
  if (message.empty()) message = DefaultErrorMessage(code);
  return StatusError{code, std::move(message)};
}

bool ValidKeepAwakeMode(KeepAwakeMode mode) noexcept {
  return mode == KeepAwakeMode::System || mode == KeepAwakeMode::Display;
}

bool ValidUtf8Reason(std::string_view text) noexcept {
  if (text.size() > kMaxKeepAwakeReasonBytes) return false;
  return IsValidUtf8(text);
}

bool SameNetworkPayload(const NetworkStatus& left, const NetworkStatus& right) noexcept {
  return left.connectivity == right.connectivity && left.transport == right.transport &&
         left.is_vpn == right.is_vpn && left.is_metered == right.is_metered &&
         left.is_constrained == right.is_constrained;
}

bool SamePowerPayload(const PowerStatus& left, const PowerStatus& right) noexcept {
  return left.source == right.source && left.battery_status == right.battery_status &&
         left.battery_percent == right.battery_percent && left.is_power_saver == right.is_power_saver;
}

std::optional<int> SanitizeBatteryPercent(std::optional<int> percent) noexcept {
  if (!percent) return std::nullopt;
  if (*percent < 0 || *percent > 100) return std::nullopt;
  return percent;
}

class Service final : public std::enable_shared_from_this<Service> {
public:
  explicit Service(TaskScope tasks) : tasks_(std::move(tasks)), thread_(std::this_thread::get_id()) {}

  static std::shared_ptr<SystemStatus> CreateHandle(const std::shared_ptr<Service>& service) {
    return std::shared_ptr<SystemStatus>(new SystemStatus(service));
  }

  void Initialize() {
    auto weak = weak_from_this();
    network_mailbox_ = std::make_shared<StatusMailbox<NetworkStatus>>([weak, tasks = tasks_] {
      try {
        tasks.Post([weak] {
          if (auto self = weak.lock()) self->DrainNetwork();
        });
      } catch (...) {
      }
    });
    power_mailbox_ = std::make_shared<StatusMailbox<PowerStatus>>([weak, tasks = tasks_] {
      try {
        tasks.Post([weak] {
          if (auto self = weak.lock()) self->DrainPower();
        });
      } catch (...) {
      }
    });
  }

  void Shutdown() noexcept {
    if (closed_.exchange(true, std::memory_order_acq_rel)) return;

    StopNetworkMonitorInternal();
    StopPowerMonitorInternal();

    for (auto& [id, sub] : network_subscribers_) {
      if (sub.control) sub.control->active.store(false, std::memory_order_release);
    }
    network_subscribers_.clear();
    last_network_snapshot_.reset();

    for (auto& [id, sub] : power_subscribers_) {
      if (sub.control) sub.control->active.store(false, std::memory_order_release);
    }
    power_subscribers_.clear();
    last_power_snapshot_.reset();

    if (network_mailbox_) network_mailbox_->CloseAll();
    if (power_mailbox_) power_mailbox_->CloseAll();

    auto queries = std::exchange(in_flight_queries_, {});
    for (auto& [id, stop] : queries) {
      if (stop) {
        try {
          stop();
        } catch (...) {
        }
      }
    }

    if (active_keep_awake_op_) {
      auto op = std::move(active_keep_awake_op_);
      if (op->stop) {
        try {
          op->stop();
        } catch (...) {
        }
      }
      if (!op->canceled && op->completion) {
        try {
          op->completion(StatusResult<KeepAwakeGuard>::Failure(Error(StatusErrorCode::Closed)));
        } catch (...) {
        }
      }
    }

    auto queued = std::exchange(queued_keep_awake_ops_, {});
    for (auto& op : queued) {
      if (!op->canceled && op->completion) {
        try {
          op->completion(StatusResult<KeepAwakeGuard>::Failure(Error(StatusErrorCode::Closed)));
        } catch (...) {
        }
      }
    }

    for (auto& [id, lease] : active_leases_) {
      if (lease.control) lease.control->active.store(false, std::memory_order_release);
    }
    active_leases_.clear();
    active_system_count_ = 0;
    active_display_count_ = 0;

    if (backend_) {
      backend_->ReleaseAllKeepAwake();
      backend_.reset();
    }
  }

  void OnLifecycle(ApplicationLifecycleState lifecycle) {
    if (closed_.load(std::memory_order_acquire)) return;
    if (backend_) backend_->OnLifecycleChanged(lifecycle);
  }

  StatusResult<SystemStatusCapabilities> QueryCapabilities() {
    RequireAppThread("SystemStatus::GetCapabilities()");
    if (closed_.load(std::memory_order_acquire)) {
      return StatusResult<SystemStatusCapabilities>::Failure(Error(StatusErrorCode::Closed));
    }
    if (!EnsureBackend()) {
      return StatusResult<SystemStatusCapabilities>::Failure(Error(StatusErrorCode::QueryFailed));
    }
    try {
      return backend_->QueryCapabilities();
    } catch (const std::exception& failure) {
      return StatusResult<SystemStatusCapabilities>::Failure(
          Error(StatusErrorCode::QueryFailed, failure.what()));
    }
  }

  StopOperation StartNetworkQuery(std::function<void(StatusResult<NetworkStatus>)> completion) {
    RequireAppThread("SystemStatus::QueryNetworkStatusAsync()");
    if (closed_.load(std::memory_order_acquire)) {
      completion(StatusResult<NetworkStatus>::Failure(Error(StatusErrorCode::Closed)));
      return {};
    }
    if (!EnsureBackend()) {
      completion(StatusResult<NetworkStatus>::Failure(Error(StatusErrorCode::QueryFailed)));
      return {};
    }

    const auto caps = backend_->QueryCapabilities();
    if (!caps.Succeeded()) {
      completion(StatusResult<NetworkStatus>::Failure(caps.Error()));
      return {};
    }
    if (!caps->network.can_query) {
      completion(StatusResult<NetworkStatus>::Failure(Error(StatusErrorCode::Unsupported)));
      return {};
    }

    if (network_monitor_.has_value() && last_network_snapshot_.has_value()) {
      completion(StatusResult<NetworkStatus>::Success(*last_network_snapshot_));
      return {};
    }

    const std::uint64_t query_id = next_query_id_++;
    auto weak = weak_from_this();
    auto finished = std::make_shared<std::atomic<bool>>(false);
    auto wrapped = [weak, tasks = tasks_, query_id, finished,
                    completion = std::move(completion)](StatusResult<NetworkStatus> result) mutable {
      if (finished->exchange(true, std::memory_order_acq_rel)) return;
      if (result.Succeeded() && result->observed_at == std::chrono::steady_clock::time_point{}) {
        result.Value().observed_at = std::chrono::steady_clock::now();
      }
      auto shared_result = std::make_shared<StatusResult<NetworkStatus>>(std::move(result));
      auto shared_completion =
          std::make_shared<std::function<void(StatusResult<NetworkStatus>)>>(std::move(completion));
      try {
        tasks.Post([weak, query_id, shared_result, shared_completion] {
          if (auto self = weak.lock()) {
            self->in_flight_queries_.erase(query_id);
          }
          (*shared_completion)(std::move(*shared_result));
        });
      } catch (...) {
      }
    };

    StopOperation stop;
    try {
      stop = backend_->QueryNetworkStatus(std::move(wrapped));
    } catch (const std::exception& failure) {
      if (!finished->exchange(true, std::memory_order_acq_rel)) {
        completion(StatusResult<NetworkStatus>::Failure(
            Error(StatusErrorCode::QueryFailed, failure.what())));
      }
      return {};
    }

    if (!finished->load(std::memory_order_acquire) && stop) {
      in_flight_queries_[query_id] = stop;
    }

    return [weak, query_id, finished, stop = std::move(stop)]() mutable {
      finished->store(true, std::memory_order_release);
      if (auto self = weak.lock()) {
        self->in_flight_queries_.erase(query_id);
      }
      if (stop) stop();
    };
  }

  StatusResult<Subscription> AdmitNetworkSubscription(NetworkCallback on_change, SubscribeOptions options) {
    RequireAppThread("SystemStatus::SubscribeNetwork()");
    if (!on_change) {
      return StatusResult<Subscription>::Failure(
          Error(StatusErrorCode::InvalidArgument, "Network subscription callback must not be empty."));
    }
    if (closed_.load(std::memory_order_acquire)) {
      return StatusResult<Subscription>::Failure(Error(StatusErrorCode::Closed));
    }
    if (!EnsureBackend()) {
      return StatusResult<Subscription>::Failure(Error(StatusErrorCode::SubscribeFailed));
    }

    const auto caps = backend_->QueryCapabilities();
    if (!caps.Succeeded()) {
      return StatusResult<Subscription>::Failure(caps.Error());
    }
    if (!caps->network.can_subscribe) {
      return StatusResult<Subscription>::Failure(Error(StatusErrorCode::Unsupported));
    }

    const std::uint64_t id = next_subscription_id_++;
    auto control = std::make_shared<GuardControl>();
    control->id = id;

    const bool need_start = !network_monitor_.has_value();
    if (need_start) {
      const std::uint64_t generation = next_network_generation_++;
      network_mailbox_->Open(generation);
      auto mailbox = network_mailbox_;
      StatusResult<StopOperation> started =
          StatusResult<StopOperation>::Failure(Error(StatusErrorCode::SubscribeFailed));
      try {
        started = backend_->StartNetworkMonitor(
            [mailbox, generation](StatusResult<NetworkStatus> update) {
              mailbox->Submit(generation, std::move(update));
            });
      } catch (const std::exception& failure) {
        started = StatusResult<StopOperation>::Failure(
            Error(StatusErrorCode::SubscribeFailed, failure.what()));
      }
      if (!started.Succeeded()) {
        network_mailbox_->Close(generation);
        return StatusResult<Subscription>::Failure(started.Error());
      }
      network_monitor_ = ActiveMonitor{generation, std::move(started).Value()};
    }

    NetworkSubscriber entry;
    entry.control = control;
    entry.callback = std::make_shared<NetworkCallback>(std::move(on_change));
    entry.emit_initial = options.emit_initial;
    entry.has_delivered = (!options.emit_initial && last_network_snapshot_.has_value());
    entry.generation = network_monitor_->generation;
    network_subscribers_.emplace(id, entry);

    if (options.emit_initial && last_network_snapshot_.has_value()) {
      auto initial = *last_network_snapshot_;
      auto weak = weak_from_this();
      tasks_.Post([weak, id, initial] {
        if (auto self = weak.lock()) {
          self->DeliverInitialNetwork(id, initial);
        }
      });
    }

    return StatusResult<Subscription>::Success(Subscription(weak_from_this(), std::move(control)));
  }

  StopOperation StartPowerQuery(std::function<void(StatusResult<PowerStatus>)> completion) {
    RequireAppThread("SystemStatus::QueryPowerStatusAsync()");
    if (closed_.load(std::memory_order_acquire)) {
      completion(StatusResult<PowerStatus>::Failure(Error(StatusErrorCode::Closed)));
      return {};
    }
    if (!EnsureBackend()) {
      completion(StatusResult<PowerStatus>::Failure(Error(StatusErrorCode::QueryFailed)));
      return {};
    }

    const auto caps = backend_->QueryCapabilities();
    if (!caps.Succeeded()) {
      completion(StatusResult<PowerStatus>::Failure(caps.Error()));
      return {};
    }
    if (!caps->power.can_query) {
      completion(StatusResult<PowerStatus>::Failure(Error(StatusErrorCode::Unsupported)));
      return {};
    }

    const std::uint64_t query_id = next_query_id_++;
    auto weak = weak_from_this();
    auto finished = std::make_shared<std::atomic<bool>>(false);
    auto wrapped = [weak, tasks = tasks_, query_id, finished,
                    completion = std::move(completion)](StatusResult<PowerStatus> result) mutable {
      if (finished->exchange(true, std::memory_order_acq_rel)) return;
      if (result.Succeeded()) {
        result.Value().battery_percent = SanitizeBatteryPercent(result->battery_percent);
        if (result->observed_at == std::chrono::steady_clock::time_point{}) {
          result.Value().observed_at = std::chrono::steady_clock::now();
        }
      }
      auto shared_result = std::make_shared<StatusResult<PowerStatus>>(std::move(result));
      auto shared_completion =
          std::make_shared<std::function<void(StatusResult<PowerStatus>)>>(std::move(completion));
      try {
        tasks.Post([weak, query_id, shared_result, shared_completion] {
          if (auto self = weak.lock()) {
            self->in_flight_queries_.erase(query_id);
          }
          (*shared_completion)(std::move(*shared_result));
        });
      } catch (...) {
      }
    };

    StopOperation stop;
    try {
      stop = backend_->QueryPowerStatus(std::move(wrapped));
    } catch (const std::exception& failure) {
      if (!finished->exchange(true, std::memory_order_acq_rel)) {
        completion(StatusResult<PowerStatus>::Failure(
            Error(StatusErrorCode::QueryFailed, failure.what())));
      }
      return {};
    }

    if (!finished->load(std::memory_order_acquire) && stop) {
      in_flight_queries_[query_id] = stop;
    }

    return [weak, query_id, finished, stop = std::move(stop)]() mutable {
      finished->store(true, std::memory_order_release);
      if (auto self = weak.lock()) {
        self->in_flight_queries_.erase(query_id);
      }
      if (stop) stop();
    };
  }

  StatusResult<Subscription> AdmitPowerSubscription(PowerCallback on_change, SubscribeOptions options) {
    RequireAppThread("SystemStatus::SubscribePower()");
    if (!on_change) {
      return StatusResult<Subscription>::Failure(
          Error(StatusErrorCode::InvalidArgument, "Power subscription callback must not be empty."));
    }
    if (closed_.load(std::memory_order_acquire)) {
      return StatusResult<Subscription>::Failure(Error(StatusErrorCode::Closed));
    }
    if (!EnsureBackend()) {
      return StatusResult<Subscription>::Failure(Error(StatusErrorCode::SubscribeFailed));
    }

    const auto caps = backend_->QueryCapabilities();
    if (!caps.Succeeded()) {
      return StatusResult<Subscription>::Failure(caps.Error());
    }
    if (!caps->power.can_subscribe) {
      return StatusResult<Subscription>::Failure(Error(StatusErrorCode::Unsupported));
    }

    const std::uint64_t id = next_subscription_id_++;
    auto control = std::make_shared<GuardControl>();
    control->id = id;

    const bool need_start = !power_monitor_.has_value();
    if (need_start) {
      const std::uint64_t generation = next_power_generation_++;
      power_mailbox_->Open(generation);
      auto mailbox = power_mailbox_;
      StatusResult<StopOperation> started =
          StatusResult<StopOperation>::Failure(Error(StatusErrorCode::SubscribeFailed));
      try {
        started = backend_->StartPowerMonitor(
            [mailbox, generation](StatusResult<PowerStatus> update) {
              if (update.Succeeded()) {
                update.Value().battery_percent = SanitizeBatteryPercent(update->battery_percent);
              }
              mailbox->Submit(generation, std::move(update));
            });
      } catch (const std::exception& failure) {
        started = StatusResult<StopOperation>::Failure(
            Error(StatusErrorCode::SubscribeFailed, failure.what()));
      }
      if (!started.Succeeded()) {
        power_mailbox_->Close(generation);
        return StatusResult<Subscription>::Failure(started.Error());
      }
      power_monitor_ = ActiveMonitor{generation, std::move(started).Value()};
    }

    PowerSubscriber entry;
    entry.control = control;
    entry.callback = std::make_shared<PowerCallback>(std::move(on_change));
    entry.emit_initial = options.emit_initial;
    entry.has_delivered = (!options.emit_initial && last_power_snapshot_.has_value());
    entry.generation = power_monitor_->generation;
    power_subscribers_.emplace(id, entry);

    if (options.emit_initial && last_power_snapshot_.has_value()) {
      auto initial = *last_power_snapshot_;
      auto weak = weak_from_this();
      tasks_.Post([weak, id, initial] {
        if (auto self = weak.lock()) {
          self->DeliverInitialPower(id, initial);
        }
      });
    }

    return StatusResult<Subscription>::Success(Subscription(weak_from_this(), std::move(control)));
  }

  void RequestStopSubscription(std::uint64_t id) noexcept {
    if (closed_.load(std::memory_order_acquire)) return;
    if (std::this_thread::get_id() == thread_) {
      RemoveSubscriptionOnAppThread(id);
      return;
    }
    auto weak = weak_from_this();
    try {
      tasks_.Post([weak, id] {
        if (auto self = weak.lock()) self->RemoveSubscriptionOnAppThread(id);
      });
    } catch (...) {
    }
  }

  StopOperation StartKeepAwakeAcquire(KeepAwakeMode mode, KeepAwakeOptions options,
                                      std::function<void(StatusResult<KeepAwakeGuard>)> completion) {
    RequireAppThread("SystemStatus::AcquireKeepAwakeAsync()");
    if (!ValidKeepAwakeMode(mode)) {
      completion(StatusResult<KeepAwakeGuard>::Failure(
          Error(StatusErrorCode::InvalidArgument, "KeepAwakeMode value is invalid.")));
      return {};
    }
    if (!ValidUtf8Reason(options.reason)) {
      completion(StatusResult<KeepAwakeGuard>::Failure(Error(
          StatusErrorCode::InvalidArgument,
          "KeepAwakeOptions::reason must be valid UTF-8 without null bytes and at most 256 bytes.")));
      return {};
    }
    if (closed_.load(std::memory_order_acquire)) {
      completion(StatusResult<KeepAwakeGuard>::Failure(Error(StatusErrorCode::Closed)));
      return {};
    }
    if (!EnsureBackend()) {
      completion(StatusResult<KeepAwakeGuard>::Failure(Error(StatusErrorCode::AcquireFailed)));
      return {};
    }

    auto op = std::make_shared<KeepAwakeOp>();
    op->is_acquire = true;
    op->mode = mode;
    op->options = std::move(options);
    op->completion = std::move(completion);
    queued_keep_awake_ops_.push_back(op);
    PumpKeepAwakeQueue();

    auto weak = weak_from_this();
    return [weak, op] {
      op->canceled = true;
      auto self = weak.lock();
      if (!self || self->closed_.load(std::memory_order_acquire)) return;
      if (self->active_keep_awake_op_ == op) {
        if (op->stop) {
          auto stop = std::exchange(op->stop, {});
          stop();
        }
        self->active_keep_awake_op_.reset();
        self->EnqueueKeepAwakeReconcile();
        self->PumpKeepAwakeQueue();
      } else {
        auto& q = self->queued_keep_awake_ops_;
        q.erase(std::remove(q.begin(), q.end(), op), q.end());
      }
    };
  }

  void RequestReleaseKeepAwake(std::uint64_t lease_id) noexcept {
    if (closed_.load(std::memory_order_acquire)) return;
    if (std::this_thread::get_id() == thread_) {
      ReleaseKeepAwakeOnAppThread(lease_id);
      return;
    }
    auto weak = weak_from_this();
    try {
      tasks_.Post([weak, lease_id] {
        if (auto self = weak.lock()) self->ReleaseKeepAwakeOnAppThread(lease_id);
      });
    } catch (...) {
    }
  }

  bool IsKeepAwakeActive(KeepAwakeMode mode) const {
    RequireAppThread("SystemStatus::IsKeepAwakeActive()");
    if (closed_.load(std::memory_order_acquire)) return false;
    if (mode == KeepAwakeMode::Display) return active_display_count_ > 0;
    if (mode == KeepAwakeMode::System) return active_system_count_ > 0 || active_display_count_ > 0;
    return false;
  }

private:
  struct ActiveMonitor {
    std::uint64_t generation = 0;
    StopOperation stop;
  };

  struct NetworkSubscriber {
    std::shared_ptr<GuardControl> control;
    std::shared_ptr<NetworkCallback> callback;
    bool emit_initial = true;
    bool has_delivered = false;
    std::uint64_t generation = 0;
  };

  struct PowerSubscriber {
    std::shared_ptr<GuardControl> control;
    std::shared_ptr<PowerCallback> callback;
    bool emit_initial = true;
    bool has_delivered = false;
    std::uint64_t generation = 0;
  };

  struct LeaseRecord {
    std::uint64_t id = 0;
    KeepAwakeMode mode = KeepAwakeMode::System;
    std::string reason;
    std::optional<WindowHandle> owner;
    std::shared_ptr<GuardControl> control;
  };

  struct KeepAwakeOp {
    bool is_acquire = false;
    bool canceled = false;
    KeepAwakeMode mode = KeepAwakeMode::System;
    KeepAwakeOptions options;
    std::function<void(StatusResult<KeepAwakeGuard>)> completion;
    StopOperation stop;
  };

  void RequireAppThread(const char* api_name) const {
    if (std::this_thread::get_id() != thread_) {
      throw std::logic_error(std::string(api_name) + " must be called on the HuxerUI application thread.");
    }
  }

  bool EnsureBackend() {
    if (backend_) return true;
    backend_ = huxerui::detail::CurrentPlatformRegistry().OpenModule<std::shared_ptr<PlatformBackend>>(
        kPlatformModuleName);
    return static_cast<bool>(backend_);
  }

  void StopNetworkMonitorInternal() noexcept {
    if (!network_monitor_) return;
    auto current = std::move(*network_monitor_);
    network_monitor_.reset();
    if (network_mailbox_) network_mailbox_->Close(current.generation);
    if (current.stop) {
      try {
        current.stop();
      } catch (...) {
      }
    }
  }

  void StopPowerMonitorInternal() noexcept {
    if (!power_monitor_) return;
    auto current = std::move(*power_monitor_);
    power_monitor_.reset();
    if (power_mailbox_) power_mailbox_->Close(current.generation);
    if (current.stop) {
      try {
        current.stop();
      } catch (...) {
      }
    }
  }

  void RemoveSubscriptionOnAppThread(std::uint64_t id) noexcept {
    if (network_subscribers_.erase(id) > 0) {
      if (network_subscribers_.empty()) {
        StopNetworkMonitorInternal();
        last_network_snapshot_.reset();
      }
      return;
    }
    if (power_subscribers_.erase(id) > 0) {
      if (power_subscribers_.empty()) {
        StopPowerMonitorInternal();
        last_power_snapshot_.reset();
      }
    }
  }

  void DeliverInitialNetwork(std::uint64_t id, NetworkStatus snapshot) {
    if (closed_.load(std::memory_order_acquire)) return;
    const auto found = network_subscribers_.find(id);
    if (found == network_subscribers_.end()) return;
    if (!found->second.control->active.load(std::memory_order_acquire)) return;
    if (found->second.has_delivered) return;
    found->second.has_delivered = true;
    auto callback = found->second.callback;
    (*callback)(StatusResult<NetworkStatus>::Success(std::move(snapshot)));
  }

  void DeliverInitialPower(std::uint64_t id, PowerStatus snapshot) {
    if (closed_.load(std::memory_order_acquire)) return;
    const auto found = power_subscribers_.find(id);
    if (found == power_subscribers_.end()) return;
    if (!found->second.control->active.load(std::memory_order_acquire)) return;
    if (found->second.has_delivered) return;
    found->second.has_delivered = true;
    auto callback = found->second.callback;
    (*callback)(StatusResult<PowerStatus>::Success(std::move(snapshot)));
  }

  void DrainNetwork() {
    if (closed_.load(std::memory_order_acquire) || !network_mailbox_) return;
    auto ready = network_mailbox_->Drain();
    for (auto& [generation, delivery] : ready) {
      if (!network_monitor_ || network_monitor_->generation != generation) continue;

      if (delivery.error) {
        std::vector<std::uint64_t> ids;
        for (const auto& [id, sub] : network_subscribers_) {
          if (sub.generation == generation) ids.push_back(id);
        }
        StopNetworkMonitorInternal();
        last_network_snapshot_.reset();
        for (const auto id : ids) {
          const auto found = network_subscribers_.find(id);
          if (found == network_subscribers_.end()) continue;
          const bool was_active = found->second.control->active.exchange(false, std::memory_order_acq_rel);
          auto callback = found->second.callback;
          network_subscribers_.erase(found);
          if (was_active) {
            (*callback)(StatusResult<NetworkStatus>::Failure(*delivery.error));
          }
        }
        continue;
      }

      if (!delivery.latest) continue;
      const bool first_snapshot = !last_network_snapshot_.has_value();
      const bool changed = first_snapshot || !SameNetworkPayload(*last_network_snapshot_, *delivery.latest);
      last_network_snapshot_ = *delivery.latest;

      std::vector<std::uint64_t> ids;
      for (const auto& [id, sub] : network_subscribers_) {
        if (sub.generation == generation) ids.push_back(id);
      }

      for (const auto id : ids) {
        const auto found = network_subscribers_.find(id);
        if (found == network_subscribers_.end()) continue;
        if (!found->second.control->active.load(std::memory_order_acquire)) continue;

        const bool is_initial_event = !found->second.has_delivered && first_snapshot;
        if (is_initial_event && !found->second.emit_initial) {
          found->second.has_delivered = true;
          continue;
        }
        if (!changed && found->second.has_delivered) continue;

        found->second.has_delivered = true;
        auto callback = found->second.callback;
        (*callback)(StatusResult<NetworkStatus>::Success(*delivery.latest));
      }
    }
  }

  void DrainPower() {
    if (closed_.load(std::memory_order_acquire) || !power_mailbox_) return;
    auto ready = power_mailbox_->Drain();
    for (auto& [generation, delivery] : ready) {
      if (!power_monitor_ || power_monitor_->generation != generation) continue;

      if (delivery.error) {
        std::vector<std::uint64_t> ids;
        for (const auto& [id, sub] : power_subscribers_) {
          if (sub.generation == generation) ids.push_back(id);
        }
        StopPowerMonitorInternal();
        last_power_snapshot_.reset();
        for (const auto id : ids) {
          const auto found = power_subscribers_.find(id);
          if (found == power_subscribers_.end()) continue;
          const bool was_active = found->second.control->active.exchange(false, std::memory_order_acq_rel);
          auto callback = found->second.callback;
          power_subscribers_.erase(found);
          if (was_active) {
            (*callback)(StatusResult<PowerStatus>::Failure(*delivery.error));
          }
        }
        continue;
      }

      if (!delivery.latest) continue;
      const bool first_snapshot = !last_power_snapshot_.has_value();
      const bool changed = first_snapshot || !SamePowerPayload(*last_power_snapshot_, *delivery.latest);
      last_power_snapshot_ = *delivery.latest;

      std::vector<std::uint64_t> ids;
      for (const auto& [id, sub] : power_subscribers_) {
        if (sub.generation == generation) ids.push_back(id);
      }

      for (const auto id : ids) {
        const auto found = power_subscribers_.find(id);
        if (found == power_subscribers_.end()) continue;
        if (!found->second.control->active.load(std::memory_order_acquire)) continue;

        const bool is_initial_event = !found->second.has_delivered && first_snapshot;
        if (is_initial_event && !found->second.emit_initial) {
          found->second.has_delivered = true;
          continue;
        }
        if (!changed && found->second.has_delivered) continue;

        found->second.has_delivered = true;
        auto callback = found->second.callback;
        (*callback)(StatusResult<PowerStatus>::Success(*delivery.latest));
      }
    }
  }

  KeepAwakeTarget BuildKeepAwakeTarget(std::optional<KeepAwakeMode> pending_mode,
                                       const KeepAwakeOptions* pending_options) const {
    KeepAwakeTarget target;
    target.keep_system = active_system_count_ > 0;
    target.keep_display = active_display_count_ > 0;

    if (pending_mode) {
      if (*pending_mode == KeepAwakeMode::System) target.keep_system = true;
      if (*pending_mode == KeepAwakeMode::Display) target.keep_display = true;
    }

    if (pending_options && !pending_options->reason.empty()) {
      target.reason = pending_options->reason;
    } else {
      for (auto it = active_leases_.rbegin(); it != active_leases_.rend(); ++it) {
        if (!it->second.reason.empty()) {
          target.reason = it->second.reason;
          break;
        }
      }
    }
    if (target.reason.empty() && (target.keep_system || target.keep_display)) {
      target.reason = kDefaultKeepAwakeReason;
    }

    if (pending_options && pending_options->owner.has_value()) {
      target.owner = pending_options->owner;
    } else {
      for (auto it = active_leases_.rbegin(); it != active_leases_.rend(); ++it) {
        if (it->second.mode == KeepAwakeMode::Display && it->second.owner.has_value()) {
          target.owner = it->second.owner;
          break;
        }
      }
    }
    return target;
  }

  void EnqueueKeepAwakeReconcile() {
    if (closed_.load(std::memory_order_acquire)) return;
    if (!queued_keep_awake_ops_.empty() && !queued_keep_awake_ops_.back()->is_acquire) {
      return;
    }
    auto op = std::make_shared<KeepAwakeOp>();
    op->is_acquire = false;
    queued_keep_awake_ops_.push_back(std::move(op));
  }

  void ReleaseKeepAwakeOnAppThread(std::uint64_t lease_id) noexcept {
    const auto found = active_leases_.find(lease_id);
    if (found == active_leases_.end()) return;
    if (found->second.mode == KeepAwakeMode::System && active_system_count_ > 0) {
      --active_system_count_;
    } else if (found->second.mode == KeepAwakeMode::Display && active_display_count_ > 0) {
      --active_display_count_;
    }
    active_leases_.erase(found);

    if (!closed_.load(std::memory_order_acquire)) {
      EnqueueKeepAwakeReconcile();
      PumpKeepAwakeQueue();
    }
  }

  void PumpKeepAwakeQueue() {
    if (pumping_keep_awake_) return;
    pumping_keep_awake_ = true;
    struct PumpGuard {
      bool& flag;
      ~PumpGuard() { flag = false; }
    } guard{pumping_keep_awake_};

    while (!active_keep_awake_op_ && !queued_keep_awake_ops_.empty()) {
      if (closed_.load(std::memory_order_acquire)) return;
      auto op = std::move(queued_keep_awake_ops_.front());
      queued_keep_awake_ops_.pop_front();
      if (op->canceled) continue;

      if (!EnsureBackend()) {
        if (op->is_acquire && op->completion) {
          op->completion(StatusResult<KeepAwakeGuard>::Failure(Error(StatusErrorCode::AcquireFailed)));
        }
        continue;
      }

      if (op->is_acquire) {
        const auto caps = backend_->QueryCapabilities();
        if (!caps.Succeeded()) {
          if (op->completion) {
            op->completion(StatusResult<KeepAwakeGuard>::Failure(caps.Error()));
          }
          continue;
        }
        if (op->mode == KeepAwakeMode::System && !caps->keep_awake.supports_system) {
          if (op->completion) {
            op->completion(StatusResult<KeepAwakeGuard>::Failure(Error(
                StatusErrorCode::Unsupported,
                "KeepAwakeMode::System is unsupported on this platform.")));
          }
          continue;
        }
        if (op->mode == KeepAwakeMode::Display && !caps->keep_awake.supports_display) {
          if (op->completion) {
            op->completion(StatusResult<KeepAwakeGuard>::Failure(Error(
                StatusErrorCode::Unsupported,
                "KeepAwakeMode::Display is unsupported on this platform.")));
          }
          continue;
        }
      }

      const KeepAwakeTarget target = op->is_acquire
          ? BuildKeepAwakeTarget(op->mode, &op->options)
          : BuildKeepAwakeTarget(std::nullopt, nullptr);

      active_keep_awake_op_ = op;
      auto weak = weak_from_this();
      auto done = std::make_shared<std::atomic<bool>>(false);
      auto finish = [weak, tasks = tasks_, op, done](StatusResult<void> result) mutable {
        if (done->exchange(true, std::memory_order_acq_rel)) return;
        auto shared_result = std::make_shared<StatusResult<void>>(std::move(result));
        auto dispatch = [weak, op, shared_result] {
          if (auto self = weak.lock()) {
            self->FinishKeepAwakeOp(op, std::move(*shared_result));
          }
        };
        if (auto self = weak.lock(); self && std::this_thread::get_id() == self->thread_) {
          dispatch();
        } else {
          try {
            tasks.Post(std::move(dispatch));
          } catch (...) {
          }
        }
      };

      StopOperation stop;
      try {
        stop = backend_->SetKeepAwake(target, std::move(finish));
      } catch (const std::exception& failure) {
        if (!done->exchange(true, std::memory_order_acq_rel)) {
          FinishKeepAwakeOp(op, StatusResult<void>::Failure(
                                    Error(StatusErrorCode::AcquireFailed, failure.what())));
        }
        continue;
      }

      if (active_keep_awake_op_ == op) {
        op->stop = std::move(stop);
      } else if (stop) {
        stop();
      }
    }
  }

  void FinishKeepAwakeOp(const std::shared_ptr<KeepAwakeOp>& op, StatusResult<void> result) {
    if (active_keep_awake_op_ == op) {
      active_keep_awake_op_.reset();
    }
    if (closed_.load(std::memory_order_acquire)) return;

    if (op->canceled) {
      EnqueueKeepAwakeReconcile();
      PumpKeepAwakeQueue();
      return;
    }

    if (op->is_acquire) {
      if (result.Succeeded()) {
        const std::uint64_t lease_id = next_lease_id_++;
        auto control = std::make_shared<GuardControl>();
        control->id = lease_id;

        LeaseRecord record;
        record.id = lease_id;
        record.mode = op->mode;
        record.reason = op->options.reason;
        record.owner = op->options.owner;
        record.control = control;
        active_leases_.emplace(lease_id, std::move(record));

        if (op->mode == KeepAwakeMode::System) {
          ++active_system_count_;
        } else {
          ++active_display_count_;
        }

        if (op->completion) {
          op->completion(StatusResult<KeepAwakeGuard>::Success(
              KeepAwakeGuard(weak_from_this(), std::move(control), op->mode)));
        }
      } else {
        if (op->completion) {
          op->completion(StatusResult<KeepAwakeGuard>::Failure(std::move(result).Error()));
        }
      }
    }

    PumpKeepAwakeQueue();
  }

  TaskScope tasks_;
  std::thread::id thread_;
  std::atomic<bool> closed_{false};
  std::shared_ptr<PlatformBackend> backend_;

  std::shared_ptr<StatusMailbox<NetworkStatus>> network_mailbox_;
  std::optional<ActiveMonitor> network_monitor_;
  std::map<std::uint64_t, NetworkSubscriber> network_subscribers_;
  std::optional<NetworkStatus> last_network_snapshot_;

  std::shared_ptr<StatusMailbox<PowerStatus>> power_mailbox_;
  std::optional<ActiveMonitor> power_monitor_;
  std::map<std::uint64_t, PowerSubscriber> power_subscribers_;
  std::optional<PowerStatus> last_power_snapshot_;

  std::map<std::uint64_t, StopOperation> in_flight_queries_;

  std::map<std::uint64_t, LeaseRecord> active_leases_;
  std::size_t active_system_count_ = 0;
  std::size_t active_display_count_ = 0;
  std::deque<std::shared_ptr<KeepAwakeOp>> queued_keep_awake_ops_;
  std::shared_ptr<KeepAwakeOp> active_keep_awake_op_;
  bool pumping_keep_awake_ = false;

  std::uint64_t next_subscription_id_ = 1;
  std::uint64_t next_network_generation_ = 1;
  std::uint64_t next_power_generation_ = 1;
  std::uint64_t next_query_id_ = 1;
  std::uint64_t next_lease_id_ = 1;
};

struct ServiceOwner final {
  explicit ServiceOwner(std::shared_ptr<Service> target) noexcept : service(std::move(target)) {}
  ServiceOwner(const ServiceOwner&) = delete;
  ServiceOwner& operator=(const ServiceOwner&) = delete;

  std::shared_ptr<Service> service;

  ~ServiceOwner() {
    if (service) service->Shutdown();
  }
};

Task<StatusResult<NetworkStatus>> RunNetworkQuery(std::weak_ptr<Service> weak) {
  co_return co_await AwaitCallback<StatusResult<NetworkStatus>>(
      [weak](auto completion) -> StopOperation {
        if (auto service = weak.lock()) {
          return service->StartNetworkQuery(
              [completion](auto result) { completion.Complete(std::move(result)); });
        }
        completion.Complete(StatusResult<NetworkStatus>::Failure(Error(StatusErrorCode::Closed)));
        return {};
      });
}

Task<StatusResult<PowerStatus>> RunPowerQuery(std::weak_ptr<Service> weak) {
  co_return co_await AwaitCallback<StatusResult<PowerStatus>>(
      [weak](auto completion) -> StopOperation {
        if (auto service = weak.lock()) {
          return service->StartPowerQuery(
              [completion](auto result) { completion.Complete(std::move(result)); });
        }
        completion.Complete(StatusResult<PowerStatus>::Failure(Error(StatusErrorCode::Closed)));
        return {};
      });
}

Task<StatusResult<KeepAwakeGuard>> RunKeepAwakeAcquire(std::weak_ptr<Service> weak, KeepAwakeMode mode,
                                                       KeepAwakeOptions options) {
  co_return co_await AwaitCallback<StatusResult<KeepAwakeGuard>>(
      [weak, mode, options = std::move(options)](auto completion) mutable -> StopOperation {
        if (auto service = weak.lock()) {
          return service->StartKeepAwakeAcquire(
              mode, std::move(options),
              [completion](auto result) { completion.Complete(std::move(result)); });
        }
        completion.Complete(StatusResult<KeepAwakeGuard>::Failure(Error(StatusErrorCode::Closed)));
        return {};
      });
}

void InstallService(ApplicationContext& context, PlatformFactory factory) {
  context.RegisterPlatformModule<std::shared_ptr<PlatformBackend>>(kPlatformModuleName, std::move(factory));
  auto service = std::make_shared<Service>(UseApplicationTaskScope());
  service->Initialize();
  context.Provide(std::make_shared<ServiceOwner>(service));
  context.Provide(Service::CreateHandle(service));
  context.OnLifecycleChanged([weak = std::weak_ptr<Service>(service)](ApplicationLifecycleState lifecycle) {
    if (auto current = weak.lock()) current->OnLifecycle(lifecycle);
  });
}

} // namespace huxerui::systemstatus::detail

namespace huxerui::systemstatus {

KeepAwakeGuard::KeepAwakeGuard(std::weak_ptr<detail::Service> service,
                               std::shared_ptr<detail::GuardControl> control,
                               KeepAwakeMode mode) noexcept
    : service_(std::move(service)), control_(std::move(control)), mode_(mode) {}

KeepAwakeGuard::~KeepAwakeGuard() {
  Release();
}

KeepAwakeGuard::KeepAwakeGuard(KeepAwakeGuard&& other) noexcept
    : service_(std::move(other.service_)),
      control_(std::move(other.control_)),
      mode_(std::exchange(other.mode_, KeepAwakeMode::System)) {}

KeepAwakeGuard& KeepAwakeGuard::operator=(KeepAwakeGuard&& other) noexcept {
  if (this == &other) return *this;
  Release();
  service_ = std::move(other.service_);
  control_ = std::move(other.control_);
  mode_ = std::exchange(other.mode_, KeepAwakeMode::System);
  return *this;
}

bool KeepAwakeGuard::IsActive() const noexcept {
  return control_ && control_->active.load(std::memory_order_acquire);
}

void KeepAwakeGuard::Release() noexcept {
  auto control = std::move(control_);
  auto service = std::move(service_);
  if (!control) return;
  if (!control->active.exchange(false, std::memory_order_acq_rel)) return;
  if (auto locked = service.lock()) {
    locked->RequestReleaseKeepAwake(control->id);
  }
}

Subscription::Subscription(std::weak_ptr<detail::Service> service,
                           std::shared_ptr<detail::GuardControl> control) noexcept
    : service_(std::move(service)), control_(std::move(control)) {}

Subscription::~Subscription() {
  Stop();
}

Subscription::Subscription(Subscription&& other) noexcept
    : service_(std::move(other.service_)), control_(std::move(other.control_)) {}

Subscription& Subscription::operator=(Subscription&& other) noexcept {
  if (this == &other) return *this;
  Stop();
  service_ = std::move(other.service_);
  control_ = std::move(other.control_);
  return *this;
}

bool Subscription::IsActive() const noexcept {
  return control_ && control_->active.load(std::memory_order_acquire);
}

void Subscription::Stop() noexcept {
  auto control = std::move(control_);
  auto service = std::move(service_);
  if (!control) return;
  if (!control->active.exchange(false, std::memory_order_acq_rel)) return;
  if (auto locked = service.lock()) {
    locked->RequestStopSubscription(control->id);
  }
}

StatusResult<SystemStatusCapabilities> SystemStatus::GetCapabilities() const {
  if (auto service = service_.lock()) return service->QueryCapabilities();
  return StatusResult<SystemStatusCapabilities>::Failure(detail::Error(StatusErrorCode::Closed));
}

Task<StatusResult<NetworkStatus>> SystemStatus::QueryNetworkStatusAsync() const {
  return detail::RunNetworkQuery(service_);
}

StatusResult<Subscription> SystemStatus::SubscribeNetwork(NetworkCallback on_change,
                                                          SubscribeOptions options) const {
  if (auto service = service_.lock()) return service->AdmitNetworkSubscription(std::move(on_change), options);
  return StatusResult<Subscription>::Failure(detail::Error(StatusErrorCode::Closed));
}

Task<StatusResult<PowerStatus>> SystemStatus::QueryPowerStatusAsync() const {
  return detail::RunPowerQuery(service_);
}

StatusResult<Subscription> SystemStatus::SubscribePower(PowerCallback on_change,
                                                        SubscribeOptions options) const {
  if (auto service = service_.lock()) return service->AdmitPowerSubscription(std::move(on_change), options);
  return StatusResult<Subscription>::Failure(detail::Error(StatusErrorCode::Closed));
}

Task<StatusResult<KeepAwakeGuard>> SystemStatus::AcquireKeepAwakeAsync(KeepAwakeMode mode,
                                                                       KeepAwakeOptions options) const {
  return detail::RunKeepAwakeAcquire(service_, mode, std::move(options));
}

bool SystemStatus::IsKeepAwakeActive(KeepAwakeMode mode) const {
  if (auto service = service_.lock()) return service->IsKeepAwakeActive(mode);
  return false;
}

SystemStatus UseSystemStatus() {
  return *UseService<SystemStatus>();
}

void Install(ApplicationContext& context) {
  detail::InstallService(context, detail::CreatePlatformBackend);
}

} // namespace huxerui::systemstatus
