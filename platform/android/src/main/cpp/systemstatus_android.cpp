#if defined(__ANDROID__)

#include "../../../../../src/platform_backend.h"

#include <huxerui/android/platform_registry.h>
#include <jni.h>

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace huxerui::systemstatus::detail {

namespace {

constexpr int kTriFalse = 0;
constexpr int kTriTrue = 1;

StatusErrorCode MapBridgeError(int code) noexcept {
  switch (code) {
    case 1:
      return StatusErrorCode::Unsupported;
    case 2:
      return StatusErrorCode::Unavailable;
    case 3:
      return StatusErrorCode::PermissionDenied;
    case 4:
      return StatusErrorCode::ConfigurationMissing;
    case 5:
      return StatusErrorCode::QueryFailed;
    case 6:
      return StatusErrorCode::SubscribeFailed;
    case 7:
      return StatusErrorCode::AcquireFailed;
    default:
      return StatusErrorCode::QueryFailed;
  }
}

std::optional<bool> DecodeTri(int value) noexcept {
  if (value == kTriTrue) return true;
  if (value == kTriFalse) return false;
  return std::nullopt;
}

NetworkStatus DecodeNetwork(int connectivity, int transport, int is_vpn, int is_metered, int is_constrained) {
  NetworkStatus status;
  status.observed_at = std::chrono::steady_clock::now();
  switch (connectivity) {
    case 1:
      status.connectivity = NetworkConnectivity::Offline;
      break;
    case 2:
      status.connectivity = NetworkConnectivity::LocalOnly;
      break;
    case 3:
      status.connectivity = NetworkConnectivity::Online;
      break;
    default:
      status.connectivity = NetworkConnectivity::Unknown;
      break;
  }
  switch (transport) {
    case 1:
      status.transport = NetworkTransport::None;
      break;
    case 2:
      status.transport = NetworkTransport::Wifi;
      break;
    case 3:
      status.transport = NetworkTransport::Cellular;
      break;
    case 4:
      status.transport = NetworkTransport::Ethernet;
      break;
    case 5:
      status.transport = NetworkTransport::Other;
      break;
    default:
      status.transport = NetworkTransport::Unknown;
      break;
  }
  status.is_vpn = DecodeTri(is_vpn);
  status.is_metered = DecodeTri(is_metered);
  status.is_constrained = DecodeTri(is_constrained);
  return status;
}

PowerStatus DecodePower(int source, int battery_status, int battery_percent, int is_power_saver) {
  PowerStatus status;
  status.observed_at = std::chrono::steady_clock::now();
  switch (source) {
    case 1:
      status.source = PowerSource::External;
      break;
    case 2:
      status.source = PowerSource::Battery;
      break;
    default:
      status.source = PowerSource::Unknown;
      break;
  }
  switch (battery_status) {
    case 1:
      status.battery_status = BatteryStatus::NoBattery;
      break;
    case 2:
      status.battery_status = BatteryStatus::Discharging;
      break;
    case 3:
      status.battery_status = BatteryStatus::Charging;
      break;
    case 4:
      status.battery_status = BatteryStatus::Full;
      break;
    case 5:
      status.battery_status = BatteryStatus::NotCharging;
      break;
    default:
      status.battery_status = BatteryStatus::Unknown;
      break;
  }
  if (battery_percent >= 0 && battery_percent <= 100) {
    status.battery_percent = battery_percent;
  }
  status.is_power_saver = DecodeTri(is_power_saver);
  return status;
}

class AndroidPlatformBackend;

std::mutex g_registry_mutex;
std::uint64_t g_next_handle = 1;
std::map<std::uint64_t, std::weak_ptr<AndroidPlatformBackend>> g_backends;

struct ScopedJniEnv {
  JavaVM* vm = nullptr;
  JNIEnv* env = nullptr;
  bool attached = false;

  explicit ScopedJniEnv(JavaVM* java_vm) : vm(java_vm) {
    if (!vm) return;
    const jint status = vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (status == JNI_EDETACHED) {
      if (vm->AttachCurrentThread(&env, nullptr) == JNI_OK) {
        attached = true;
      } else {
        env = nullptr;
      }
    } else if (status != JNI_OK) {
      env = nullptr;
    }
  }

  ~ScopedJniEnv() {
    if (attached && vm) vm->DetachCurrentThread();
  }
};

class AndroidPlatformBackend final : public PlatformBackend,
                                     public std::enable_shared_from_this<AndroidPlatformBackend> {
public:
  AndroidPlatformBackend(JNIEnv* env, jobject context) {
    if (!env || !context) return;
    env->GetJavaVM(&vm_);
    jclass local_class = env->FindClass("org/huxerui/lib/systemstatus/SystemStatusBridge");
    if (!local_class) {
      env->ExceptionClear();
      return;
    }
    bridge_class_ = static_cast<jclass>(env->NewGlobalRef(local_class));
    env->DeleteLocalRef(local_class);

    ctor_ = env->GetMethodID(bridge_class_, "<init>", "(Landroid/content/Context;J)V");
    attach_context_ = env->GetMethodID(bridge_class_, "attachContext", "(Landroid/content/Context;)V");
    dispose_ = env->GetMethodID(bridge_class_, "dispose", "()V");
    query_network_ = env->GetMethodID(bridge_class_, "queryNetworkSnapshot", "()[I");
    start_network_ = env->GetMethodID(bridge_class_, "startNetworkMonitor", "()I");
    stop_network_ = env->GetMethodID(bridge_class_, "stopNetworkMonitor", "()V");
    query_power_ = env->GetMethodID(bridge_class_, "queryPowerSnapshot", "()[I");
    start_power_ = env->GetMethodID(bridge_class_, "startPowerMonitor", "()I");
    stop_power_ = env->GetMethodID(bridge_class_, "stopPowerMonitor", "()V");
    set_keep_awake_ = env->GetMethodID(bridge_class_, "setKeepAwake", "(ZZLjava/lang/String;)I");
    release_all_keep_awake_ = env->GetMethodID(bridge_class_, "releaseAllKeepAwake", "()V");

    if (env->ExceptionCheck()) {
      env->ExceptionClear();
      return;
    }

    context_global_ = env->NewGlobalRef(context);
  }

  ~AndroidPlatformBackend() override {
    ReleaseAllKeepAwake();
    {
      std::lock_guard lock(g_registry_mutex);
      if (handle_ != 0) g_backends.erase(handle_);
    }
    ScopedJniEnv jni(vm_);
    if (jni.env) {
      if (bridge_obj_ && dispose_) {
        jni.env->CallVoidMethod(bridge_obj_, dispose_);
        jni.env->ExceptionClear();
      }
      if (bridge_obj_) jni.env->DeleteGlobalRef(bridge_obj_);
      if (context_global_) jni.env->DeleteGlobalRef(context_global_);
      if (bridge_class_) jni.env->DeleteGlobalRef(bridge_class_);
    }
  }

  void BindRegistry() {
    ScopedJniEnv jni(vm_);
    if (!jni.env || !bridge_class_ || !ctor_ || !context_global_) return;
    {
      std::lock_guard lock(g_registry_mutex);
      handle_ = g_next_handle++;
      g_backends[handle_] = weak_from_this();
    }
    jobject local_bridge = jni.env->NewObject(bridge_class_, ctor_, context_global_,
                                              static_cast<jlong>(handle_));
    if (jni.env->ExceptionCheck() || !local_bridge) {
      jni.env->ExceptionClear();
      return;
    }
    bridge_obj_ = jni.env->NewGlobalRef(local_bridge);
    jni.env->DeleteLocalRef(local_bridge);
  }

  StatusResult<SystemStatusCapabilities> QueryCapabilities() override {
    SystemStatusCapabilities caps;
    const bool ready = (bridge_obj_ != nullptr);
    caps.network.can_query = ready;
    caps.network.can_subscribe = ready;
    caps.network.reports_transport = ready;
    caps.network.reports_metered = ready;
    caps.network.reports_constrained = ready;

    caps.power.can_query = ready;
    caps.power.can_subscribe = ready;
    caps.power.reports_source = ready;
    caps.power.reports_battery_status = ready;
    caps.power.reports_battery_percent = ready;
    caps.power.reports_power_saver = ready;

    caps.keep_awake.supports_system = ready;
    caps.keep_awake.supports_display = ready;
    caps.keep_awake.requires_foreground = true;
    caps.keep_awake.releases_on_background = false;
    return StatusResult<SystemStatusCapabilities>::Success(caps);
  }

  StopOperation QueryNetworkStatus(std::function<void(StatusResult<NetworkStatus>)> completion) override {
    ScopedJniEnv jni(vm_);
    if (!jni.env || !bridge_obj_ || !query_network_) {
      completion(StatusResult<NetworkStatus>::Failure(Error(StatusErrorCode::Unavailable)));
      return {};
    }
    auto array = static_cast<jintArray>(jni.env->CallObjectMethod(bridge_obj_, query_network_));
    if (jni.env->ExceptionCheck() || !array) {
      jni.env->ExceptionClear();
      completion(StatusResult<NetworkStatus>::Failure(Error(StatusErrorCode::QueryFailed)));
      return {};
    }
    jint values[6]{};
    jni.env->GetIntArrayRegion(array, 0, 6, values);
    jni.env->DeleteLocalRef(array);

    if (values[0] != 0) {
      const auto code = MapBridgeError(values[0]);
      if (code == StatusErrorCode::ConfigurationMissing) {
        completion(StatusResult<NetworkStatus>::Failure(
            Error(code, "Android host manifest is missing android.permission.ACCESS_NETWORK_STATE.")));
      } else {
        completion(StatusResult<NetworkStatus>::Failure(Error(code)));
      }
      return {};
    }
    completion(StatusResult<NetworkStatus>::Success(
        DecodeNetwork(values[1], values[2], values[3], values[4], values[5])));
    return {};
  }

  StatusResult<StopOperation> StartNetworkMonitor(NetworkCallback receiver) override {
    ScopedJniEnv jni(vm_);
    if (!jni.env || !bridge_obj_ || !start_network_) {
      return StatusResult<StopOperation>::Failure(Error(StatusErrorCode::Unavailable));
    }
    {
      std::lock_guard lock(callback_mutex_);
      network_receiver_ = std::move(receiver);
    }
    const jint err = jni.env->CallIntMethod(bridge_obj_, start_network_);
    if (jni.env->ExceptionCheck()) {
      jni.env->ExceptionClear();
      std::lock_guard lock(callback_mutex_);
      network_receiver_ = {};
      return StatusResult<StopOperation>::Failure(Error(StatusErrorCode::SubscribeFailed));
    }
    if (err != 0) {
      std::lock_guard lock(callback_mutex_);
      network_receiver_ = {};
      const auto code = MapBridgeError(err);
      if (code == StatusErrorCode::ConfigurationMissing) {
        return StatusResult<StopOperation>::Failure(
            Error(code, "Android host manifest is missing android.permission.ACCESS_NETWORK_STATE."));
      }
      return StatusResult<StopOperation>::Failure(Error(code));
    }
    auto weak = weak_from_this();
    return StatusResult<StopOperation>::Success([weak] {
      if (auto self = weak.lock()) self->StopNetworkMonitor();
    });
  }

  StopOperation QueryPowerStatus(std::function<void(StatusResult<PowerStatus>)> completion) override {
    ScopedJniEnv jni(vm_);
    if (!jni.env || !bridge_obj_ || !query_power_) {
      completion(StatusResult<PowerStatus>::Failure(Error(StatusErrorCode::Unavailable)));
      return {};
    }
    auto array = static_cast<jintArray>(jni.env->CallObjectMethod(bridge_obj_, query_power_));
    if (jni.env->ExceptionCheck() || !array) {
      jni.env->ExceptionClear();
      completion(StatusResult<PowerStatus>::Failure(Error(StatusErrorCode::QueryFailed)));
      return {};
    }
    jint values[5]{};
    jni.env->GetIntArrayRegion(array, 0, 5, values);
    jni.env->DeleteLocalRef(array);

    if (values[0] != 0) {
      completion(StatusResult<PowerStatus>::Failure(Error(MapBridgeError(values[0]))));
      return {};
    }
    completion(StatusResult<PowerStatus>::Success(
        DecodePower(values[1], values[2], values[3], values[4])));
    return {};
  }

  StatusResult<StopOperation> StartPowerMonitor(PowerCallback receiver) override {
    ScopedJniEnv jni(vm_);
    if (!jni.env || !bridge_obj_ || !start_power_) {
      return StatusResult<StopOperation>::Failure(Error(StatusErrorCode::Unavailable));
    }
    {
      std::lock_guard lock(callback_mutex_);
      power_receiver_ = std::move(receiver);
    }
    const jint err = jni.env->CallIntMethod(bridge_obj_, start_power_);
    if (jni.env->ExceptionCheck()) {
      jni.env->ExceptionClear();
      std::lock_guard lock(callback_mutex_);
      power_receiver_ = {};
      return StatusResult<StopOperation>::Failure(Error(StatusErrorCode::SubscribeFailed));
    }
    if (err != 0) {
      std::lock_guard lock(callback_mutex_);
      power_receiver_ = {};
      return StatusResult<StopOperation>::Failure(Error(MapBridgeError(err)));
    }
    auto weak = weak_from_this();
    return StatusResult<StopOperation>::Success([weak] {
      if (auto self = weak.lock()) self->StopPowerMonitor();
    });
  }

  StopOperation SetKeepAwake(const KeepAwakeTarget& target,
                             std::function<void(StatusResult<void>)> completion) override {
    ScopedJniEnv jni(vm_);
    if (!jni.env || !bridge_obj_ || !set_keep_awake_) {
      completion(StatusResult<void>::Failure(Error(StatusErrorCode::Unavailable)));
      return {};
    }
    if (attach_context_) {
      if (UiWindow* window = huxerui::detail::CurrentUiWindow()) {
        try {
          const auto window_env = huxerui::android::GetPlatformEnv(*window);
          if (window_env.context) {
            jni.env->CallVoidMethod(bridge_obj_, attach_context_, window_env.context);
            jni.env->ExceptionClear();
          }
        } catch (...) {
        }
      }
    }
    jstring jreason = jni.env->NewStringUTF(target.reason.c_str());
    const jint err = jni.env->CallIntMethod(bridge_obj_, set_keep_awake_,
                                            static_cast<jboolean>(target.keep_system),
                                            static_cast<jboolean>(target.keep_display), jreason);
    if (jreason) jni.env->DeleteLocalRef(jreason);
    if (jni.env->ExceptionCheck()) {
      jni.env->ExceptionClear();
      completion(StatusResult<void>::Failure(Error(StatusErrorCode::AcquireFailed)));
      return {};
    }
    if (err != 0) {
      const auto code = MapBridgeError(err);
      if (code == StatusErrorCode::ConfigurationMissing) {
        completion(StatusResult<void>::Failure(
            Error(code, "Android host manifest is missing android.permission.WAKE_LOCK for KeepAwakeMode::System.")));
      } else {
        completion(StatusResult<void>::Failure(Error(code)));
      }
      return {};
    }
    completion(StatusResult<void>::Success());
    return {};
  }

  void ReleaseAllKeepAwake() noexcept override {
    ScopedJniEnv jni(vm_);
    if (jni.env && bridge_obj_ && release_all_keep_awake_) {
      jni.env->CallVoidMethod(bridge_obj_, release_all_keep_awake_);
      jni.env->ExceptionClear();
    }
  }

  void HandleNetworkUpdate(int error_code, int connectivity, int transport, int is_vpn, int is_metered,
                           int is_constrained) {
    NetworkCallback cb;
    {
      std::lock_guard lock(callback_mutex_);
      cb = network_receiver_;
    }
    if (!cb) return;
    if (error_code != 0) {
      cb(StatusResult<NetworkStatus>::Failure(Error(MapBridgeError(error_code))));
    } else {
      cb(StatusResult<NetworkStatus>::Success(
          DecodeNetwork(connectivity, transport, is_vpn, is_metered, is_constrained)));
    }
  }

  void HandlePowerUpdate(int error_code, int source, int battery_status, int battery_percent,
                         int is_power_saver) {
    PowerCallback cb;
    {
      std::lock_guard lock(callback_mutex_);
      cb = power_receiver_;
    }
    if (!cb) return;
    if (error_code != 0) {
      cb(StatusResult<PowerStatus>::Failure(Error(MapBridgeError(error_code))));
    } else {
      cb(StatusResult<PowerStatus>::Success(
          DecodePower(source, battery_status, battery_percent, is_power_saver)));
    }
  }

private:
  void StopNetworkMonitor() {
    {
      std::lock_guard lock(callback_mutex_);
      network_receiver_ = {};
    }
    ScopedJniEnv jni(vm_);
    if (jni.env && bridge_obj_ && stop_network_) {
      jni.env->CallVoidMethod(bridge_obj_, stop_network_);
      jni.env->ExceptionClear();
    }
  }

  void StopPowerMonitor() {
    {
      std::lock_guard lock(callback_mutex_);
      power_receiver_ = {};
    }
    ScopedJniEnv jni(vm_);
    if (jni.env && bridge_obj_ && stop_power_) {
      jni.env->CallVoidMethod(bridge_obj_, stop_power_);
      jni.env->ExceptionClear();
    }
  }

  JavaVM* vm_ = nullptr;
  jclass bridge_class_ = nullptr;
  jobject context_global_ = nullptr;
  jobject bridge_obj_ = nullptr;
  jmethodID ctor_ = nullptr;
  jmethodID attach_context_ = nullptr;
  jmethodID dispose_ = nullptr;
  jmethodID query_network_ = nullptr;
  jmethodID start_network_ = nullptr;
  jmethodID stop_network_ = nullptr;
  jmethodID query_power_ = nullptr;
  jmethodID start_power_ = nullptr;
  jmethodID stop_power_ = nullptr;
  jmethodID set_keep_awake_ = nullptr;
  jmethodID release_all_keep_awake_ = nullptr;

  std::uint64_t handle_ = 0;
  std::mutex callback_mutex_;
  NetworkCallback network_receiver_;
  PowerCallback power_receiver_;
};

std::shared_ptr<AndroidPlatformBackend> LookupBackend(jlong handle) {
  std::lock_guard lock(g_registry_mutex);
  const auto found = g_backends.find(static_cast<std::uint64_t>(handle));
  if (found == g_backends.end()) return nullptr;
  return found->second.lock();
}

} // namespace

std::shared_ptr<PlatformBackend> CreatePlatformBackend(Runtime& runtime) {
  const auto env = huxerui::android::GetPlatformEnv(runtime);
  jobject initial_context = env.context;
  if (UiWindow* window = huxerui::detail::CurrentUiWindow()) {
    try {
      const auto window_env = huxerui::android::GetPlatformEnv(*window);
      if (window_env.context) initial_context = window_env.context;
    } catch (...) {
    }
  }
  auto backend = std::make_shared<AndroidPlatformBackend>(env.jni, initial_context);
  backend->BindRegistry();
  return backend;
}

} // namespace huxerui::systemstatus::detail

extern "C" JNIEXPORT void JNICALL
Java_org_huxerui_lib_systemstatus_SystemStatusBridge_nativeOnNetworkChanged(
    JNIEnv*, jclass, jlong handle, jint error_code, jint connectivity, jint transport, jint is_vpn,
    jint is_metered, jint is_constrained) {
  if (auto backend = huxerui::systemstatus::detail::LookupBackend(handle)) {
    backend->HandleNetworkUpdate(error_code, connectivity, transport, is_vpn, is_metered, is_constrained);
  }
}

extern "C" JNIEXPORT void JNICALL
Java_org_huxerui_lib_systemstatus_SystemStatusBridge_nativeOnPowerChanged(
    JNIEnv*, jclass, jlong handle, jint error_code, jint source, jint battery_status, jint battery_percent,
    jint is_power_saver) {
  if (auto backend = huxerui::systemstatus::detail::LookupBackend(handle)) {
    backend->HandlePowerUpdate(error_code, source, battery_status, battery_percent, is_power_saver);
  }
}

#endif
