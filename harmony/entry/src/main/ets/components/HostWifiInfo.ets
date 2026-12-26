// SPDX-License-Identifier: GPL-3.0-or-later
import { wifiManager } from '@kit.ConnectivityKit';

// Keep the network name local to the visible component. No AppStorage,
// diagnostics, guest process, scan, saved network list or radio changes.
function wifiDetails(info: wifiManager.WifiLinkedInfo): string {
  if (info.connState !== wifiManager.ConnState.CONNECTED) { return ''; }
  const parts: string[] = [];
  const name = info.ssid;
  if (name && name.trim().length > 0 && name.length <= 32 &&
    !/[\x00-\x1f\x7f-\x9f\u2028-\u202e\u2066-\u2069]/.test(name) &&
    !/^(?:<unknown ssid>|unknown ssid|<hidden>|[*]+|0x)$/i.test(name.trim())) {
    parts.push(name);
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
  @StorageLink('macHostLinkEpoch') @Watch('changed') private epoch: number = 0;
  @StorageLink('macHostNetwork') private network: string = '检测中';
  @State private details: string = '';
  private timer: number = -1;
  private generation: number = 0;
  private busy: boolean = false;

  private changed(): void {
    ++this.generation;
    this.details = '';
    if (this.timer >= 0) { void this.updateLink(); }
  }

  private async updateLink(): Promise<void> {
    if (this.busy || this.bearer !== 1 || this.radio === '已关闭') { return; }
    const ticket = this.generation;
    this.busy = true;
    let value = '';
    try {
      value = wifiDetails(await wifiManager.getLinkedInfo());
    } catch (_) {
      // Devices can restrict identity or implement only NetworkKit.
    } finally {
      this.busy = false;
    }
    if (this.timer >= 0 && ticket === this.generation) { this.details = value; }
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
