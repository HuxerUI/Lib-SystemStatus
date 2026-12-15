#pragma once

/// @file
/// @brief Cross-platform network connectivity, power status, and RAII keep-awake locks for HuxerUI.
///
/// Include <huxerui/systemstatus.h> and link HuxerUI::SystemStatus, or use `import SystemStatus;` in an mcpp project.
/// Register Install() once in AppOptions::application_hooks before acquiring a service handle through
/// UseService<SystemStatus>() or UseSystemStatus().
///
/// Invoke service methods and await returned Tasks on the application thread outside composition. Subscriptions and
/// KeepAwakeGuard handles release their resources automatically on destruction and may be destroyed or released safely
/// from any thread, including after application shutdown. Installing the library never starts operating-system
/// monitors, requests runtime permissions, or acquires wake locks.

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include <huxerui/app.h>
#include <huxerui/data.h>
#include <huxerui/task.h>
#include <huxerui/window.h>

namespace huxerui::systemstatus {

/// Maximum UTF-8 byte length accepted for KeepAwakeOptions::reason.
inline constexpr std::size_t kMaxKeepAwakeReasonBytes = 256;

/// @brief Portable failure categories for capability queries, status lookups, subscriptions, and keep-awake locks.
///
/// Task cancellation suppresses result delivery under the HuxerUI TaskScope contract and does not produce a
/// StatusErrorCode. Platform failures are mapped to the most specific category available to the backend.
enum class StatusErrorCode {
  /// A callback, mode, option, or UTF-8 diagnostic string violated its contract.
  InvalidArgument,
  /// The owning HuxerUI application runtime has shut down.
  Closed,
  /// The target platform or active backend does not implement the requested capability or keep-awake mode.
  Unsupported,
  /// The backend supports the operation, but the current host session cannot satisfy it (for example an insecure Web
  /// context, a hidden browser document, an absent foreground Android Activity, or a missing Linux session bus).
  Unavailable,
  /// Access was denied by user policy, enterprise restriction, or browser Permissions-Policy.
  PermissionDenied,
  /// A required host package declaration is missing (for example Android ACCESS_NETWORK_STATE or WAKE_LOCK).
  ConfigurationMissing,
  /// Reading the current operating-system network or power snapshot failed.
  QueryFailed,
  /// Registering or maintaining an operating-system status monitor failed.
  SubscribeFailed,
  /// Acquiring or updating an operating-system keep-awake assertion failed.
  AcquireFailed,
};

/// @brief Operational failure carrying a portable category and diagnostic message.
struct StatusError {
  /// Portable category suitable for programmatic error handling and recovery logic.
  StatusErrorCode code = StatusErrorCode::QueryFailed;
  /// Human-readable diagnostic text for logs; wording may vary across platforms and releases.
  std::string message;

  bool operator==(const StatusError&) const = default;
};

/// @brief Owned result carrying either a success payload or a StatusError.
///
/// Follows the HuxerUI Result contract. Check Succeeded() before calling Value(), operator->(), or Error(); reading
/// the inactive branch throws std::logic_error. Move the result with std::move(result).Value() to transfer move-only
/// handles such as Subscription or KeepAwakeGuard. A canceled Task delivers no result.
/// @tparam T Owned success payload type, or void when success carries no payload.
template <class T> using StatusResult = Result<T, StatusError>;

/// @brief Snapshot of operating-system network connectivity observation support on the current host.
///
/// Obtain through SystemStatus::GetCapabilities(). Modifying a returned copy does not configure the service.
struct NetworkCapabilities {
  /// Whether SystemStatus::QueryNetworkStatusAsync() can read network reachability on this host.
  bool can_query = false;
  /// Whether SystemStatus::SubscribeNetwork() can observe live network transitions on this host.
  bool can_subscribe = false;
  /// Whether NetworkStatus::transport distinguishes link kinds such as Wi-Fi, cellular, and Ethernet.
  bool reports_transport = false;
  /// Whether NetworkStatus::is_metered reports metered or expensive links.
  bool reports_metered = false;
  /// Whether NetworkStatus::is_constrained reports Low Data Mode or background data restriction.
  bool reports_constrained = false;

  bool operator==(const NetworkCapabilities&) const = default;
};

/// @brief Snapshot of operating-system power source, battery, and power-saver observation support on the current host.
///
/// Obtain through SystemStatus::GetCapabilities(). Modifying a returned copy does not configure the service.
struct PowerCapabilities {
  /// Whether SystemStatus::QueryPowerStatusAsync() can read power status on this host.
  bool can_query = false;
  /// Whether SystemStatus::SubscribePower() can observe live power transitions on this host.
  bool can_subscribe = false;
  /// Whether PowerStatus::source distinguishes external power from battery power.
  bool reports_source = false;
  /// Whether PowerStatus::battery_status reports charging, discharging, full, or absent battery status.
  bool reports_battery_status = false;
  /// Whether PowerStatus::battery_percent reports integer charge percentage when a battery is present.
  bool reports_battery_percent = false;
  /// Whether PowerStatus::is_power_saver reports operating-system Low Power Mode or Battery Saver.
  bool reports_power_saver = false;

  bool operator==(const PowerCapabilities&) const = default;
};

/// @brief Snapshot of operating-system keep-awake support and lifecycle behavior on the current host.
///
/// Obtain through SystemStatus::GetCapabilities(). Modifying a returned copy does not configure the service.
struct KeepAwakeCapabilities {
  /// Whether KeepAwakeMode::System (prevent idle sleep while permitting the display to turn off) is supported.
  bool supports_system = false;
  /// Whether KeepAwakeMode::Display (prevent display dimming/off and idle sleep) is supported.
  bool supports_display = false;
  /// Whether display keep-awake applies only while the application or document is visible in the foreground.
  bool requires_foreground = false;
  /// Whether the platform automatically revokes display wake locks when hidden and relies on re-acquisition on return
  /// to visibility (true on Web).
  bool releases_on_background = false;

  bool operator==(const KeepAwakeCapabilities&) const = default;
};

/// @brief Combined read-only capability snapshot for network, power, and keep-awake operations.
///
/// Obtain through SystemStatus::GetCapabilities() without triggering permission prompts, starting monitors, or
/// acquiring wake locks.
struct SystemStatusCapabilities {
  /// Network connectivity and metadata reporting capabilities.
  NetworkCapabilities network;
  /// Power source, battery, and power-saver reporting capabilities.
  PowerCapabilities power;
  /// System and display keep-awake support and foreground constraints.
  KeepAwakeCapabilities keep_awake;

  bool operator==(const SystemStatusCapabilities&) const = default;
};

/// @brief High-level network reachability classification reported by the operating-system network stack.
///
/// Reflects local OS routing and connectivity metadata rather than performing active HTTP or ICMP probes.
enum class NetworkConnectivity {
  /// Reachability could not be determined by the platform.
  Unknown,
  /// No usable network route is currently available.
  Offline,
  /// A network interface is connected locally or behind a restricted portal without confirmed Internet reachability.
  LocalOnly,
  /// The operating system reports active Internet reachability.
  Online,
};

/// @brief Primary physical or logical network transport used by the active route.
enum class NetworkTransport {
  /// The platform did not disclose a specific transport type.
  Unknown,
  /// No active transport is connected.
  None,
  /// IEEE 802.11 Wi-Fi connection.
  Wifi,
  /// Cellular mobile data connection (3G, LTE, 5G).
  Cellular,
  /// Wired Ethernet connection.
  Ethernet,
  /// Another active transport not covered above (such as Bluetooth PAN or loopback).
  Other,
};

/// @brief Point-in-time snapshot of system network connectivity, transport, and cost constraints.
///
/// Optional flags are empty rather than guessed when a platform or browser does not disclose that attribute.
struct NetworkStatus {
  /// High-level reachability classification reported by the OS.
  NetworkConnectivity connectivity = NetworkConnectivity::Unknown;
  /// Primary underlying transport reported by the OS.
  NetworkTransport transport = NetworkTransport::Unknown;
  /// True when traffic routes through a VPN tunnel (orthogonal to transport), false when confirmed absent, or empty
  /// when undisclosed.
  std::optional<bool> is_vpn;
  /// True when the active route is metered or marked expensive by the OS, false when unmetered, or empty when
  /// undisclosed.
  std::optional<bool> is_metered;
  /// True when Low Data Mode, Data Saver, or background data restriction is enabled, false when unrestricted, or empty
  /// when undisclosed.
  std::optional<bool> is_constrained;
  /// Monotonic timestamp recorded when the backend observed this snapshot.
  std::chrono::steady_clock::time_point observed_at{};

  /// @brief Reports whether the operating system currently classifies the host as online.
  /// @return True when connectivity equals NetworkConnectivity::Online; false otherwise.
  bool IsOnline() const noexcept { return connectivity == NetworkConnectivity::Online; }

  bool operator==(const NetworkStatus&) const = default;
};

/// @brief Active power supply source of the host device.
enum class PowerSource {
  /// Power supply source could not be determined.
  Unknown,
  /// Connected to external power (AC adapter, USB charger, or wireless dock).
  External,
  /// Running on internal battery power.
  Battery,
};

/// @brief Current battery presence and charging lifecycle classification.
enum class BatteryStatus {
  /// Battery status could not be determined by the platform.
  Unknown,
  /// The host reports no internal battery (such as a desktop workstation).
  NoBattery,
  /// The battery is discharging while powering the device.
  Discharging,
  /// The battery is actively charging from an external source.
  Charging,
  /// The battery is charged to full capacity.
  Full,
  /// External power is connected, but charging is paused (for example due to charge-limit protection).
  NotCharging,
};

/// @brief Point-in-time snapshot of power source, battery charge, and operating-system power-saver mode.
///
/// Optional fields are empty when a battery is absent or the platform does not expose that metric.
struct PowerStatus {
  /// Active power supply source.
  PowerSource source = PowerSource::Unknown;
  /// Battery presence and charging classification.
  BatteryStatus battery_status = BatteryStatus::Unknown;
  /// Remaining battery charge as an integer percentage in [0, 100], or empty when absent or undisclosed.
  std::optional<int> battery_percent;
  /// True when operating-system Low Power Mode or Battery Saver is active, false when inactive, or empty when
  /// undisclosed.
  std::optional<bool> is_power_saver;
  /// Monotonic timestamp recorded when the backend observed this snapshot.
  std::chrono::steady_clock::time_point observed_at{};

  bool operator==(const PowerStatus&) const = default;
};

/// @brief Level of sleep prevention requested from the operating system.
enum class KeepAwakeMode {
  /// Prevents the system from entering idle sleep while allowing the display to dim or turn off.
  /// Suitable for downloads, backups, media transcoding, or background audio playback.
  System,
  /// Prevents the display from dimming or turning off and implicitly prevents idle system sleep.
  /// Suitable for video playback, turn-by-turn navigation, presentations, or document reading.
  Display,
};

/// @brief Configuration for one SystemStatus::AcquireKeepAwakeAsync() request.
///
/// Options are validated when the returned Task begins execution. Invalid UTF-8, embedded null characters, or a
/// reason exceeding kMaxKeepAwakeReasonBytes yield StatusErrorCode::InvalidArgument.
struct KeepAwakeOptions {
  /// Optional UTF-8 diagnostic reason passed to OS power-assertion APIs (such as Windows PowerCreateRequest, macOS
  /// IOPMAssertion, and Linux XDG Inhibit Portal). Empty uses a default library reason.
  std::string reason;
  /// Optional window handle used on platforms that associate display wake locks with a top-level window (such as
  /// Android Activities or Linux Wayland portals). When omitted, the backend applies the lock automatically to the
  /// active foreground window or application session.
  std::optional<WindowHandle> owner;

  bool operator==(const KeepAwakeOptions&) const = default;
};

/// @brief Options configuring delivery behavior for status subscriptions.
struct SubscribeOptions {
  /// When true, delivers an initial status snapshot asynchronously right after subscription admission so callers do
  /// not miss transitions between a manual query and subscription setup. When false, invokes the callback only on
  /// subsequent distinct changes.
  bool emit_initial = true;

  bool operator==(const SubscribeOptions&) const = default;
};

/// @brief Callback invoked on the application thread with each accepted NetworkStatus or one terminal StatusError.
using NetworkCallback = std::function<void(StatusResult<NetworkStatus>)>;

/// @brief Callback invoked on the application thread with each accepted PowerStatus or one terminal StatusError.
using PowerCallback = std::function<void(StatusResult<PowerStatus>)>;

namespace detail {
class Service;
struct GuardControl;
} // namespace detail

/// @brief Move-only RAII handle owning one reference-counted keep-awake lease.
///
/// Construct empty handles freely and store admitted guards returned by SystemStatus::AcquireKeepAwakeAsync().
/// Multiple guards may coexist across independent features; the service aggregates active System and Display counts
/// separately and releases or downgrades the underlying operating-system lock automatically as guards are released or
/// destroyed. Application runtime shutdown releases all active OS locks immediately and marks remaining guards
/// inactive. Calling Release() or destroying a guard is noexcept, idempotent, and safe from any thread.
///
/// @code{.cpp}
/// #include <huxerui/huxerui.h>
/// #include <huxerui/systemstatus.h>
///
/// using namespace huxerui;
/// using namespace huxerui::systemstatus;
///
/// Task<void> ExportVideoWithKeepAwake(std::shared_ptr<KeepAwakeGuard> slot) {
///   auto status = UseSystemStatus();
///   auto guard = co_await status.AcquireKeepAwakeAsync(
///       KeepAwakeMode::System, {.reason = "Exporting video"});
///   if (guard.Succeeded()) {
///     *slot = std::move(guard).Value();
///   }
/// }
/// @endcode
/// @see SystemStatus::AcquireKeepAwakeAsync(), KeepAwakeMode, KeepAwakeOptions
class KeepAwakeGuard final {
public:
  KeepAwakeGuard() = default;
  ~KeepAwakeGuard();
  KeepAwakeGuard(KeepAwakeGuard&& other) noexcept;
  KeepAwakeGuard& operator=(KeepAwakeGuard&& other) noexcept;
  KeepAwakeGuard(const KeepAwakeGuard&) = delete;
  KeepAwakeGuard& operator=(const KeepAwakeGuard&) = delete;

  /// @brief Reports whether this handle still holds an active keep-awake lease.
  /// @return True while this lease has neither been released nor retired by application shutdown; false otherwise.
  bool IsActive() const noexcept;

  explicit operator bool() const noexcept { return IsActive(); }

  /// @brief Returns the keep-awake mode requested when this lease was acquired.
  /// @return KeepAwakeMode::System or KeepAwakeMode::Display. Empty handles return KeepAwakeMode::System.
  KeepAwakeMode Mode() const noexcept { return mode_; }

  /// @brief Releases this lease immediately and reconciles the underlying operating-system wake lock.
  ///
  /// Idempotent and safe to call repeatedly, on an empty handle, from any thread, or after application shutdown.
  void Release() noexcept;

private:
  KeepAwakeGuard(std::weak_ptr<detail::Service> service, std::shared_ptr<detail::GuardControl> control,
                 KeepAwakeMode mode) noexcept;

  std::weak_ptr<detail::Service> service_;
  std::shared_ptr<detail::GuardControl> control_;
  KeepAwakeMode mode_ = KeepAwakeMode::System;

  friend class detail::Service;
};

/// @brief Move-only RAII handle owning one network or power status subscription.
///
/// Construct empty handles freely and assign admitted handles returned by SystemStatus::SubscribeNetwork() or
/// SystemStatus::SubscribePower(). Destruction, move assignment, or calling Stop() ends delivery immediately and
/// suppresses callbacks already queued for dispatch. Stopping or destroying a subscription is noexcept, idempotent,
/// and safe from any thread. A terminal error or application shutdown retires the subscription automatically.
/// @see SystemStatus::SubscribeNetwork(), SystemStatus::SubscribePower()
class Subscription final {
public:
  Subscription() = default;
  ~Subscription();
  Subscription(Subscription&& other) noexcept;
  Subscription& operator=(Subscription&& other) noexcept;
  Subscription(const Subscription&) = delete;
  Subscription& operator=(const Subscription&) = delete;

  /// @brief Reports whether this handle currently owns a live subscription.
  /// @return True while delivery has not been stopped, terminated by an error, or retired by shutdown.
  bool IsActive() const noexcept;

  explicit operator bool() const noexcept { return IsActive(); }

  /// @brief Stops delivery immediately and releases this subscription's claim on the shared OS monitor.
  ///
  /// Safe to call repeatedly, on an empty handle, from inside the subscription's own callback, or from any thread.
  void Stop() noexcept;

private:
  Subscription(std::weak_ptr<detail::Service> service, std::shared_ptr<detail::GuardControl> control) noexcept;

  std::weak_ptr<detail::Service> service_;
  std::shared_ptr<detail::GuardControl> control_;

  friend class detail::Service;
};

/// @brief Lightweight application-thread handle to the installed system status and keep-awake service.
///
/// Acquire either through `UseService<SystemStatus>()` or `UseSystemStatus()` after registering Install() once in
/// AppOptions::application_hooks. Handles reference the application service weakly; retaining a handle does not extend
/// service lifetime past Runtime shutdown, after which queries and acquisitions fail with StatusErrorCode::Closed.
///
/// @code{.cpp}
/// #include <huxerui/huxerui.h>
/// #include <huxerui/systemstatus.h>
///
/// using namespace huxerui;
/// using namespace huxerui::systemstatus;
///
/// View App() {
///   const auto status = UseService<SystemStatus>();
///   const auto label = UseState(std::string{"Checking network..."});
///
///   Lifecycle([status, label] {
///     auto sub = std::make_shared<Subscription>();
///     auto admitted = status->SubscribeNetwork([label](StatusResult<NetworkStatus> update) {
///       if (!update.Succeeded()) {
///         label = update.Error().message;
///         return;
///       }
///       label = update->IsOnline() ? "Online" : "Offline";
///     });
///     if (admitted.Succeeded()) {
///       *sub = std::move(admitted).Value();
///     }
///     return [sub] { sub->Stop(); };
///   });
///
///   return Text(label);
/// }
///
/// const Application application{
///     App,
///     {.application_hooks = {huxerui::systemstatus::Install}},
/// };
/// @endcode
/// @see Install(), UseSystemStatus(), KeepAwakeGuard, Subscription
class SystemStatus final {
public:
  /// @brief Queries platform capabilities for network, power, and keep-awake operations.
  ///
  /// Never prompts for permissions, starts system monitors, or acquires wake locks. Unsupported platforms and
  /// unavailable features are represented by false flags inside a successful SystemStatusCapabilities snapshot.
  /// @return StatusResult containing SystemStatusCapabilities on success, or StatusError (Closed or QueryFailed).
  /// @pre Call on the application thread outside composition.
  /// @throws std::logic_error If called off the application thread.
  StatusResult<SystemStatusCapabilities> GetCapabilities() const;

  /// @brief Reads a one-shot snapshot of current operating-system network connectivity and transport metadata.
  ///
  /// The returned Task is lazy and starts querying when awaited. When a shared network monitor is already active with
  /// a fresh snapshot, the backend may fulfill the query promptly without opening a redundant OS monitor.
  /// @return Lazy Task yielding NetworkStatus on success, or StatusError (such as Closed, Unsupported, Unavailable,
  /// ConfigurationMissing, or QueryFailed). Canceling the Task cancels native work where supported and suppresses
  /// result delivery.
  /// @pre Create and await the Task on the application thread outside composition.
  /// @throws std::logic_error If executed off the application thread.
  Task<StatusResult<NetworkStatus>> QueryNetworkStatusAsync() const;

  /// @brief Admits a live subscription to operating-system network connectivity changes.
  ///
  /// Uses a two-stage error boundary:
  /// - Synchronous failures report admission errors: InvalidArgument (empty callback), Closed, Unsupported, or
  ///   ConfigurationMissing.
  /// - Runtime monitor failures are delivered once asynchronously through on_change and retire the subscription.
  ///
  /// Multiple concurrent subscriptions share a single underlying OS monitor and deduplicate identical snapshots
  /// (ignoring observed_at). Releasing the last Subscription stops the native monitor immediately.
  /// @param on_change Non-empty callback invoked on the application thread for each update or one terminal error.
  /// @param options Delivery options controlling whether an initial snapshot is emitted after admission.
  /// @return StatusResult owning a live Subscription on admission, or a synchronous admission StatusError.
  /// @pre Call on the application thread outside composition.
  /// @throws std::logic_error If called off the application thread.
  StatusResult<Subscription> SubscribeNetwork(NetworkCallback on_change, SubscribeOptions options = {}) const;

  /// @brief Reads a one-shot snapshot of power source, battery percentage, charging status, and power-saver mode.
  ///
  /// The returned Task is lazy and starts querying when awaited. On platforms without battery hardware (such as
  /// desktop machines), succeeds with PowerSource::External, BatteryStatus::NoBattery, and empty battery_percent.
  /// @return Lazy Task yielding PowerStatus on success, or StatusError (such as Closed, Unsupported, Unavailable, or
  /// QueryFailed). Canceling the Task suppresses result delivery.
  /// @pre Create and await the Task on the application thread outside composition.
  /// @throws std::logic_error If executed off the application thread.
  Task<StatusResult<PowerStatus>> QueryPowerStatusAsync() const;

  /// @brief Admits a live subscription to operating-system power, battery, and power-saver transitions.
  ///
  /// Shares a single underlying OS monitor across concurrent subscribers, deduplicates identical snapshots (ignoring
  /// observed_at), and stops monitoring as soon as the final Subscription is stopped or destroyed.
  /// @param on_change Non-empty callback invoked on the application thread for each update or one terminal error.
  /// @param options Delivery options controlling whether an initial snapshot is emitted after admission.
  /// @return StatusResult owning a live Subscription on admission, or a synchronous admission StatusError.
  /// @pre Call on the application thread outside composition.
  /// @throws std::logic_error If called off the application thread.
  StatusResult<Subscription> SubscribePower(PowerCallback on_change, SubscribeOptions options = {}) const;

  /// @brief Acquires a reference-counted RAII keep-awake lease for the requested mode.
  ///
  /// The returned Task is lazy and starts acquisition when awaited. Unsupported modes fail strictly without silent
  /// downgrade or upgrade (for example KeepAwakeMode::System returns StatusErrorCode::Unsupported on iOS and Web, and
  /// StatusErrorCode::ConfigurationMissing on Android if the host did not declare android.permission.WAKE_LOCK).
  /// Canceling the Task while acquisition is pending suppresses delivery and reconciles native locks so no assertion
  /// leaks.
  /// @param mode KeepAwakeMode::System to prevent idle sleep only, or KeepAwakeMode::Display to keep the screen on.
  /// @param options Optional diagnostic reason and window owner hint.
  /// @return Lazy Task yielding an owning KeepAwakeGuard on success, or StatusError (such as InvalidArgument, Closed,
  /// Unsupported, Unavailable, PermissionDenied, ConfigurationMissing, or AcquireFailed).
  /// @pre Create and await the Task on the application thread outside composition.
  /// @throws std::logic_error If executed off the application thread.
  Task<StatusResult<KeepAwakeGuard>> AcquireKeepAwakeAsync(KeepAwakeMode mode,
                                                           KeepAwakeOptions options = {}) const;

  /// @brief Reports whether this service currently holds at least one active keep-awake lease covering mode.
  ///
  /// Because KeepAwakeMode::Display implicitly prevents idle system sleep, an active Display lease causes both
  /// IsKeepAwakeActive(KeepAwakeMode::Display) and IsKeepAwakeActive(KeepAwakeMode::System) to return true.
  /// @param mode Keep-awake mode to inspect.
  /// @return True if an active lease satisfies mode on this live service; false if none is active or after shutdown.
  /// @pre Call on the application thread outside composition.
  /// @throws std::logic_error If called off the application thread.
  bool IsKeepAwakeActive(KeepAwakeMode mode) const;

private:
  explicit SystemStatus(std::weak_ptr<detail::Service> service) noexcept : service_(std::move(service)) {}

  std::weak_ptr<detail::Service> service_;

  friend SystemStatus UseSystemStatus();
  friend void Install(ApplicationContext& context);
  friend class detail::Service;
};

/// @brief Retrieves a lightweight value handle to the current application's installed SystemStatus service.
///
/// Equivalent to dereferencing `UseService<SystemStatus>()`. Callable during composition or from application-thread
/// handlers; methods on the returned handle must still be invoked on the application thread outside composition.
/// @return A SystemStatus handle bound weakly to the active Runtime's service.
/// @pre Install() must have been registered in AppOptions::application_hooks for the active application.
/// @throws std::logic_error If Install() was not registered or no active application context exists.
/// @see Install(), SystemStatus
SystemStatus UseSystemStatus();

/// @brief Installs the SystemStatus application service and registers the current platform's backend factory.
///
/// Publishes SystemStatus for both `UseService<SystemStatus>()` and `UseSystemStatus()`. Platform monitors and wake
/// lock handles are created lazily on first use and released automatically when the Runtime shuts down.
/// @param context Borrowed application installation context; not retained after this function returns.
/// @pre Register once in AppOptions::application_hooks before acquiring the service.
/// @code{.cpp}
/// const huxerui::Application application{
///     App,
///     {.application_hooks = {huxerui::systemstatus::Install}},
/// };
/// @endcode
/// @see UseSystemStatus(), SystemStatus
void Install(ApplicationContext& context);

} // namespace huxerui::systemstatus
