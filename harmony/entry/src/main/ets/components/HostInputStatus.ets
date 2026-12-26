// SPDX-License-Identifier: GPL-3.0-or-later
import { audio } from '@kit.AudioKit';
import { camera } from '@kit.CameraKit';

// Keep the descriptors inside this query. The UI only gets local device
// categories. Presence and system mute status imply no capture permission.
function cameraLabel(manager: camera.CameraManager): string {
  let builtIn = false;
  let usb = false;
  let unknown = false;
  for (const device of manager.getSupportedCameras()) {
    switch (device.connectionType) {
      case camera.ConnectionType.CAMERA_CONNECTION_BUILT_IN: builtIn = true; break;
      case camera.ConnectionType.CAMERA_CONNECTION_USB_PLUGIN: usb = true; break;
      case camera.ConnectionType.CAMERA_CONNECTION_REMOTE: break;
      default: unknown = true; break;
    }
  }
  if (!builtIn && !usb) { return unknown ? '未获取' : '未检测到本地设备'; }
  const label = builtIn ? (usb ? '内置和 USB' : '内置') : 'USB';
  try { if (manager.isCameraMuted()) { return label + ' · 已屏蔽'; } } catch (_) {}
  return label;
}

function microphoneLabel(route: audio.AudioRoutingManager, volume?: audio.AudioVolumeGroupManager): string {
  let builtIn = false;
  let external = false;
  let unknown = false;
  for (const device of route.getDevicesSync(audio.DeviceFlag.INPUT_DEVICES_FLAG)) {
    if (device.deviceRole !== audio.DeviceRole.INPUT_DEVICE) { continue; }
    switch (device.deviceType) {
      case audio.DeviceType.MIC: builtIn = true; break;
      case audio.DeviceType.WIRED_HEADSET:
      case audio.DeviceType.BLUETOOTH_SCO:
      case audio.DeviceType.USB_HEADSET:
      case audio.DeviceType.USB_DEVICE:
      case audio.DeviceType.NEARLINK: external = true; break;
      case audio.DeviceType.REMOTE_CAST:
      case audio.DeviceType.REMOTE_DAUDIO: break;
      default: unknown = true; break;
    }
  }
  if (!builtIn && !external) { return unknown ? '未获取' : '未检测到本地设备'; }
  const label = builtIn ? (external ? '内置和外接' : '内置') : '外接';
  try { if (volume?.isMicrophoneMuteSync()) { return label + ' · 已静音'; } } catch (_) {}
  return label;
}

@Component
export struct HostInputStatus {
  @State private cameras: string = '检测中';
  @State private microphones: string = '检测中';
  private watching: boolean = false;
  private manager?: camera.CameraManager;
  private route?: audio.AudioRoutingManager;
  private volume?: audio.AudioVolumeGroupManager;

  private cameraChanged: () => void = () => {
    if (!this.watching) { return; }
    try { this.cameras = this.manager ? cameraLabel(this.manager) : '未获取'; }
    catch (_) { this.cameras = '未获取'; }
  };

  private inputChanged: () => void = () => {
    if (!this.watching) { return; }
    try { this.microphones = this.route ? microphoneLabel(this.route, this.volume) : '未获取'; }
    catch (_) { this.microphones = '未获取'; }
  };

  private observe(show: boolean): void {
    if (show === this.watching) { return; }
    this.watching = show;
    if (!show) {
      try { this.manager?.off('cameraStatus', this.cameraChanged); } catch (_) {}
      try { this.route?.off('deviceChange', this.inputChanged); } catch (_) {}
      try { this.volume?.off('micStateChange', this.inputChanged); } catch (_) {}
      this.manager = undefined;
      this.route = undefined;
      this.volume = undefined;
      return;
    }
    // An unavailable subscription must not discard a successful enumeration.
    try {
      const context = this.getUIContext().getHostContext();
      if (context && canIUse('SystemCapability.Multimedia.Camera.Core')) {
        this.manager = camera.getCameraManager(context);
        this.manager.on('cameraStatus', this.cameraChanged);
      }
    } catch (_) {}
    try {
      if (canIUse('SystemCapability.Multimedia.Audio.Device')) {
        const manager = audio.getAudioManager();
        this.route = manager.getRoutingManager();
        try {
          if (canIUse('SystemCapability.Multimedia.Audio.Volume')) {
            this.volume = manager.getVolumeManager().getVolumeGroupManagerSync(audio.DEFAULT_VOLUME_GROUP_ID);
            this.volume.on('micStateChange', this.inputChanged);
          }
        } catch (_) {}
        this.route.on('deviceChange', audio.DeviceFlag.INPUT_DEVICES_FLAG, this.inputChanged);
      }
    } catch (_) {}
    this.cameraChanged();
    this.inputChanged();
  }

  aboutToDisappear(): void {
    this.observe(false);
  }

  // Read state during Text rendering. A string passed by value to an
  // ArkUI builder can leave the initial label on screen after hotplug.
  @Builder
  private inputRow(title: string, readValue: () => string) {
    Row({ space: 12 }) {
      Text(title).fontSize(14).fontColor($r('app.color.mac_text')).layoutWeight(1)
      Text(readValue()).fontSize(13).fontColor($r('app.color.mac_muted'))
    }.width('100%')
  }

  build() {
    Column({ space: 12 }) {
      this.inputRow('摄像头', () => this.cameras)
      this.inputRow('麦克风', () => this.microphones)
      Text('仅显示鸿蒙检测到的输入设备。未采集音视频，也未向 macOS 转发。')
        .fontSize(12).fontColor($r('app.color.mac_muted')).lineHeight(18)
    }.width('100%').alignItems(HorizontalAlign.Start)
    .onVisibleAreaChange([0.01], (visible: boolean) => { this.observe(visible); })
  }
}
