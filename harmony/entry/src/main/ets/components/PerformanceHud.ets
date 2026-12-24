// SPDX-License-Identifier: GPL-3.0-or-later

@Component
struct HudRow {
  @Prop label: string = '';
  @Prop value: string = '';
  @Prop valueColor: string = '#B6C1CD';

  build() {
    Row() {
      Text(this.label).fontSize(10.5).fontColor('#B6C1CD').layoutWeight(1)
      Text(this.value).fontSize(12).fontWeight(FontWeight.Medium)
        .fontColor(this.valueColor).fontFamily('monospace')
    }.width('100%')
  }
}

@Component
export struct PerformanceHud {
  @Prop viewportWidth: number = 0;
  @Prop viewportHeight: number = 0;
  @Prop posX: number = 14;
  @Prop posY: number = 56;
  @StorageLink('macHudMode') private mode: number = 1;
  @StorageLink('macHudTransparency') private transparency: number = 20;
  @StorageLink('macPanelFps') private fps: string = '—';
  @StorageLink('macNativePanel') private nativePanel: boolean = false;
  @StorageLink('macPresentRate') private presentRate: string = '—';
  @StorageLink('macPanelFrameMs') private frameMs: string = '—';
  @StorageLink('macPanelRegionWrites') private regionWrites: number = 0;
  @StorageLink('macRssKiB') private rssKiB: number = 0;
  @StorageLink('macGpuState') private gpuState: string = 'idle';
  @StorageLink('macGpuName') private gpuName: string = '';
  @StorageLink('macHostNetwork') private hostNetwork: string = '检测中';
  @StorageLink('macSessionMode') private sessionMode: string = '';

  onPositionChange: (x: number, y: number) => void = () => {};

  @State private left: number = 14;
  @State private top: number = 56;
  private dragStartX: number = 14;
  private dragStartY: number = 56;

  aboutToAppear(): void {
    this.left = this.posX;
    this.top = this.posY;
  }

  private hudWidth(): number {
    return this.viewportWidth > 0 ? Math.min(206, Math.max(150, this.viewportWidth - 20)) : 200;
  }

  private clampX(x: number): number {
    const maxX = Math.max(8, this.viewportWidth - this.hudWidth() - 8);
    return Math.max(8, Math.min(maxX, x));
  }

  private clampY(y: number): number {
    const maxY = Math.max(12, this.viewportHeight - (this.mode === 2 ? 170 : 108));
    return Math.max(12, Math.min(maxY, y));
  }

  private bgHex(): string {
    const alpha = Math.max(40, Math.min(220, Math.round((100 - this.transparency) * 215 / 100)));
    return '#' + alpha.toString(16).padStart(2, '0') + '141922';
  }

  private rssLabel(): string {
    if (this.rssKiB <= 0) { return '—'; }
    return (this.rssKiB / 1024).toFixed(0) + ' MiB';
  }

  private backendLabel(): string {
    if (this.gpuState === 'ready') { return (this.gpuName || 'GPU') + ' · Metal→Vulkan'; }
    if (this.gpuState === 'starting') { return 'GPU 初始化中…'; }
    if (this.gpuState === 'failed') { return 'GPU 不可用'; }
    return '面板呈现';
  }

  build() {
    if (this.mode > 0) {
      Column({ space: 5 }) {
        Row() {
          Text('性能 · 拖动').fontSize(10).fontColor('#96A4B3')
          Blank()
          Text('⠿').fontSize(14).fontColor('#96A4B3')
        }
        .width('100%').height(22).hitTestBehavior(HitTestMode.Block)
        .gesture(PanGesture({ fingers: 1, distance: 3 })
          .onActionStart(() => {
            this.dragStartX = this.left;
            this.dragStartY = this.top;
          })
          .onActionUpdate((event: GestureEvent) => {
            this.left = this.clampX(this.dragStartX + event.offsetX);
            this.top = this.clampY(this.dragStartY + event.offsetY);
          })
          .onActionEnd(() => {
            this.onPositionChange(this.left, this.top);
          }))

        Column({ space: 4 }) {
          HudRow({ label: this.nativePanel ? '直显更新' : '面板 FPS',
            value: this.nativePanel ? this.presentRate + '/s' : this.fps, valueColor: '#8BE3B5' })
          HudRow({ label: '宿主 RSS', value: this.rssLabel(), valueColor: '#DEBDFF' })
          if (this.mode === 2) {
            HudRow({ label: '宿主网络', value: this.hostNetwork, valueColor: '#91C9FF' })
            if (this.nativePanel) {
              HudRow({ label: '窗口输出', value: 'Vulkan', valueColor: '#91C9FF' })
            } else {
              HudRow({ label: '解码耗时', value: this.frameMs + ' ms', valueColor: '#91C9FF' })
              HudRow({ label: '局部刷新', value: String(this.regionWrites) + '/s', valueColor: '#91C9FF' })
            }
            Text(this.backendLabel()).fontSize(10).fontColor('#B6C1CD').width('100%').padding({ top: 2 })
            Text(this.sessionMode.includes('native') ? 'Native ARM64e PAC' : '兼容模式')
              .fontSize(9.5).fontColor('#8FA5BA').width('100%')
          }
        }.width('100%').hitTestBehavior(HitTestMode.None)
      }
      .width(this.hudWidth()).padding(11).borderRadius(14)
      .backgroundColor(this.bgHex())
      .border({ width: 0.6, color: '#33FFFFFF', radius: 14 })
      .shadow({ radius: 14, color: '#30000000', offsetY: 4 })
      .position({ x: this.clampX(this.left), y: this.clampY(this.top) })
      .hitTestBehavior(HitTestMode.Transparent)
      .zIndex(75)
    }
  }
}
