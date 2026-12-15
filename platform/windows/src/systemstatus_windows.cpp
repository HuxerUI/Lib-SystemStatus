#if defined(_WIN32)

#include "../../../src/platform_backend.h"
#include "systemstatus_windows_internal.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netlistmgr.h>
#include <ocidl.h>
#include <wrl/client.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace huxerui::systemstatus::detail::win {

PowerStatus ConvertPowerSample(const RawPowerSample& sample) noexcept {
  PowerStatus status;
  status.observed_at = std::chrono::steady_clock::now();
  status.is_power_saver = sample.power_saver;

  if (sample.ac_line_status == 1) {
    status.source = PowerSource::External;
  } else if (sample.ac_line_status == 0) {
    status.source = PowerSource::Battery;
  } else {
    status.source = PowerSource::Unknown;
  }

  if (sample.battery_flag == 255) {
    status.battery_status = BatteryStatus::Unknown;
  } else if ((sample.battery_flag & 128) != 0) {
    status.battery_status = BatteryStatus::NoBattery;
  } else if ((sample.battery_flag & 8) != 0) {
    status.battery_status = BatteryStatus::Charging;
  } else if (status.source == PowerSource::External) {
    if (sample.battery_life_percent == 100) {
      status.battery_status = BatteryStatus::Full;
    } else if (sample.battery_life_percent <= 100) {
      status.battery_status = BatteryStatus::NotCharging;
    } else {
      status.battery_status = BatteryStatus::Unknown;
    }
  } else if (status.source == PowerSource::Battery) {
    status.battery_status = BatteryStatus::Discharging;
  } else {
    status.battery_status = BatteryStatus::Unknown;
  }

  if (status.battery_status != BatteryStatus::NoBattery && sample.battery_life_percent <= 100) {
    status.battery_percent = static_cast<int>(sample.battery_life_percent);
  }

  return status;
}

NetworkConnectivity ClassifyNlmConnectivity(std::uint32_t connectivity_flags) noexcept {
  constexpr std::uint32_t kInternetMask =
      static_cast<std::uint32_t>(NLM_CONNECTIVITY_IPV4_INTERNET) |
      static_cast<std::uint32_t>(NLM_CONNECTIVITY_IPV6_INTERNET);
  constexpr std::uint32_t kLocalMask =
      static_cast<std::uint32_t>(NLM_CONNECTIVITY_IPV4_LOCALNETWORK) |
      static_cast<std::uint32_t>(NLM_CONNECTIVITY_IPV6_LOCALNETWORK) |
      static_cast<std::uint32_t>(NLM_CONNECTIVITY_IPV4_SUBNET) |
      static_cast<std::uint32_t>(NLM_CONNECTIVITY_IPV6_SUBNET) |
      static_cast<std::uint32_t>(NLM_CONNECTIVITY_IPV4_NOTRAFFIC) |
      static_cast<std::uint32_t>(NLM_CONNECTIVITY_IPV6_NOTRAFFIC);

  if ((connectivity_flags & kInternetMask) != 0) {
    return NetworkConnectivity::Online;
  }
  if ((connectivity_flags & kLocalMask) != 0) {
    return NetworkConnectivity::LocalOnly;
  }
  return NetworkConnectivity::Offline;
}

std::optional<bool> ClassifyNlmCost(std::uint32_t cost_flags) noexcept {
  constexpr std::uint32_t kMeteredMask =
      static_cast<std::uint32_t>(NLM_CONNECTION_COST_FIXED) |
      static_cast<std::uint32_t>(NLM_CONNECTION_COST_VARIABLE) |
      static_cast<std::uint32_t>(NLM_CONNECTION_COST_OVERDATALIMIT) |
      static_cast<std::uint32_t>(NLM_CONNECTION_COST_ROAMING);
  if ((cost_flags & kMeteredMask) != 0) {
    return true;
  }
  if ((cost_flags & static_cast<std::uint32_t>(NLM_CONNECTION_COST_UNRESTRICTED)) != 0) {
    return false;
  }
  return std::nullopt;
}

NetworkTransport ClassifyAdapterIfType(std::uint32_t if_type) noexcept {
  switch (if_type) {
    case IF_TYPE_ETHERNET_CSMACD:
    case IF_TYPE_ETHERNET_3MBIT:
    case IF_TYPE_GIGABITETHERNET:
      return NetworkTransport::Ethernet;
    case IF_TYPE_IEEE80211:
      return NetworkTransport::Wifi;
    case IF_TYPE_WWANPP:
    case IF_TYPE_WWANPP2:
      return NetworkTransport::Cellular;
    case IF_TYPE_SOFTWARE_LOOPBACK:
      return NetworkTransport::None;
    default:
      return NetworkTransport::Other;
  }
}

bool IsVpnAdapterIfType(std::uint32_t if_type) noexcept {
  return if_type == IF_TYPE_TUNNEL || if_type == IF_TYPE_PPP || if_type == IF_TYPE_PROP_VIRTUAL;
}

} // namespace huxerui::systemstatus::detail::win

namespace huxerui::systemstatus::detail {

namespace {

constexpr UINT kMsgRefreshPower = WM_APP + 1;
constexpr UINT kMsgStopWorker = WM_APP + 2;

#if !defined(HUXERUI_WINDOWS_7_COMPAT)
const GUID kGuidPowerSavingStatus = {
    0xE00958C0, 0xC213, 0x4ACE, {0xAC, 0x77, 0xFE, 0xCC, 0xED, 0x2E, 0xEE, 0xA5}};
#endif

std::wstring Utf8ToWide(std::string_view text) {
  if (text.empty()) return {};
  const int needed = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
  if (needed <= 0) return {};
  std::wstring result(static_cast<std::size_t>(needed), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), needed);
  return result;
}

StatusResult<PowerStatus> ReadWindowsPowerStatus() {
  SYSTEM_POWER_STATUS sys_status{};
  if (!GetSystemPowerStatus(&sys_status)) {
    return StatusResult<PowerStatus>::Failure(
        Error(StatusErrorCode::QueryFailed, "GetSystemPowerStatus failed."));
  }

  win::RawPowerSample sample;
  sample.ac_line_status = sys_status.ACLineStatus;
  sample.battery_flag = sys_status.BatteryFlag;
  sample.battery_life_percent = sys_status.BatteryLifePercent;
#if !defined(HUXERUI_WINDOWS_7_COMPAT)
  sample.power_saver = (sys_status.SystemStatusFlag != 0);
#endif
  return StatusResult<PowerStatus>::Success(win::ConvertPowerSample(sample));
}

struct AdapterTransportSummary {
  NetworkTransport transport = NetworkTransport::Unknown;
  std::optional<bool> is_vpn;
};

int TransportPriority(NetworkTransport transport) noexcept {
  switch (transport) {
    case NetworkTransport::Ethernet:
      return 4;
    case NetworkTransport::Wifi:
      return 3;
    case NetworkTransport::Cellular:
      return 2;
    case NetworkTransport::Other:
      return 1;
    case NetworkTransport::Unknown:
    case NetworkTransport::None:
      return 0;
  }
  return 0;
}

AdapterTransportSummary InspectActiveAdapters() {
  AdapterTransportSummary summary;
  ULONG buffer_size = 16 * 1024;
  std::vector<std::uint8_t> buffer(buffer_size);
  ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER |
                GAA_FLAG_INCLUDE_GATEWAYS;

  ULONG result = GetAdaptersAddresses(AF_UNSPEC, flags, nullptr,
                                      reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data()), &buffer_size);
  if (result == ERROR_BUFFER_OVERFLOW) {
    buffer.resize(buffer_size);
    result = GetAdaptersAddresses(AF_UNSPEC, flags, nullptr,
                                  reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data()), &buffer_size);
  }
  if (result != NO_ERROR) {
    return summary;
  }

  bool saw_vpn = false;
  bool saw_any_up = false;
  NetworkTransport best_with_gateway = NetworkTransport::None;
  NetworkTransport best_up = NetworkTransport::None;

  for (auto* adapter = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data()); adapter != nullptr;
       adapter = adapter->Next) {
    if (adapter->OperStatus != IfOperStatusUp) continue;
    if (adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;

    saw_any_up = true;
    const bool is_vpn = win::IsVpnAdapterIfType(adapter->IfType);
    if (is_vpn) {
      saw_vpn = true;
      continue;
    }

    const NetworkTransport kind = win::ClassifyAdapterIfType(adapter->IfType);
    if (adapter->FirstGatewayAddress != nullptr) {
      if (TransportPriority(kind) > TransportPriority(best_with_gateway)) {
        best_with_gateway = kind;
      }
    }
    if (TransportPriority(kind) > TransportPriority(best_up)) {
      best_up = kind;
    }
  }

  if (best_with_gateway != NetworkTransport::None) {
    summary.transport = best_with_gateway;
  } else if (best_up != NetworkTransport::None) {
    summary.transport = best_up;
  } else if (saw_vpn) {
    summary.transport = NetworkTransport::Other;
  } else if (!saw_any_up) {
    summary.transport = NetworkTransport::None;
  }
  summary.is_vpn = saw_vpn;
  return summary;
}

struct ScopedComInit final {
  bool should_uninit = false;

  explicit ScopedComInit(DWORD coinit) noexcept {
    const HRESULT hr = CoInitializeEx(nullptr, coinit);
    should_uninit = SUCCEEDED(hr);
    ok = should_uninit || hr == RPC_E_CHANGED_MODE;
  }

  ~ScopedComInit() {
    if (should_uninit) CoUninitialize();
  }

  bool ok = false;
};

StatusResult<NetworkStatus> ReadWindowsNetworkStatus(INetworkListManager* existing_manager = nullptr) {
  std::optional<ScopedComInit> com_guard;
  Microsoft::WRL::ComPtr<INetworkListManager> manager = existing_manager;
  if (!manager) {
    com_guard.emplace(COINIT_MULTITHREADED);
    if (!com_guard->ok) {
      return StatusResult<NetworkStatus>::Failure(
          Error(StatusErrorCode::QueryFailed, "Failed to initialize COM for network status query."));
    }
    const HRESULT create_hr = CoCreateInstance(CLSID_NetworkListManager, nullptr, CLSCTX_ALL,
                                               IID_PPV_ARGS(&manager));
    if (FAILED(create_hr) || !manager) {
      return StatusResult<NetworkStatus>::Failure(
          Error(StatusErrorCode::QueryFailed, "Failed to create INetworkListManager."));
    }
  }

  NetworkStatus status;
  status.observed_at = std::chrono::steady_clock::now();

  NLM_CONNECTIVITY connectivity = NLM_CONNECTIVITY_DISCONNECTED;
  const HRESULT conn_hr = manager->GetConnectivity(&connectivity);
  if (FAILED(conn_hr)) {
    return StatusResult<NetworkStatus>::Failure(
        Error(StatusErrorCode::QueryFailed, "INetworkListManager::GetConnectivity failed."));
  }
  status.connectivity = win::ClassifyNlmConnectivity(static_cast<std::uint32_t>(connectivity));

  Microsoft::WRL::ComPtr<INetworkCostManager> cost_manager;
  if (SUCCEEDED(manager.As(&cost_manager)) && cost_manager) {
    DWORD cost = 0;
    if (SUCCEEDED(cost_manager->GetCost(&cost, nullptr))) {
      status.is_metered = win::ClassifyNlmCost(static_cast<std::uint32_t>(cost));
    }
  }

  if (status.connectivity == NetworkConnectivity::Offline) {
    status.transport = NetworkTransport::None;
    status.is_vpn = false;
  } else {
    const auto adapters = InspectActiveAdapters();
    status.transport = adapters.transport;
    status.is_vpn = adapters.is_vpn;
  }

  return StatusResult<NetworkStatus>::Success(status);
}

class NetworkEventsSink final : public INetworkListManagerEvents, public INetworkCostManagerEvents {
public:
  explicit NetworkEventsSink(std::function<void()> on_change) : on_change_(std::move(on_change)) {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override {
    if (!object) return E_POINTER;
    if (riid == IID_IUnknown || riid == IID_INetworkListManagerEvents) {
      *object = static_cast<INetworkListManagerEvents*>(this);
      AddRef();
      return S_OK;
    }
    if (riid == IID_INetworkCostManagerEvents) {
      *object = static_cast<INetworkCostManagerEvents*>(this);
      AddRef();
      return S_OK;
    }
    *object = nullptr;
    return E_NOINTERFACE;
  }

  ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_count_; }

  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG remaining = --ref_count_;
    if (remaining == 0) delete this;
    return remaining;
  }

  HRESULT STDMETHODCALLTYPE ConnectivityChanged(NLM_CONNECTIVITY) override {
    if (on_change_) on_change_();
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE CostChanged(DWORD, NLM_SOCKADDR*) override {
    if (on_change_) on_change_();
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE DataPlanStatusChanged(NLM_SOCKADDR*) override {
    if (on_change_) on_change_();
    return S_OK;
  }

private:
  std::atomic<ULONG> ref_count_{1};
  std::function<void()> on_change_;
};

class FallbackExecutionStateThread final {
public:
  ~FallbackExecutionStateThread() { Stop(); }

  void Update(bool keep_system, bool keep_display) {
    std::lock_guard lock(mutex_);
    keep_system_ = keep_system;
    keep_display_ = keep_display;
    if (!keep_system_ && !keep_display_ && !running_) return;
    if (!running_) {
      running_ = true;
      stop_requested_ = false;
      worker_ = std::thread([this] { Run(); });
    }
    cv_.notify_one();
  }

  void Stop() noexcept {
    {
      std::lock_guard lock(mutex_);
      if (!running_) return;
      keep_system_ = false;
      keep_display_ = false;
      stop_requested_ = true;
      cv_.notify_one();
    }
    if (worker_.joinable()) worker_.join();
    running_ = false;
  }

private:
  void Run() {
    bool applied_system = false;
    bool applied_display = false;
    for (;;) {
      bool target_system = false;
      bool target_display = false;
      bool stop = false;
      {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [&] {
          return stop_requested_ || keep_system_ != applied_system || keep_display_ != applied_display;
        });
        target_system = keep_system_;
        target_display = keep_display_;
        stop = stop_requested_;
      }

      EXECUTION_STATE flags = ES_CONTINUOUS;
      if (target_system) flags |= ES_SYSTEM_REQUIRED;
      if (target_display) flags |= ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED;
      SetThreadExecutionState(flags);
      applied_system = target_system;
      applied_display = target_display;

      if (stop) {
        SetThreadExecutionState(ES_CONTINUOUS);
        break;
      }
    }
  }

  std::mutex mutex_;
  std::condition_variable cv_;
  std::thread worker_;
  bool running_ = false;
  bool stop_requested_ = false;
  bool keep_system_ = false;
  bool keep_display_ = false;
};

class WindowsPowerMonitorSession final {
public:
  explicit WindowsPowerMonitorSession(PowerCallback receiver) : receiver_(std::move(receiver)) {}

  ~WindowsPowerMonitorSession() { Stop(); }

  StatusResult<void> Start() {
    std::mutex ready_mutex;
    std::condition_variable ready_cv;
    bool ready = false;
    bool started = false;

    worker_ = std::thread([this, &ready_mutex, &ready_cv, &ready, &started] {
      const wchar_t* class_name = L"HuxerUISystemStatusPowerWindow";
      WNDCLASSEXW wc{};
      wc.cbSize = sizeof(wc);
      wc.lpfnWndProc = &WindowsPowerMonitorSession::WindowProc;
      wc.hInstance = GetModuleHandleW(nullptr);
      wc.lpszClassName = class_name;
      RegisterClassExW(&wc);

      HWND hwnd = CreateWindowExW(0, class_name, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                                  wc.hInstance, this);
      {
        std::lock_guard lock(ready_mutex);
        hwnd_ = hwnd;
        started = (hwnd != nullptr);
        ready = true;
      }
      ready_cv.notify_one();

      if (!hwnd) return;

      HPOWERNOTIFY ac_notify = RegisterPowerSettingNotification(
          hwnd, &GUID_ACDC_POWER_SOURCE, DEVICE_NOTIFY_WINDOW_HANDLE);
      HPOWERNOTIFY pct_notify = RegisterPowerSettingNotification(
          hwnd, &GUID_BATTERY_PERCENTAGE_REMAINING, DEVICE_NOTIFY_WINDOW_HANDLE);
#if !defined(HUXERUI_WINDOWS_7_COMPAT)
      HPOWERNOTIFY saver_notify = RegisterPowerSettingNotification(
          hwnd, &kGuidPowerSavingStatus, DEVICE_NOTIFY_WINDOW_HANDLE);
#endif

      EmitCurrent();

      MSG msg{};
      while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == kMsgStopWorker) break;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
      }

#if !defined(HUXERUI_WINDOWS_7_COMPAT)
      if (saver_notify) UnregisterPowerSettingNotification(saver_notify);
#endif
      if (pct_notify) UnregisterPowerSettingNotification(pct_notify);
      if (ac_notify) UnregisterPowerSettingNotification(ac_notify);
      DestroyWindow(hwnd);
      hwnd_ = nullptr;
    });

    std::unique_lock lock(ready_mutex);
    ready_cv.wait(lock, [&] { return ready; });
    if (!started) {
      if (worker_.joinable()) worker_.join();
      return StatusResult<void>::Failure(
          Error(StatusErrorCode::SubscribeFailed, "Failed to create Windows power monitor message window."));
    }
    return StatusResult<void>::Success();
  }

  void Stop() noexcept {
    if (stopped_.exchange(true, std::memory_order_acq_rel)) return;
    if (hwnd_) {
      PostMessageW(hwnd_, kMsgStopWorker, 0, 0);
      PostMessageW(hwnd_, WM_CLOSE, 0, 0);
    }
    if (worker_.joinable()) worker_.join();
  }

private:
  void EmitCurrent() {
    if (stopped_.load(std::memory_order_acquire)) return;
    if (receiver_) receiver_(ReadWindowsPowerStatus());
  }

  static LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    auto* self = reinterpret_cast<WindowsPowerMonitorSession*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
      const auto* created = reinterpret_cast<const CREATESTRUCTW*>(lparam);
      self = static_cast<WindowsPowerMonitorSession*>(created->lpCreateParams);
      SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
      return DefWindowProcW(hwnd, msg, wparam, lparam);
    }
    if (self) {
      if (msg == WM_POWERBROADCAST &&
          (wparam == PBT_APMPOWERSTATUSCHANGE || wparam == PBT_POWERSETTINGCHANGE)) {
        self->EmitCurrent();
        return TRUE;
      }
      if (msg == kMsgRefreshPower) {
        self->EmitCurrent();
        return 0;
      }
      if (msg == WM_CLOSE || msg == kMsgStopWorker) {
        PostQuitMessage(0);
        return 0;
      }
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
  }

  PowerCallback receiver_;
  std::atomic<bool> stopped_{false};
  std::atomic<HWND> hwnd_{nullptr};
  std::thread worker_;
};

class WindowsNetworkMonitorSession final {
public:
  explicit WindowsNetworkMonitorSession(NetworkCallback receiver) : receiver_(std::move(receiver)) {}

  ~WindowsNetworkMonitorSession() { Stop(); }

  StatusResult<void> Start() {
    std::mutex ready_mutex;
    std::condition_variable ready_cv;
    bool ready = false;
    StatusResult<void> result = StatusResult<void>::Success();

    worker_ = std::thread([this, &ready_mutex, &ready_cv, &ready, &result] {
      const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
      if (FAILED(com_hr)) {
        {
          std::lock_guard lock(ready_mutex);
          result = StatusResult<void>::Failure(
              Error(StatusErrorCode::SubscribeFailed, "Failed to initialize STA COM for network monitor."));
          ready = true;
        }
        ready_cv.notify_one();
        return;
      }

      thread_id_ = GetCurrentThreadId();
      MSG msg{};
      PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);

      Microsoft::WRL::ComPtr<INetworkListManager> manager;
      const HRESULT create_hr = CoCreateInstance(CLSID_NetworkListManager, nullptr, CLSCTX_ALL,
                                                 IID_PPV_ARGS(&manager));
      if (FAILED(create_hr) || !manager) {
        CoUninitialize();
        {
          std::lock_guard lock(ready_mutex);
          result = StatusResult<void>::Failure(
              Error(StatusErrorCode::SubscribeFailed, "Failed to create INetworkListManager."));
          ready = true;
        }
        ready_cv.notify_one();
        return;
      }

      Microsoft::WRL::ComPtr<IConnectionPointContainer> container;
      Microsoft::WRL::ComPtr<IConnectionPoint> list_cp;
      Microsoft::WRL::ComPtr<IConnectionPoint> cost_cp;
      DWORD list_cookie = 0;
      DWORD cost_cookie = 0;

      auto* sink = new NetworkEventsSink([this, manager_ptr = manager.Get()] {
        if (stopped_.load(std::memory_order_acquire)) return;
        if (receiver_) receiver_(ReadWindowsNetworkStatus(manager_ptr));
      });

      bool advised = false;
      if (SUCCEEDED(manager.As(&container)) && container) {
        if (SUCCEEDED(container->FindConnectionPoint(IID_INetworkListManagerEvents, &list_cp)) && list_cp) {
          if (SUCCEEDED(list_cp->Advise(static_cast<INetworkListManagerEvents*>(sink), &list_cookie))) {
            advised = true;
          }
        }
        if (SUCCEEDED(container->FindConnectionPoint(IID_INetworkCostManagerEvents, &cost_cp)) && cost_cp) {
          cost_cp->Advise(static_cast<INetworkCostManagerEvents*>(sink), &cost_cookie);
        }
      }

      if (!advised) {
        sink->Release();
        CoUninitialize();
        {
          std::lock_guard lock(ready_mutex);
          result = StatusResult<void>::Failure(
              Error(StatusErrorCode::SubscribeFailed, "Failed to subscribe to INetworkListManagerEvents."));
          ready = true;
        }
        ready_cv.notify_one();
        return;
      }

      {
        std::lock_guard lock(ready_mutex);
        result = StatusResult<void>::Success();
        ready = true;
      }
      ready_cv.notify_one();

      if (!stopped_.load(std::memory_order_acquire) && receiver_) {
        receiver_(ReadWindowsNetworkStatus(manager.Get()));
      }

      while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == kMsgStopWorker) break;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
      }

      if (cost_cp && cost_cookie != 0) cost_cp->Unadvise(cost_cookie);
      if (list_cp && list_cookie != 0) list_cp->Unadvise(list_cookie);
      sink->Release();
      cost_cp.Reset();
      list_cp.Reset();
      container.Reset();
      manager.Reset();
      CoUninitialize();
    });

    std::unique_lock lock(ready_mutex);
    ready_cv.wait(lock, [&] { return ready; });
    if (!result.Succeeded() && worker_.joinable()) {
      worker_.join();
    }
    return result;
  }

  void Stop() noexcept {
    if (stopped_.exchange(true, std::memory_order_acq_rel)) return;
    const DWORD tid = thread_id_.load(std::memory_order_acquire);
    if (tid != 0) {
      PostThreadMessageW(tid, kMsgStopWorker, 0, 0);
    }
    if (worker_.joinable()) worker_.join();
  }

private:
  NetworkCallback receiver_;
  std::atomic<bool> stopped_{false};
  std::atomic<DWORD> thread_id_{0};
  std::thread worker_;
};

class WindowsPlatformBackend final : public PlatformBackend {
public:
  ~WindowsPlatformBackend() override { ReleaseAllKeepAwake(); }

  StatusResult<SystemStatusCapabilities> QueryCapabilities() override {
    SystemStatusCapabilities caps;
    caps.network.can_query = true;
    caps.network.can_subscribe = true;
    caps.network.reports_transport = true;
    caps.network.reports_metered = true;
    caps.network.reports_constrained = false;

    caps.power.can_query = true;
    caps.power.can_subscribe = true;
    caps.power.reports_source = true;
    caps.power.reports_battery_status = true;
    caps.power.reports_battery_percent = true;
#if defined(HUXERUI_WINDOWS_7_COMPAT)
    caps.power.reports_power_saver = false;
#else
    caps.power.reports_power_saver = true;
#endif

    caps.keep_awake.supports_system = true;
    caps.keep_awake.supports_display = true;
    caps.keep_awake.requires_foreground = false;
    caps.keep_awake.releases_on_background = false;
    return StatusResult<SystemStatusCapabilities>::Success(caps);
  }

  StopOperation QueryNetworkStatus(std::function<void(StatusResult<NetworkStatus>)> completion) override {
    completion(ReadWindowsNetworkStatus());
    return {};
  }

  StatusResult<StopOperation> StartNetworkMonitor(NetworkCallback receiver) override {
    auto session = std::make_shared<WindowsNetworkMonitorSession>(std::move(receiver));
    const auto started = session->Start();
    if (!started.Succeeded()) {
      return StatusResult<StopOperation>::Failure(started.Error());
    }
    return StatusResult<StopOperation>::Success([session] { session->Stop(); });
  }

  StopOperation QueryPowerStatus(std::function<void(StatusResult<PowerStatus>)> completion) override {
    completion(ReadWindowsPowerStatus());
    return {};
  }

  StatusResult<StopOperation> StartPowerMonitor(PowerCallback receiver) override {
    auto session = std::make_shared<WindowsPowerMonitorSession>(std::move(receiver));
    const auto started = session->Start();
    if (!started.Succeeded()) {
      return StatusResult<StopOperation>::Failure(started.Error());
    }
    return StatusResult<StopOperation>::Success([session] { session->Stop(); });
  }

  StopOperation SetKeepAwake(const KeepAwakeTarget& target,
                             std::function<void(StatusResult<void>)> completion) override {
    completion(ApplyKeepAwake(target));
    return {};
  }

  void ReleaseAllKeepAwake() noexcept override {
    std::lock_guard lock(keep_awake_mutex_);
    ReleasePowerRequestLocked();
    fallback_thread_.Stop();
  }

private:
  void ReleasePowerRequestLocked() noexcept {
    if (power_request_ != INVALID_HANDLE_VALUE) {
      if (applied_display_) PowerClearRequest(power_request_, PowerRequestDisplayRequired);
      if (applied_system_) PowerClearRequest(power_request_, PowerRequestSystemRequired);
      CloseHandle(power_request_);
      power_request_ = INVALID_HANDLE_VALUE;
    }
    applied_system_ = false;
    applied_display_ = false;
    applied_reason_.clear();
  }

  StatusResult<void> ApplyKeepAwake(const KeepAwakeTarget& target) {
    std::lock_guard lock(keep_awake_mutex_);
    if (!target.keep_system && !target.keep_display) {
      ReleasePowerRequestLocked();
      fallback_thread_.Update(false, false);
      return StatusResult<void>::Success();
    }

    const std::string effective_reason = target.reason.empty() ? "HuxerUI KeepAwake" : target.reason;
    const bool need_new_handle =
        (power_request_ == INVALID_HANDLE_VALUE) || (effective_reason != applied_reason_);

    if (need_new_handle) {
      std::wstring wide_reason = Utf8ToWide(effective_reason);
      REASON_CONTEXT context{};
      context.Version = POWER_REQUEST_CONTEXT_VERSION;
      context.Flags = POWER_REQUEST_CONTEXT_SIMPLE_STRING;
      context.Reason.SimpleReasonString = wide_reason.data();

      HANDLE next_handle = PowerCreateRequest(&context);
      if (next_handle != INVALID_HANDLE_VALUE) {
        bool next_system = false;
        bool next_display = false;
        bool ok = true;

        if (target.keep_system) {
          if (PowerSetRequest(next_handle, PowerRequestSystemRequired)) {
            next_system = true;
          } else {
            ok = false;
          }
        }
        if (ok && target.keep_display) {
          if (PowerSetRequest(next_handle, PowerRequestDisplayRequired)) {
            next_display = true;
          } else {
            ok = false;
          }
        }

        if (ok) {
          ReleasePowerRequestLocked();
          fallback_thread_.Update(false, false);
          power_request_ = next_handle;
          applied_system_ = next_system;
          applied_display_ = next_display;
          applied_reason_ = effective_reason;
          return StatusResult<void>::Success();
        }

        if (next_display) PowerClearRequest(next_handle, PowerRequestDisplayRequired);
        if (next_system) PowerClearRequest(next_handle, PowerRequestSystemRequired);
        CloseHandle(next_handle);
      }

      ReleasePowerRequestLocked();
      fallback_thread_.Update(target.keep_system, target.keep_display);
      return StatusResult<void>::Success();
    }

    if (target.keep_system != applied_system_) {
      const BOOL ok = target.keep_system
          ? PowerSetRequest(power_request_, PowerRequestSystemRequired)
          : PowerClearRequest(power_request_, PowerRequestSystemRequired);
      if (!ok) {
        return StatusResult<void>::Failure(
            Error(StatusErrorCode::AcquireFailed, "PowerSetRequest/PowerClearRequest for system failed."));
      }
      applied_system_ = target.keep_system;
    }

    if (target.keep_display != applied_display_) {
      const BOOL ok = target.keep_display
          ? PowerSetRequest(power_request_, PowerRequestDisplayRequired)
          : PowerClearRequest(power_request_, PowerRequestDisplayRequired);
      if (!ok) {
        return StatusResult<void>::Failure(
            Error(StatusErrorCode::AcquireFailed, "PowerSetRequest/PowerClearRequest for display failed."));
      }
      applied_display_ = target.keep_display;
    }

    return StatusResult<void>::Success();
  }

  std::mutex keep_awake_mutex_;
  HANDLE power_request_ = INVALID_HANDLE_VALUE;
  bool applied_system_ = false;
  bool applied_display_ = false;
  std::string applied_reason_;
  FallbackExecutionStateThread fallback_thread_;
};

} // namespace

std::shared_ptr<PlatformBackend> CreatePlatformBackend(Runtime&) {
  return std::make_shared<WindowsPlatformBackend>();
}

} // namespace huxerui::systemstatus::detail

#endif
