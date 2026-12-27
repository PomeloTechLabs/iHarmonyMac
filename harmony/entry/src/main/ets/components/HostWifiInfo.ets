// SPDX-License-Identifier: GPL-3.0-or-later
import { wifiManager } from '@kit.ConnectivityKit';

// Keep the network name local to the visible component. No AppStorage,
// diagnostics, guest process, scan, saved network list or radio changes.
function wifiDetails(info: wifiManager.WifiLinkedInfo): string {
  if (info.connState !== wifiManager.ConnState.CONNECTED) { return ''; }
  const parts: string[] = [];
  const name = info.ssid;
  if (name && name.trim().length > 0 && name.length <= 32 &&
    !/[\x00-\x1f\x7f-\x9f\u2028-\u202e\u2066-\u2069\ufffd]/.test(name) &&
    !/^(?:<?(?:unknown|hidden|redacted|private)(?: ssid)?>?|[\s*]+|0x)$/i.test(name.trim())) {
    try {
      if (encodeURIComponent(name).replace(/%[0-9a-f]{2}/gi, 'x').length <= 32) { parts.push(name); }
    } catch (_) {} // Malformed text must not hide a valid signal reading.
  }
  if (Number.isInteger(info.frequency) && info.frequency >= 2400 && info.frequency <= 7125) {
    parts.push(info.frequency.toString() + ' MHz');
  }
  if (Number.isInteger(info.rssi) && info.rssi >= -126 && info.rssi < 0) {
    parts.push(info.rssi.toString() + ' dBm');
  }
  return parts.join(' · ');
}

@Component
export struct HostWifiInfo {
  @StorageLink('macHostWifi') @Watch('changed') private radio: string = '检测中';
  @StorageLink('macHostBearer') @Watch('changed') private bearer: number = 0;
  @StorageLink('macHostWifiUnit') @Watch('changed') private unit: number = 0;
  @StorageLink('macHostWifiNetId') @Watch('changed') private netId: number = 0;
  @StorageLink('macHostLinkEpoch') @Watch('changed') private epoch: number = 0;
  @StorageLink('macHostNetwork') private network: string = '检测中';
  @State private details: string = '';
  private timer: number = -1;
  private generation: number = 0;
  private started: number = -1;
  private outstanding: number = 0;

  private changed(): void {
    ++this.generation;
    this.details = '';
    this.started = -1;
    if (this.timer >= 0) { void this.updateLink(); }
  }

  private async updateLink(): Promise<void> {
    if (this.timer < 0 || this.bearer !== 1 || this.radio === '已关闭' ||
      this.netId <= 0 || this.unit <= 0 || this.unit > 512) { return; }
    // A poll-only handover can reuse the same station. Never let a slow
    // response overwrite a newer network or keep the last name indefinitely.
    const now = Date.now();
    if (this.started >= 0) {
      if (now >= this.started && now - this.started < 10000) { return; }
      ++this.generation;
      this.started = -1;
      this.details = '';
    }
    if (this.outstanding >= 2) { return; }
    const ticket = this.generation;
    this.started = now;
    ++this.outstanding;
    let value = '';
    try {
      value = wifiDetails(await wifiManager.getLinkedInfo());
    } catch (_) {
      // Devices can restrict identity or implement only NetworkKit.
    } finally {
      --this.outstanding;
    }
    if (this.timer >= 0 && ticket === this.generation) {
      this.started = -1;
      const elapsed = Date.now() - now;
      this.details = elapsed >= 0 && elapsed < 10000 ? value : '';
    }
  }

  private observeLink(visible: boolean): void {
    if (this.timer >= 0) { clearInterval(this.timer); this.timer = -1; }
    if (visible) { this.timer = setInterval(() => { void this.updateLink(); }, 5000); }
    this.changed();
  }

  aboutToDisappear(): void { this.observeLink(false); }

  build() {
    Column({ space: 4 }) {
      Row({ space: 8 }) {
        Text('鸿蒙 Wi-Fi').fontSize(14).fontWeight(FontWeight.Medium)
          .fontColor($r('app.color.mac_text')).layoutWeight(1)
        Text(this.bearer === 1 && this.radio !== '已关闭' ? this.network : this.radio)
          .fontSize(13).fontColor($r('app.color.mac_muted'))
      }.width('100%')
      if (this.details.length > 0 && this.bearer === 1) {
        Text(this.details).fontSize(13).fontColor($r('app.color.mac_text'))
          .maxLines(2).textOverflow({ overflow: TextOverflow.Ellipsis }).width('100%')
      }
      Text('macOS 共享鸿蒙的默认网络。请在鸿蒙控制中心切换 Wi-Fi。')
        .fontSize(12).fontColor($r('app.color.mac_muted')).lineHeight(17).width('100%')
    }.width('100%').alignItems(HorizontalAlign.Start)
    .onVisibleAreaChange([0.0], (visible: boolean) => { this.observeLink(visible); })
  }
}
