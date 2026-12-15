package org.huxerui.lib.systemstatus;

import static org.junit.Assert.assertEquals;

import android.os.BatteryManager;
import org.junit.Test;

public class SystemStatusBridgeTest {
  @Test
  public void classifyOfflineNetwork() {
    SystemStatusBridge.NetworkSnapshot snap =
        SystemStatusBridge.classifyNetworkFields(
            false, false, false, false, false, false, false, true, false);
    assertEquals(SystemStatusBridge.ERROR_NONE, snap.errorCode);
    assertEquals(SystemStatusBridge.CONNECTIVITY_OFFLINE, snap.connectivity);
    assertEquals(SystemStatusBridge.TRANSPORT_NONE, snap.transport);
    assertEquals(SystemStatusBridge.TRI_FALSE, snap.isVpn);
    assertEquals(SystemStatusBridge.TRI_FALSE, snap.isMetered);
    assertEquals(SystemStatusBridge.TRI_FALSE, snap.isConstrained);
  }

  @Test
  public void classifyWifiWithVpnUnmetered() {
    SystemStatusBridge.NetworkSnapshot snap =
        SystemStatusBridge.classifyNetworkFields(
            true, true, true, true, false, false, true, true, false);
    assertEquals(SystemStatusBridge.CONNECTIVITY_ONLINE, snap.connectivity);
    assertEquals(SystemStatusBridge.TRANSPORT_WIFI, snap.transport);
    assertEquals(SystemStatusBridge.TRI_TRUE, snap.isVpn);
    assertEquals(SystemStatusBridge.TRI_FALSE, snap.isMetered);
    assertEquals(SystemStatusBridge.TRI_FALSE, snap.isConstrained);
  }

  @Test
  public void classifyCellularMeteredAndConstrained() {
    SystemStatusBridge.NetworkSnapshot snap =
        SystemStatusBridge.classifyNetworkFields(
            true, true, true, false, true, false, false, false, true);
    assertEquals(SystemStatusBridge.CONNECTIVITY_ONLINE, snap.connectivity);
    assertEquals(SystemStatusBridge.TRANSPORT_CELLULAR, snap.transport);
    assertEquals(SystemStatusBridge.TRI_FALSE, snap.isVpn);
    assertEquals(SystemStatusBridge.TRI_TRUE, snap.isMetered);
    assertEquals(SystemStatusBridge.TRI_TRUE, snap.isConstrained);
  }

  @Test
  public void classifyUnvalidatedLocalNetwork() {
    SystemStatusBridge.NetworkSnapshot snap =
        SystemStatusBridge.classifyNetworkFields(
            true, true, false, true, false, false, false, true, false);
    assertEquals(SystemStatusBridge.CONNECTIVITY_LOCAL_ONLY, snap.connectivity);
    assertEquals(SystemStatusBridge.TRANSPORT_WIFI, snap.transport);
  }

  @Test
  public void classifyBatteryDischargingWithPowerSaver() {
    SystemStatusBridge.PowerSnapshot snap =
        SystemStatusBridge.classifyBatteryFields(
            true, 0, BatteryManager.BATTERY_STATUS_DISCHARGING, 15, 100, true);
    assertEquals(SystemStatusBridge.POWER_SOURCE_BATTERY, snap.source);
    assertEquals(SystemStatusBridge.BATTERY_STATUS_DISCHARGING, snap.batteryStatus);
    assertEquals(15, snap.batteryPercent);
    assertEquals(SystemStatusBridge.TRI_TRUE, snap.isPowerSaver);
  }

  @Test
  public void classifyBatteryChargingAndScaled() {
    SystemStatusBridge.PowerSnapshot snap =
        SystemStatusBridge.classifyBatteryFields(
            true,
            BatteryManager.BATTERY_PLUGGED_USB,
            BatteryManager.BATTERY_STATUS_CHARGING,
            150,
            200,
            false);
    assertEquals(SystemStatusBridge.POWER_SOURCE_EXTERNAL, snap.source);
    assertEquals(SystemStatusBridge.BATTERY_STATUS_CHARGING, snap.batteryStatus);
    assertEquals(75, snap.batteryPercent);
    assertEquals(SystemStatusBridge.TRI_FALSE, snap.isPowerSaver);
  }

  @Test
  public void classifyNoBatteryDevice() {
    SystemStatusBridge.PowerSnapshot snap =
        SystemStatusBridge.classifyBatteryFields(
            false,
            BatteryManager.BATTERY_PLUGGED_AC,
            BatteryManager.BATTERY_STATUS_UNKNOWN,
            -1,
            -1,
            false);
    assertEquals(SystemStatusBridge.POWER_SOURCE_EXTERNAL, snap.source);
    assertEquals(SystemStatusBridge.BATTERY_STATUS_NO_BATTERY, snap.batteryStatus);
    assertEquals(-1, snap.batteryPercent);
  }
}
