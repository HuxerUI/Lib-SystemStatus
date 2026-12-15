package org.huxerui.lib.systemstatus;

import android.Manifest;
import android.app.Activity;
import android.app.Application;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.ContextWrapper;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.net.ConnectivityManager;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.os.BatteryManager;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.PowerManager;
import android.view.Window;
import android.view.WindowManager;

import java.lang.ref.WeakReference;

public final class SystemStatusBridge {
  public static final int CONNECTIVITY_UNKNOWN = 0;
  public static final int CONNECTIVITY_OFFLINE = 1;
  public static final int CONNECTIVITY_LOCAL_ONLY = 2;
  public static final int CONNECTIVITY_ONLINE = 3;

  public static final int TRANSPORT_UNKNOWN = 0;
  public static final int TRANSPORT_NONE = 1;
  public static final int TRANSPORT_WIFI = 2;
  public static final int TRANSPORT_CELLULAR = 3;
  public static final int TRANSPORT_ETHERNET = 4;
  public static final int TRANSPORT_OTHER = 5;

  public static final int POWER_SOURCE_UNKNOWN = 0;
  public static final int POWER_SOURCE_EXTERNAL = 1;
  public static final int POWER_SOURCE_BATTERY = 2;

  public static final int BATTERY_STATUS_UNKNOWN = 0;
  public static final int BATTERY_STATUS_NO_BATTERY = 1;
  public static final int BATTERY_STATUS_DISCHARGING = 2;
  public static final int BATTERY_STATUS_CHARGING = 3;
  public static final int BATTERY_STATUS_FULL = 4;
  public static final int BATTERY_STATUS_NOT_CHARGING = 5;

  public static final int TRI_UNKNOWN = -1;
  public static final int TRI_FALSE = 0;
  public static final int TRI_TRUE = 1;

  public static final int ERROR_NONE = 0;
  public static final int ERROR_UNSUPPORTED = 1;
  public static final int ERROR_UNAVAILABLE = 2;
  public static final int ERROR_PERMISSION_DENIED = 3;
  public static final int ERROR_CONFIGURATION_MISSING = 4;
  public static final int ERROR_QUERY_FAILED = 5;
  public static final int ERROR_SUBSCRIBE_FAILED = 6;
  public static final int ERROR_ACQUIRE_FAILED = 7;

  public static final class NetworkSnapshot {
    public final int errorCode;
    public final int connectivity;
    public final int transport;
    public final int isVpn;
    public final int isMetered;
    public final int isConstrained;

    public NetworkSnapshot(
        int errorCode,
        int connectivity,
        int transport,
        int isVpn,
        int isMetered,
        int isConstrained) {
      this.errorCode = errorCode;
      this.connectivity = connectivity;
      this.transport = transport;
      this.isVpn = isVpn;
      this.isMetered = isMetered;
      this.isConstrained = isConstrained;
    }
  }

  public static final class PowerSnapshot {
    public final int errorCode;
    public final int source;
    public final int batteryStatus;
    public final int batteryPercent;
    public final int isPowerSaver;

    public PowerSnapshot(
        int errorCode, int source, int batteryStatus, int batteryPercent, int isPowerSaver) {
      this.errorCode = errorCode;
      this.source = source;
      this.batteryStatus = batteryStatus;
      this.batteryPercent = batteryPercent;
      this.isPowerSaver = isPowerSaver;
    }
  }

  private final Context appContext;
  private final Handler mainHandler;
  private final Object lock = new Object();

  private long nativeHandle;
  private boolean disposed;

  private ConnectivityManager.NetworkCallback networkCallback;
  private BroadcastReceiver powerReceiver;

  private Application.ActivityLifecycleCallbacks activityCallbacks;
  private WeakReference<Activity> currentActivity = new WeakReference<>(null);
  private boolean keepDisplayDesired;
  private boolean keepSystemDesired;
  private PowerManager.WakeLock partialWakeLock;

  public SystemStatusBridge(Context context, long nativeHandle) {
    this.appContext = context.getApplicationContext() != null ? context.getApplicationContext() : context;
    this.mainHandler = new Handler(Looper.getMainLooper());
    this.nativeHandle = nativeHandle;
    attachContext(context);
    registerActivityTracker();
  }

  public void attachContext(Context context) {
    Activity activity = activityFor(context);
    if (activity != null) {
      synchronized (lock) {
        currentActivity = new WeakReference<>(activity);
      }
    }
  }

  private static Activity activityFor(Context context) {
    Context current = context;
    while (current instanceof ContextWrapper) {
      if (current instanceof Activity) {
        return (Activity) current;
      }
      current = ((ContextWrapper) current).getBaseContext();
    }
    return null;
  }

  public void dispose() {
    synchronized (lock) {
      if (disposed) return;
      disposed = true;
      nativeHandle = 0;
    }
    stopNetworkMonitor();
    stopPowerMonitor();
    releaseAllKeepAwake();
    unregisterActivityTracker();
  }

  public boolean hasAccessNetworkStatePermission() {
    return appContext.checkSelfPermission(Manifest.permission.ACCESS_NETWORK_STATE)
        == PackageManager.PERMISSION_GRANTED;
  }

  public boolean hasWakeLockPermission() {
    return appContext.checkSelfPermission(Manifest.permission.WAKE_LOCK)
        == PackageManager.PERMISSION_GRANTED;
  }

  public int[] queryNetworkSnapshot() {
    NetworkSnapshot snap = readNetworkSnapshot();
    return new int[] {
        snap.errorCode,
        snap.connectivity,
        snap.transport,
        snap.isVpn,
        snap.isMetered,
        snap.isConstrained
    };
  }

  public int startNetworkMonitor() {
    if (!hasAccessNetworkStatePermission()) {
      return ERROR_CONFIGURATION_MISSING;
    }
    ConnectivityManager cm =
        (ConnectivityManager) appContext.getSystemService(Context.CONNECTIVITY_SERVICE);
    if (cm == null) {
      return ERROR_UNAVAILABLE;
    }
    synchronized (lock) {
      if (disposed) return ERROR_UNAVAILABLE;
      if (networkCallback != null) return ERROR_NONE;
      ConnectivityManager.NetworkCallback callback =
          new ConnectivityManager.NetworkCallback() {
            @Override
            public void onAvailable(Network network) {
              emitNetworkSnapshot();
            }

            @Override
            public void onLost(Network network) {
              emitNetworkSnapshot();
            }

            @Override
            public void onCapabilitiesChanged(Network network, NetworkCapabilities caps) {
              emitNetworkSnapshot();
            }
          };
      try {
        cm.registerDefaultNetworkCallback(callback);
        networkCallback = callback;
      } catch (SecurityException e) {
        return ERROR_CONFIGURATION_MISSING;
      } catch (RuntimeException e) {
        return ERROR_SUBSCRIBE_FAILED;
      }
    }
    emitNetworkSnapshot();
    return ERROR_NONE;
  }

  public void stopNetworkMonitor() {
    ConnectivityManager.NetworkCallback callback;
    synchronized (lock) {
      callback = networkCallback;
      networkCallback = null;
    }
    if (callback != null) {
      ConnectivityManager cm =
          (ConnectivityManager) appContext.getSystemService(Context.CONNECTIVITY_SERVICE);
      if (cm != null) {
        try {
          cm.unregisterNetworkCallback(callback);
        } catch (RuntimeException ignored) {
        }
      }
    }
  }

  public int[] queryPowerSnapshot() {
    PowerSnapshot snap = readPowerSnapshot();
    return new int[] {
        snap.errorCode,
        snap.source,
        snap.batteryStatus,
        snap.batteryPercent,
        snap.isPowerSaver
    };
  }

  public int startPowerMonitor() {
    synchronized (lock) {
      if (disposed) return ERROR_UNAVAILABLE;
      if (powerReceiver != null) return ERROR_NONE;
      BroadcastReceiver receiver =
          new BroadcastReceiver() {
            @Override
            public void onReceive(Context context, Intent intent) {
              emitPowerSnapshot(intent);
            }
          };
      IntentFilter filter = new IntentFilter();
      filter.addAction(Intent.ACTION_BATTERY_CHANGED);
      filter.addAction(PowerManager.ACTION_POWER_SAVE_MODE_CHANGED);
      try {
        if (Build.VERSION.SDK_INT >= 33) {
          appContext.registerReceiver(receiver, filter, Context.RECEIVER_NOT_EXPORTED);
        } else {
          appContext.registerReceiver(receiver, filter);
        }
        powerReceiver = receiver;
      } catch (RuntimeException e) {
        return ERROR_SUBSCRIBE_FAILED;
      }
    }
    emitPowerSnapshot(null);
    return ERROR_NONE;
  }

  public void stopPowerMonitor() {
    BroadcastReceiver receiver;
    synchronized (lock) {
      receiver = powerReceiver;
      powerReceiver = null;
    }
    if (receiver != null) {
      try {
        appContext.unregisterReceiver(receiver);
      } catch (RuntimeException ignored) {
      }
    }
  }

  public int setKeepAwake(boolean keepSystem, boolean keepDisplay, String reason) {
    if (keepSystem && !hasWakeLockPermission()) {
      return ERROR_CONFIGURATION_MISSING;
    }

    synchronized (lock) {
      if (disposed) return ERROR_UNAVAILABLE;

      if (keepSystem != keepSystemDesired) {
        if (keepSystem) {
          PowerManager pm = (PowerManager) appContext.getSystemService(Context.POWER_SERVICE);
          if (pm == null) return ERROR_UNAVAILABLE;
          try {
            if (partialWakeLock == null) {
              String tag = "HuxerUI:SystemStatus";
              partialWakeLock = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, tag);
              partialWakeLock.setReferenceCounted(false);
            }
            if (!partialWakeLock.isHeld()) {
              partialWakeLock.acquire();
            }
          } catch (SecurityException e) {
            return ERROR_CONFIGURATION_MISSING;
          } catch (RuntimeException e) {
            return ERROR_ACQUIRE_FAILED;
          }
        } else if (partialWakeLock != null && partialWakeLock.isHeld()) {
          try {
            partialWakeLock.release();
          } catch (RuntimeException ignored) {
          }
        }
        keepSystemDesired = keepSystem;
      }

      keepDisplayDesired = keepDisplay;
    }

    applyDisplayFlagOnMainThread(keepDisplay);
    return ERROR_NONE;
  }

  public void releaseAllKeepAwake() {
    PowerManager.WakeLock wakeLock;
    synchronized (lock) {
      keepSystemDesired = false;
      keepDisplayDesired = false;
      wakeLock = partialWakeLock;
      partialWakeLock = null;
    }
    if (wakeLock != null && wakeLock.isHeld()) {
      try {
        wakeLock.release();
      } catch (RuntimeException ignored) {
      }
    }
    applyDisplayFlagOnMainThread(false);
  }

  public static NetworkSnapshot classifyNetworkFields(
      boolean hasActiveNetwork,
      boolean hasInternet,
      boolean hasValidated,
      boolean hasWifi,
      boolean hasCellular,
      boolean hasEthernet,
      boolean hasVpn,
      boolean hasNotMetered,
      boolean backgroundRestricted) {
    if (!hasActiveNetwork) {
      return new NetworkSnapshot(
          ERROR_NONE,
          CONNECTIVITY_OFFLINE,
          TRANSPORT_NONE,
          TRI_FALSE,
          TRI_FALSE,
          backgroundRestricted ? TRI_TRUE : TRI_FALSE);
    }

    int connectivity;
    if (hasInternet && hasValidated) {
      connectivity = CONNECTIVITY_ONLINE;
    } else if (hasInternet) {
      connectivity = CONNECTIVITY_LOCAL_ONLY;
    } else {
      connectivity = CONNECTIVITY_LOCAL_ONLY;
    }

    int transport;
    if (hasEthernet) {
      transport = TRANSPORT_ETHERNET;
    } else if (hasWifi) {
      transport = TRANSPORT_WIFI;
    } else if (hasCellular) {
      transport = TRANSPORT_CELLULAR;
    } else {
      transport = TRANSPORT_OTHER;
    }

    return new NetworkSnapshot(
        ERROR_NONE,
        connectivity,
        transport,
        hasVpn ? TRI_TRUE : TRI_FALSE,
        hasNotMetered ? TRI_FALSE : TRI_TRUE,
        backgroundRestricted ? TRI_TRUE : TRI_FALSE);
  }

  public static PowerSnapshot classifyBatteryFields(
      boolean present,
      int plugged,
      int status,
      int level,
      int scale,
      boolean powerSaver) {
    int source;
    if (plugged != 0) {
      source = POWER_SOURCE_EXTERNAL;
    } else if (present) {
      source = POWER_SOURCE_BATTERY;
    } else {
      source = POWER_SOURCE_UNKNOWN;
    }

    int batteryStatus;
    if (!present) {
      batteryStatus = BATTERY_STATUS_NO_BATTERY;
    } else if (status == BatteryManager.BATTERY_STATUS_CHARGING) {
      batteryStatus = BATTERY_STATUS_CHARGING;
    } else if (status == BatteryManager.BATTERY_STATUS_FULL) {
      batteryStatus = BATTERY_STATUS_FULL;
    } else if (status == BatteryManager.BATTERY_STATUS_DISCHARGING) {
      batteryStatus = BATTERY_STATUS_DISCHARGING;
    } else if (status == BatteryManager.BATTERY_STATUS_NOT_CHARGING) {
      batteryStatus = BATTERY_STATUS_NOT_CHARGING;
    } else {
      batteryStatus = BATTERY_STATUS_UNKNOWN;
    }

    int percent = -1;
    if (present && level >= 0 && scale > 0) {
      percent = Math.round((level * 100.0f) / scale);
      if (percent < 0) percent = 0;
      if (percent > 100) percent = 100;
    }

    return new PowerSnapshot(
        ERROR_NONE,
        source,
        batteryStatus,
        percent,
        powerSaver ? TRI_TRUE : TRI_FALSE);
  }

  private NetworkSnapshot readNetworkSnapshot() {
    if (!hasAccessNetworkStatePermission()) {
      return new NetworkSnapshot(
          ERROR_CONFIGURATION_MISSING,
          CONNECTIVITY_UNKNOWN,
          TRANSPORT_UNKNOWN,
          TRI_UNKNOWN,
          TRI_UNKNOWN,
          TRI_UNKNOWN);
    }
    ConnectivityManager cm =
        (ConnectivityManager) appContext.getSystemService(Context.CONNECTIVITY_SERVICE);
    if (cm == null) {
      return new NetworkSnapshot(
          ERROR_UNAVAILABLE,
          CONNECTIVITY_UNKNOWN,
          TRANSPORT_UNKNOWN,
          TRI_UNKNOWN,
          TRI_UNKNOWN,
          TRI_UNKNOWN);
    }

    boolean restricted = false;
    if (Build.VERSION.SDK_INT >= 24) {
      try {
        restricted =
            cm.getRestrictBackgroundStatus()
                == ConnectivityManager.RESTRICT_BACKGROUND_STATUS_ENABLED;
      } catch (RuntimeException ignored) {
      }
    }

    Network active = cm.getActiveNetwork();
    NetworkCapabilities caps = active != null ? cm.getNetworkCapabilities(active) : null;
    if (caps == null) {
      return classifyNetworkFields(false, false, false, false, false, false, false, true, restricted);
    }

    return classifyNetworkFields(
        true,
        caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET),
        caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED),
        caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI),
        caps.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR),
        caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET),
        caps.hasTransport(NetworkCapabilities.TRANSPORT_VPN),
        caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_METERED),
        restricted);
  }

  private PowerSnapshot readPowerSnapshot() {
    Intent batteryIntent = null;
    try {
      batteryIntent = appContext.registerReceiver(null, new IntentFilter(Intent.ACTION_BATTERY_CHANGED));
    } catch (RuntimeException ignored) {
    }
    return readPowerSnapshotFromIntent(batteryIntent);
  }

  private PowerSnapshot readPowerSnapshotFromIntent(Intent batteryIntent) {
    boolean powerSaver = false;
    PowerManager pm = (PowerManager) appContext.getSystemService(Context.POWER_SERVICE);
    if (pm != null) {
      powerSaver = pm.isPowerSaveMode();
    }

    if (batteryIntent == null) {
      return new PowerSnapshot(
          ERROR_NONE,
          POWER_SOURCE_UNKNOWN,
          BATTERY_STATUS_UNKNOWN,
          -1,
          powerSaver ? TRI_TRUE : TRI_FALSE);
    }

    boolean present = batteryIntent.getBooleanExtra(BatteryManager.EXTRA_PRESENT, true);
    int plugged = batteryIntent.getIntExtra(BatteryManager.EXTRA_PLUGGED, 0);
    int status = batteryIntent.getIntExtra(BatteryManager.EXTRA_STATUS, BatteryManager.BATTERY_STATUS_UNKNOWN);
    int level = batteryIntent.getIntExtra(BatteryManager.EXTRA_LEVEL, -1);
    int scale = batteryIntent.getIntExtra(BatteryManager.EXTRA_SCALE, -1);
    return classifyBatteryFields(present, plugged, status, level, scale, powerSaver);
  }

  private void emitNetworkSnapshot() {
    long handle;
    synchronized (lock) {
      if (disposed || nativeHandle == 0) return;
      handle = nativeHandle;
    }
    NetworkSnapshot snap = readNetworkSnapshot();
    nativeOnNetworkChanged(
        handle,
        snap.errorCode,
        snap.connectivity,
        snap.transport,
        snap.isVpn,
        snap.isMetered,
        snap.isConstrained);
  }

  private void emitPowerSnapshot(Intent receivedIntent) {
    long handle;
    synchronized (lock) {
      if (disposed || nativeHandle == 0) return;
      handle = nativeHandle;
    }
    PowerSnapshot snap =
        (receivedIntent != null && Intent.ACTION_BATTERY_CHANGED.equals(receivedIntent.getAction()))
            ? readPowerSnapshotFromIntent(receivedIntent)
            : readPowerSnapshot();
    nativeOnPowerChanged(
        handle,
        snap.errorCode,
        snap.source,
        snap.batteryStatus,
        snap.batteryPercent,
        snap.isPowerSaver);
  }

  private void applyDisplayFlagOnMainThread(final boolean keepDisplay) {
    Runnable task =
        new Runnable() {
          @Override
          public void run() {
            Activity activity;
            synchronized (lock) {
              activity = currentActivity.get();
            }
            if (activity == null || activity.isFinishing() || activity.isDestroyed()) return;
            Window window = activity.getWindow();
            if (window == null) return;
            if (keepDisplay) {
              window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
            } else {
              window.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
            }
          }
        };
    if (Looper.myLooper() == Looper.getMainLooper()) {
      task.run();
    } else {
      mainHandler.post(task);
    }
  }

  private void registerActivityTracker() {
    if (!(appContext instanceof Application)) return;
    Application application = (Application) appContext;
    activityCallbacks =
        new Application.ActivityLifecycleCallbacks() {
          @Override
          public void onActivityCreated(Activity activity, Bundle savedInstanceState) {}

          @Override
          public void onActivityStarted(Activity activity) {
            boolean keepDisplay;
            synchronized (lock) {
              currentActivity = new WeakReference<>(activity);
              keepDisplay = keepDisplayDesired;
            }
            if (keepDisplay) applyDisplayFlagOnMainThread(true);
          }

          @Override
          public void onActivityResumed(Activity activity) {
            boolean keepDisplay;
            synchronized (lock) {
              currentActivity = new WeakReference<>(activity);
              keepDisplay = keepDisplayDesired;
            }
            if (keepDisplay) applyDisplayFlagOnMainThread(true);
          }

          @Override
          public void onActivityPaused(Activity activity) {}

          @Override
          public void onActivityStopped(Activity activity) {}

          @Override
          public void onActivitySaveInstanceState(Activity activity, Bundle outState) {}

          @Override
          public void onActivityDestroyed(Activity activity) {
            synchronized (lock) {
              if (currentActivity.get() == activity) {
                currentActivity = new WeakReference<>(null);
              }
            }
          }
        };
    application.registerActivityLifecycleCallbacks(activityCallbacks);
  }

  private void unregisterActivityTracker() {
    if (activityCallbacks != null && appContext instanceof Application) {
      ((Application) appContext).unregisterActivityLifecycleCallbacks(activityCallbacks);
      activityCallbacks = null;
    }
  }

  private static native void nativeOnNetworkChanged(
      long handle,
      int errorCode,
      int connectivity,
      int transport,
      int isVpn,
      int isMetered,
      int isConstrained);

  private static native void nativeOnPowerChanged(
      long handle,
      int errorCode,
      int source,
      int batteryStatus,
      int batteryPercent,
      int isPowerSaver);
}
