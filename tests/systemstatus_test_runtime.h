#pragma once

#include <huxerui/app.h>

#include <deque>
#include <functional>
#include <mutex>
#include <stdexcept>

namespace huxerui::systemstatus::testing {

inline void Check(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

class TestRuntime final : public huxerui::Runtime {
public:
  explicit TestRuntime(const huxerui::Application& application)
      : Runtime([this](std::function<void()> callback) {
          std::lock_guard lock(mutex_);
          pending_.push_back(std::move(callback));
        }) {
    InitializeApplication(application, huxerui::LaunchActivation{}, huxerui::ApplicationLifecycleState::Active);
  }

  ~TestRuntime() override { Retire(); }

  void Shutdown() { Retire(); }

  void SetLifecycle(huxerui::ApplicationLifecycleState lifecycle) {
    UpdateApplicationLifecycleState(lifecycle);
    Pump();
  }

  std::size_t Pending() const {
    std::lock_guard lock(mutex_);
    return pending_.size();
  }

  void Pump() {
    std::size_t iterations = 0;
    while (Pending() > 0) {
      Check(++iterations < 500, "The application callback queue did not settle.");
      std::function<void()> callback;
      {
        std::lock_guard lock(mutex_);
        callback = std::move(pending_.front());
        pending_.pop_front();
      }
      callback();
    }
  }

private:
  void OnRuntimeStopped() override {}

  mutable std::mutex mutex_;
  std::deque<std::function<void()>> pending_;
};

} // namespace huxerui::systemstatus::testing
