// SPDX-License-Identifier: GPL-3.0-or-later
import { taskpool } from '@kit.ArkTS';
import { batteryInfo } from '@kit.BasicServicesKit';
import { access, wifiManager } from '@kit.ConnectivityKit';
import { connection } from '@kit.NetworkKit';
import { audio } from '@kit.AudioKit';
import { reportHostDevices } from 'libiharmony.so';

// IPC queries stay off the ArkUI thread. Each provider can be unavailable
// independently. No scan, physical addresses or radio control. Only a
// user-authorized connection name may leave this worker.
@Concurrent
function sampleDevices(netId: number, unit: number): number[] {
  let percent = -1;
  let power = 0;
  let health = 0;
  let wifi = -1;
  let bluetooth = -1;
  let output = 0;
  try {
    if (batteryInfo.isBatteryPresent) {
      const level = batteryInfo.batterySOC;
      const plug = batteryInfo.pluggedType;
      const charge = batteryInfo.chargingStatus;
      if (Number.isInteger(level) && level >= 0 && level <= 100 &&
        plug >= batteryInfo.BatteryPluggedType.NONE && plug <= batteryInfo.BatteryPluggedType.WIRELESS) {
        percent = level;
        if (plug !== batteryInfo.BatteryPluggedType.NONE) { power = 1; }
        if (power === 1 && charge === batteryInfo.BatteryChargeState.ENABLE) { power |= 2; }
        if (charge === batteryInfo.BatteryChargeState.FULL) { power |= 4; }
        // Keep the charge reading if this optional query fails. Send only
        // known states, never infer wear or a capacity from the charge level.
        switch (batteryInfo.healthStatus) {
          case batteryInfo.BatteryHealthState.GOOD: health = 1; break;
          case batteryInfo.BatteryHealthState.DEAD: health = 2; break;
          case batteryInfo.BatteryHealthState.OVERHEAT: health = 3; break;
          case batteryInfo.BatteryHealthState.COLD: health = 4; break;
          case batteryInfo.BatteryHealthState.OVERVOLTAGE: health = 5; break;
          default: break;
        }
        // Preserve a warning even when the charge state cannot establish
        // an interruption. Only a confirmed pause gets a ChargeStatus.
        const paused = power === 1 && charge === batteryInfo.BatteryChargeState.DISABLE;
        const warning = health >= 3 && !paused;
        power |= (warning ? 5 : health) << 3;
      }
    }
  } catch (_) {}
  try { wifi = wifiManager.isWifiActive() ? 1 : 0; } catch (_) {}
  try {
    const state = access.getState();
    if (state === access.BluetoothState.STATE_ON) { bluetooth = 1; }
    else if (state === access.BluetoothState.STATE_OFF) { bluetooth = 0; }
    else if (state === access.BluetoothState.STATE_BLE_ON) { bluetooth = 2; }
    else if (state === access.BluetoothState.STATE_TURNING_ON || state === access.BluetoothState.STATE_TURNING_OFF ||
      state === access.BluetoothState.STATE_BLE_TURNING_ON || state === access.BluetoothState.STATE_BLE_TURNING_OFF) {
      bluetooth = 3;
    }
  } catch (_) {}
  try {
    if (canIUse('SystemCapability.Multimedia.Audio.Core') && canIUse('SystemCapability.Multimedia.Audio.Device')) {
      const route = audio.getAudioManager().getRoutingManager();
      const info: audio.AudioRendererInfo = { usage: audio.StreamUsage.STREAM_USAGE_MOVIE, rendererFlags: 0 };
      const outputs = route.getPreferredOutputDeviceForRendererInfoSync(info);
      if (outputs.length > 0) {
        switch (outputs[0].deviceType) {
          case audio.DeviceType.SPEAKER: output = 1; break;
          case audio.DeviceType.WIRED_HEADSET:
          case audio.DeviceType.WIRED_HEADPHONES: output = 2; break;
          case audio.DeviceType.BLUETOOTH_A2DP:
          case audio.DeviceType.BLUETOOTH_SCO: output = 3; break;
          case audio.DeviceType.USB_DEVICE:
          case audio.DeviceType.USB_HEADSET: output = 4; break;
          case audio.DeviceType.HDMI:
          case audio.DeviceType.DISPLAY_PORT: output = 5; break;
          case audio.DeviceType.EARPIECE: output = 6; break;
          case audio.DeviceType.NEARLINK: output = 8; break;
          case audio.DeviceType.HEARING_AID: output = 9; break;
          case audio.DeviceType.REMOTE_DAUDIO:
          case audio.DeviceType.REMOTE_CAST: output = 10; break;
          case audio.DeviceType.LINE_DIGITAL: output = 11; break;
          case audio.DeviceType.INVALID:
          case audio.DeviceType.DEFAULT: break;
          default: output = 7; break;
        }
      }
    }
  } catch (_) {}
  const result: number[] = [percent, power, wifi, bluetooth, output, health];
  if (netId > 0 && unit > 0 && unit <= 512 && wifi === 1) {
    try {
      // The default may switch without a notification, including between
      // two connections using wlan0. Check both sides of the IPC call.
      const selected = (): boolean => {
        const net = connection.getDefaultNetSync();
        if (net.netId !== netId) { return false; }
        const types = connection.getNetCapabilitiesSync(net).bearerTypes;
        if (types.length !== 1 || types[0] !== connection.NetBearType.BEARER_WIFI) { return false; }
        const name = unit <= 256 ? 'wlan' + (unit - 1).toString() : 'wifi' + (unit - 257).toString();
        return connection.getConnectionPropertiesSync(net).interfaceName === name;
      };
      if (!selected()) { return result; }
      const info = wifiManager.getLinkedInfoSync();
      if (info.connState === wifiManager.ConnState.CONNECTED && selected() &&
        connection.getDefaultNetSync().netId === netId) {
        result.push(Number.isInteger(info.rssi) && info.rssi >= -126 && info.rssi < 0 ? info.rssi : 0);
        result.push(Number.isInteger(info.frequency) && info.frequency >= 2400 && info.frequency <= 7125 ?
          info.frequency : 0);
        const speed = Number.isInteger(info.linkSpeed) && info.linkSpeed > 0 && info.linkSpeed <= 10000 ?
          info.linkSpeed : 0;
        result.push(speed);
        let security = 0;
        const bssidBytes: number[] = [0, 0, 0, 0, 0, 0];
        if (typeof info.bssid === 'string' && /^([0-9a-f]{2}:){5}[0-9a-f]{2}$/i.test(info.bssid)) {
          const parts = info.bssid.split(':');
          let any = false;
          for (let i = 0; i < 6; i++) {
            const v = parseInt(parts[i], 16);
            bssidBytes[i] = v;
            if (v !== 0) { any = true; }
          }
          if (!any || (bssidBytes[0] & 1) !== 0) {
            for (let i = 0; i < 6; i++) { bssidBytes[i] = 0; }
          }
        }
        try {
          if (typeof wifiManager.getScanInfoList === 'function') {
            const scans = wifiManager.getScanInfoList();
            const wantBssid = typeof info.bssid === 'string' ? info.bssid.toLowerCase() : '';
            let matched = wantBssid.length === 17 ?
              scans.find((item: wifiManager.WifiScanInfo) =>
                typeof item.bssid === 'string' && item.bssid.toLowerCase() === wantBssid) : undefined;
            if (!matched && info.ssid) {
              const sameSsid = scans.filter((item: wifiManager.WifiScanInfo) => item.ssid === info.ssid);
              if (sameSsid.length === 1) { matched = sameSsid[0]; }
            }
            if (matched) {
              const secType: number = matched.securityType as number;
              switch (secType) {
                case 1: security = 1; break; // OPEN
                case 2: security = 2; break; // WEP
                case 3: security = 3; break; // PSK (WPA/WPA2)
                case 4:
                case 8: security = 5; break; // EAP / EAP_SUITE_B
                case 5:
                case 10: security = 4; break; // SAE / PSK_SAE (WPA3)
                default: break;
              }
            }
          }
        } catch (_) {}
        result.push(security);
        for (let i = 0; i < 6; i++) { result.push(bssidBytes[i]); }
        const name = info.ssid;
        if (name && name.length <= 32 && name.trim().length &&
          !/[\x00-\x1f\x7f-\x9f\u2028-\u202e\u2066-\u2069\ufffd]/.test(name) &&
          !/^(?:<?(?:unknown|hidden|redacted|private)(?: ssid)?>?|[\s*]+|0x)$/i.test(name.trim()) &&
          encodeURIComponent(name).replace(/%[0-9a-f]{2}/gi, 'x').length <= 32) {
          for (let i = 0; i < name.length; i++) { result.push(name.charCodeAt(i)); }
        }
      }
    } catch (_) {}
  }
  return result;
}

export class MacHostDevices {
  private static started: number = -1;
  private static outstanding: number = 0;
  private static revision: number = 0;
  private static nextCheck: number = 0;
  private static lastBearer: number = -1;
  private static lastUnit: number = -1;
  private static lastNetId: number = -1;
  private static lastEpoch: number = -1;
  private static lastStatus: number[] = [];

  static setWifiSharing(enabled: boolean): void {
    AppStorage.setOrCreate('macShareWifiName', enabled);
    MacHostDevices.clearLinkDetails(true);
    void MacHostDevices.refresh(true);
  }

  static clearLinkDetails(keepLink: boolean = false): void {
    ++MacHostDevices.revision;
    MacHostDevices.started = -1;
    MacHostDevices.nextCheck = 0;
    const status = MacHostDevices.lastStatus;
    if (status.length === 7) {
      reportHostDevices(status[0], status[1], status[2], status[3], keepLink ? status[4] : 0,
        status[5], keepLink ? status[6] : 0);
      if (!keepLink) { MacHostDevices.lastStatus = []; }
    }
  }

  private static label(key: string, text: string): void {
    if (AppStorage.get<string>(key) !== text) { AppStorage.setOrCreate(key, text); }
  }

  // Called by the existing session timer. Network handoffs invalidate an
  // older sample. No separate per-frame callback or guest worker is needed.
  static async refresh(force: boolean = false): Promise<void> {
    const now = Date.now();
    const bearer = AppStorage.get<number>('macHostBearer') ?? 0;
    const unit = AppStorage.get<number>('macHostWifiUnit') ?? 0;
    const epoch = AppStorage.get<number>('macHostLinkEpoch') ?? 0;
    const netId = AppStorage.get<number>('macHostWifiNetId') ?? 0;
    // Recover after one stalled worker without growing an unbounded queue.
    if (MacHostDevices.started >= 0) {
      const elapsed = now - MacHostDevices.started;
      if (elapsed >= 0 && elapsed < 10000) { return; }
      ++MacHostDevices.revision;
      MacHostDevices.started = -1;
      MacHostDevices.nextCheck = 0;
      MacHostDevices.publish([-1, 0, -1, -1, 0], 0, 0);
    }
    if (MacHostDevices.outstanding >= 2 || (!force && now < MacHostDevices.nextCheck &&
        now + 5000 >= MacHostDevices.nextCheck && bearer === MacHostDevices.lastBearer &&
        unit === MacHostDevices.lastUnit && epoch === MacHostDevices.lastEpoch &&
        netId === MacHostDevices.lastNetId)) { return; }
    const revision = ++MacHostDevices.revision;
    MacHostDevices.started = now;
    ++MacHostDevices.outstanding;
    const share = netId > 0 && bearer === 1 && unit > 0 && AppStorage.get<boolean>('macShareWifiName') !== false;
    let data: number[] = [-1, 0, -1, -1, 0];
    try {
      data = await taskpool.execute(sampleDevices, share ? netId : 0, unit) as number[];
    } catch (_) {
    } finally {
      --MacHostDevices.outstanding;
    }
    if (revision !== MacHostDevices.revision) { return; }
    MacHostDevices.started = -1;
    if ((AppStorage.get<number>('macHostBearer') ?? 0) !== bearer ||
        (AppStorage.get<number>('macHostWifiUnit') ?? 0) !== unit ||
        (AppStorage.get<number>('macHostWifiNetId') ?? 0) !== netId ||
        (AppStorage.get<number>('macHostLinkEpoch') ?? 0) !== epoch ||
        Date.now() < now || Date.now() - now >= 10000) {
      if (share) {
        MacHostDevices.clearLinkDetails();
      }
      MacHostDevices.nextCheck = 0;
      return;
    }
    MacHostDevices.nextCheck = Date.now() + 5000;
    MacHostDevices.lastBearer = bearer;
    MacHostDevices.lastUnit = unit;
    MacHostDevices.lastNetId = netId;
    MacHostDevices.lastEpoch = epoch;
    MacHostDevices.publish(data, bearer, unit, share);
  }

  private static publish(data: number[], bearer: number, unit: number, share: boolean = false): void {
    const unknown = '未获取';
    // Only the host UI needs the specific type of the remaining outputs.
    const sink = Math.min(data[4], 7);
    MacHostDevices.lastStatus = [data[0], data[1], data[2], data[3], bearer, sink, unit];
    if (share && AppStorage.get<boolean>('macShareWifiName') !== false &&
        data.length >= 16 && data[2] === 1 && bearer === 1 && unit > 0) {
      let name = '';
      if (data.length <= 48) {
        for (let i = 16; i < data.length; i++) { name += String.fromCharCode(data[i]); }
      }
      let hasBssid = false;
      const hexParts: string[] = [];
      for (let i = 10; i < 16; i++) {
        const b = data[i] & 0xff;
        if (b !== 0) { hasBssid = true; }
        hexParts.push(b.toString(16).padStart(2, '0'));
      }
      const bssid = hasBssid ? hexParts.join(':') : '';
      reportHostDevices(data[0], data[1], data[2], data[3], bearer, sink, unit, data[6], data[7],
        name, data[8], data[9], bssid);
    } else {
      reportHostDevices(data[0], data[1], data[2], data[3], bearer, sink, unit);
    }
    const mode = (data[1] & 4) ? '已充满' : (data[1] & 2) ? '充电中' :
      (data[1] & 1) ? '已接电源' : '电池供电';
    const health: string[] = ['', '状态正常', '电池失效', '温度过高', '温度过低', '电压过高'];
    const status = health[data[5] ?? 0];
    MacHostDevices.label('macHostPower', data[0] < 0 ? unknown :
      data[0].toString() + '% · ' + mode + (status ? ' · ' + status : ''));
    MacHostDevices.label('macHostWifi', data[2] < 0 ? unknown : data[2] === 1 ? '已开启' : '已关闭');
    const bt: string[] = ['已关闭', '已开启', '仅低功耗蓝牙', '切换中'];
    MacHostDevices.label('macHostBluetooth', data[3] < 0 ? unknown : bt[data[3]]);
    const routes: string[] = [unknown, '扬声器', '有线耳机', '蓝牙音频', 'USB 音频', '显示器音频', '听筒', '其他设备',
      '星闪音频', '助听器', '远程音频', '数字音频'];
    MacHostDevices.label('macHostAudio', routes[data[4]]);
  }
}
