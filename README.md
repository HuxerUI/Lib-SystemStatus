# Lib-SystemStatus

Lib-SystemStatus is a lightweight, zero-third-party-dependency C++20 library for [HuxerUI](https://github.com/HuxerUI/HuxerUI) that provides cross-platform operating-system network connectivity monitoring, power/battery and power-saver status observation, and reference-counted RAII keep-awake locks across Windows, macOS, iOS and iPadOS, Android, Linux, and Web.

Link `HuxerUI::SystemStatus` and include [`<huxerui/systemstatus.h>`](include/huxerui/systemstatus.h), or use `import SystemStatus;` in an mcpp project. All public types live in `huxerui::systemstatus`.

## Integration

Use the [HuxerUI SDK](https://github.com/HuxerUI/HuxerUI) and its toolchain for your target platform. The CMake integration requires CMake 3.20 or newer and C++20. The mcpp package targets C++23.

### CMake

Add **one** `huxerui_use_library` declaration after creating your application target (`my_app`). Pass the repository HTTPS URL and exactly one revision selector (`TAG` or `COMMIT`).

#### Git tag

Set `LIB_SYSTEMSTATUS_TAG` to a published [Lib-SystemStatus Git tag](https://github.com/HuxerUI/Lib-SystemStatus/tags) (such as `v0.1.0`) at configure time via `-DLIB_SYSTEMSTATUS_TAG=...`.

```cmake
huxerui_use_library(my_app
    TARGET HuxerUI::SystemStatus
    URL "https://github.com/HuxerUI/Lib-SystemStatus.git"
    TAG "${LIB_SYSTEMSTATUS_TAG}"
)
```

#### Git commit

Pin the full 40-character hexadecimal SHA of a published commit via `-DLIB_SYSTEMSTATUS_COMMIT=...` for reproducible builds.

```cmake
huxerui_use_library(my_app
    TARGET HuxerUI::SystemStatus
    URL "https://github.com/HuxerUI/Lib-SystemStatus.git"
    COMMIT "${LIB_SYSTEMSTATUS_COMMIT}"
)
```

`huxerui_use_library` links the library privately by default; add `PUBLIC` if your application exposes `huxerui::systemstatus` types in its own public headers.

### mcpp

Declare `SystemStatus` in your application's `mcpp.toml` and import the module from C++23 sources:

```toml
[dependencies]
SystemStatus = { git = "https://github.com/HuxerUI/Lib-SystemStatus.git", tag = "v0.1.0" }
```

```cpp
import SystemStatus;
```

## Quick start

Register `huxerui::systemstatus::Install` once in `AppOptions::application_hooks`. Acquire the service handle with either `UseService<SystemStatus>()` or `UseSystemStatus()`. Subscriptions and `KeepAwakeGuard` handles clean up automatically on destruction or runtime shutdown.

```cpp
#include <huxerui/huxerui.h>
#include <huxerui/systemstatus.h>

#include <memory>
#include <string>

using namespace huxerui;
using namespace huxerui::systemstatus;

View App() {
  const auto status = UseSystemStatus();
  const auto tasks = UseApplicationTaskScope();
  const auto summary = UseState(std::string{"Checking system status..."});
  const auto wake_guard = UseState(std::make_shared<KeepAwakeGuard>());

  Lifecycle([status, summary] {
    auto net_sub = std::make_shared<Subscription>();
    auto admitted = status.SubscribeNetwork([summary](StatusResult<NetworkStatus> update) {
      if (!update.Succeeded()) {
        summary = update.Error().message;
        return;
      }
      summary = update->IsOnline()
          ? (update->is_metered.value_or(false) ? "Online (metered)" : "Online")
          : "Offline";
    });
    if (admitted.Succeeded()) {
      *net_sub = std::move(admitted).Value();
    }
    return [net_sub] { net_sub->Stop(); };
  });

  return Column {
    Text(summary),
    Button("Toggle Keep Display Awake").OnClick([status, tasks, wake_guard] {
      auto slot = wake_guard.Get();
      if (slot->IsActive()) {
        slot->Release();
        return;
      }
      tasks.Launch([status, slot]() -> Task<void> {
        auto acquired = co_await status.AcquireKeepAwakeAsync(
            KeepAwakeMode::Display, {.reason = "Active playback"});
        if (acquired.Succeeded()) {
          *slot = std::move(acquired).Value();
        }
      });
    }),
  }.With(Padding(16.0F), Spacing(12.0F));
}

const Application application{
    App,
    {.application_hooks = {huxerui::systemstatus::Install}},
};
```

## API and contracts

| Operation | Description |
| --- | --- |
| `GetCapabilities()` | Read-only snapshot of network, power, and keep-awake support on the current host without starting monitors, requesting permissions, or acquiring wake locks. |
| `QueryNetworkStatusAsync()` | Lazy, cancellable `Task` reading current OS network reachability, primary transport, VPN flag, metered status, and constrained/Low Data status. |
| `SubscribeNetwork(callback, options)` | Admits a move-only `Subscription` sharing one OS network monitor across subscribers and deduplicating identical snapshots. |
| `QueryPowerStatusAsync()` | Lazy, cancellable `Task` reading power source (`External` / `Battery`), `BatteryStatus`, integer `battery_percent` (`[0, 100]`), and OS power-saver mode. |
| `SubscribePower(callback, options)` | Admits a move-only `Subscription` sharing one OS power monitor across subscribers and stopping automatically when the final handle closes. |
| `AcquireKeepAwakeAsync(mode, options)` | Lazy, cancellable `Task` acquiring a move-only `KeepAwakeGuard` for `KeepAwakeMode::System` or `KeepAwakeMode::Display` with independent reference counting and automatic downgrade/release. |
| `IsKeepAwakeActive(mode)` | Reports whether at least one active lease currently satisfies `mode` on this service. |

### Ownership, threading, and boundaries

- **Reference-counted keep-awake**: Multiple features can hold independent `KeepAwakeGuard` instances simultaneously. Active `System` and `Display` counts are tracked separately: releasing all `Display` guards while a `System` guard remains active automatically downgrades the OS assertion to `System`, and releasing the final guard clears all assertions.
- **Cross-thread destruction and shutdown safety**: `KeepAwakeGuard::Release()`, `Subscription::Stop()`, and their destructors are `noexcept`, idempotent, and safe from any thread. Runtime shutdown releases all native locks and stops all OS monitors synchronously; process crashes are reclaimed automatically by the OS kernel or session manager.
- **No silent downgrade**: Unsupported capabilities fail explicitly (for example, `KeepAwakeMode::System` returns `StatusErrorCode::Unsupported` on iOS and Web; Android `KeepAwakeMode::System` without `WAKE_LOCK` returns `StatusErrorCode::ConfigurationMissing`).
- **Scope boundaries**:
  - Does not perform active HTTP/ICMP probing or Wi-Fi scanning/association (see `Lib-LocalNetwork`).
  - Does not read hardware motion/environment sensors (see `Lib-Sensors`).
  - Does not schedule background execution or foreground services (see HuxerUI Core `SystemTask`).

## Platform support

| Platform | Network connectivity | KeepAwake (`System` / `Display`) | Power & power-saver |
| --- | --- | --- | --- |
| **Windows** | `INetworkListManager` (+ Events), `INetworkCostManager`, `GetAdaptersAddresses` | Both via `PowerCreateRequest` / `PowerSetRequest` (dedicated-thread `SetThreadExecutionState` fallback) | `GetSystemPowerStatus` + `RegisterPowerSettingNotification` (Win10+ Battery Saver) |
| **macOS** (12+) | `Network.framework` `NWPathMonitor` (transport, VPN, metered, constrained) | Both via IOKit `IOPMAssertionCreateWithName` | IOKit `IOPSCopyPowerSourcesInfo` + `NSProcessInfo.lowPowerModeEnabled` |
| **iOS / iPadOS** (14+) | `Network.framework` `NWPathMonitor` (transport, VPN, metered, constrained) | `Display` via `UIApplication.idleTimerDisabled`; `System` returns `Unsupported` | `UIDevice` battery monitoring (ref-counted) + `NSProcessInfo.lowPowerModeEnabled` |
| **Android** (API 23+) | `ConnectivityManager` default network callback + `NetworkCapabilities` + `getRestrictBackgroundStatus` | `Display` via Activity `FLAG_KEEP_SCREEN_ON` (zero permissions); `System` via `PowerManager.PARTIAL_WAKE_LOCK` | `ACTION_BATTERY_CHANGED` + `PowerManager.isPowerSaveMode` |
| **Linux** | GIO `GNetworkMonitor` + `/proc/net/route` & `/sys/class/net` | Both via XDG `org.freedesktop.portal.Inhibit` with `org.freedesktop.ScreenSaver` fallback | UPower D-Bus (`DisplayDevice` + `PowerProfiles`) with `/sys/class/power_supply` fallback |
| **Web** (Emscripten) | `navigator.onLine` + `online`/`offline` + optional `navigator.connection` | `Display` via Screen Wake Lock API (`navigator.wakeLock`, auto-reacquired on visibility); `System` returns `Unsupported` | Optional `navigator.getBattery()` where supported by browser; power-saver omitted |

### Host package requirements

- **Android**: Declare `<uses-permission android:name="android.permission.ACCESS_NETWORK_STATE" />` for network queries and subscriptions. If your app uses `KeepAwakeMode::System`, also declare `<uses-permission android:name="android.permission.WAKE_LOCK" />` (the library manifest intentionally does not force-inject `WAKE_LOCK`; omitting it causes `KeepAwakeMode::System` to return `StatusErrorCode::ConfigurationMissing` while `KeepAwakeMode::Display` continues to work with zero permissions).
- **Windows / macOS / iOS**: No additional manifest entries or runtime permissions required. Windows 7 compatibility builds (`HUXERUI_WINDOWS_7_COMPAT`) omit Battery Saver reporting (`reports_power_saver = false`).
- **Linux**: Requires `gio-2.0` (`GLib`/`GDBus`) development packages (already used by HuxerUI Linux).
- **Web**: Screen Wake Lock requires a secure context (`https://` or `localhost`) and a visible document.

## Preview and tests

Run the [SystemStatus Preview](examples/preview) application on any platform supported by your installed HuxerUI SDK:

```sh
cd examples/preview
huxerui run windows --config debug
```

### Automated tests

Enable `HUXERUI_SYSTEMSTATUS_BUILD_TESTS=ON` from the library root to build and run the core contract suite together with the active platform's backend test suite:

```sh
cmake -S . -B build/tests -G Ninja \
    -DHUXERUI_HOME=/path/to/huxerui-sdk \
    -DHUXERUI_SYSTEMSTATUS_BUILD_TESTS=ON \
    -DCMAKE_BUILD_TYPE=Debug
cmake --build build/tests
ctest --test-dir build/tests --output-on-failure
```

Platform test coverage across all six targets:

- **Core contract** (`tests/systemstatus_contract.cpp`): Dual acquisition (`UseService<SystemStatus>()` & `UseSystemStatus()`), capability queries, one-shot queries, shared deduplicated subscriptions, `emit_initial`, keep-awake reference counting and `Display` -> `System` downgrade, cross-thread guard/subscription release, input validation, cancellation, and `Runtime` shutdown cleanup.
- **Windows** (`tests/systemstatus_windows_test.cpp`): Power/network mapping helpers plus live `INetworkListManager`, `GetSystemPowerStatus`, `RegisterPowerSettingNotification`, and `PowerCreateRequest` System/Display keep-awake tests.
- **macOS** (`tests/systemstatus_macos_test.mm`): Live `NWPathMonitor`, IOKit power sources, Low Power Mode, and `IOPMAssertion` System/Display tests.
- **iOS** (`tests/systemstatus_ios_test.mm`): Capabilities contract, `System` rejection (`Unsupported`), `idleTimerDisabled` Display lock, and Low Power Mode / battery monitoring tests.
- **Android** (`platform/android/src/test/java/org/huxerui/lib/systemstatus/SystemStatusBridgeTest.java` & `tests/systemstatus_android_test.cpp`): JVM JUnit tests for `SystemStatusBridge` network/battery classification (`./gradlew testDebugUnitTest` inside `platform/android`) and Android C++ contract tests.
- **Linux** (`tests/systemstatus_linux_test.cpp`): GIO connectivity mapping, `/proc/net/route` & `/sys/class/net` classification, UPower/sysfs/PowerProfiles parsing, XDG Portal inhibit flag calculation, and live GIO queries.
- **Web** (`tests/systemstatus_web_test.cpp` & `tests/run_web_tests.mjs`): Emscripten WebAssembly test suite exercising `systemstatus_web.cpp` under Node.js with mocked `navigator.onLine`, `navigator.connection`, `navigator.getBattery()`, `navigator.wakeLock`, and `visibilitychange` auto-reacquisition.

## License

Lib-SystemStatus is licensed under the [MIT License](LICENSE).
