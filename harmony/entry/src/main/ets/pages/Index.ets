import { image } from '@kit.ImageKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { PanelConnection, PanelFrame } from './PanelConnection';

@Entry
@Component
struct Index {
  @State private pixels: image.PixelMap | undefined = undefined;
  @State private on: boolean = true;
  @State private viewWidth: number = 0;
  @State private viewHeight: number = 0;
  @State private aspect: number = 1170 / 2532;
  @StorageLink('iHarmonyPanel') private showPanel: boolean = false;
  @StorageLink('iHarmonyMacOS') private macos: boolean = false;
  private mouseButtons: number = 0;
  private pointerTouchId: number = -1;
  private visible: boolean = false;
  private decoding: boolean = false;
  private reportAt: number = 0;
  private decoded: number = 0;
  private decodeMs: number = 0;
  private dropped: number = 0;
  private pending?: PanelFrame;
  private spare?: image.PixelMap;
  private frontWidth: number = 0;
  private frontHeight: number = 0;
  private lastTop: number = 0;
  private lastBottom: number = 0;
  private partial: number = 0;
  private fingers: Map<number, number> = new Map();
  private panel: PanelConnection = new PanelConnection((frame: PanelFrame) => {
    if (this.pending) {
      frame.include(this.pending);
      ++this.dropped;
    }
    this.pending = frame;
    void this.present();
  }, (on: boolean) => { this.on = on; });

  aboutToAppear(): void {
    this.visible = true;
    this.panel.start();
  }

  aboutToDisappear(): void {
    this.visible = false;
    this.panel.stop();
    this.pending = undefined;
    if (this.spare) { void this.spare.release(); }
    this.spare = undefined;
    this.frontWidth = this.frontHeight = this.partial = 0;
    this.reportAt = this.decoded = this.decodeMs = this.dropped = 0;
    this.fingers.clear();
    this.pointerTouchId = -1;
    this.mouseButtons = 0;
    const pixels = this.pixels;
    this.pixels = undefined;
    if (pixels) { void pixels.release(); }
  }

  private async decode(frame: PanelFrame): Promise<image.PixelMap> {
    const back = this.spare;
    this.spare = undefined;
    if (back) {
      const top = Math.min(frame.top, this.lastTop);
      const height = Math.max(frame.bottom, this.lastBottom) - top;
      if (this.macos && frame.width === this.frontWidth && frame.height === this.frontHeight &&
        height > 0 && height * 2 < frame.height) {
        const stride = frame.width * 4;
        try {
          await back.writePixels({
            pixels: frame.pixels, offset: top * stride, stride: stride,
            region: { x: 0, y: top, size: { width: frame.width, height: height } }
          });
          ++this.partial;
          return back;
        } catch (_) {
          // Fall back to the full frame on devices without region writes.
        }
      }
      void back.release();
    }
    return image.createPixelMap(frame.pixels, {
      size: { width: frame.width, height: frame.height },
      srcPixelFormat: image.PixelMapFormat.RGBA_8888,
      pixelFormat: image.PixelMapFormat.RGBA_8888,
      editable: this.macos
    });
  }

  private async present(): Promise<void> {
    if (this.decoding) { return; }
    this.decoding = true;
    while (this.visible && this.pending) {
      const frame = this.pending;
      this.pending = undefined;
      try {
        const started = Date.now();
        const pixels = await this.decode(frame);
        if (this.visible) {
          const done = Date.now();
          if (!this.reportAt) { this.reportAt = started; }
          ++this.decoded;
          this.decodeMs += done - started;
          if (done - this.reportAt >= 1000) {
            hilog.info(0x1200, 'IHarmony',
              'window frames: %{public}d PixelMaps at %{public}d ms each, %{public}d pending frames replaced, %{public}d region writes',
              this.decoded, Math.round(this.decodeMs / this.decoded), this.dropped, this.partial);
            this.partial = 0;
            this.reportAt = done;
            this.decoded = this.decodeMs = this.dropped = 0;
          }
          const old = this.pixels;
          this.aspect = frame.width / frame.height;
          this.pixels = pixels;
          const sameSize = frame.width === this.frontWidth && frame.height === this.frontHeight;
          this.frontWidth = frame.width;
          this.frontHeight = frame.height;
          this.lastTop = frame.top;
          this.lastBottom = frame.bottom;
          if (old && this.macos && sameSize) {
            this.spare = old;
          } else if (old) {
            void old.release();
          } else {
            hilog.info(0x1200, 'IHarmony', 'window frame %{public}d %{public}dx%{public}d',
              frame.sequence, frame.width, frame.height);
          }
        } else {
          void pixels.release();
        }
      } catch (_) {
        this.frontWidth = this.frontHeight = 0;
        hilog.warn(0x1200, 'IHarmony', 'Could not present guest frame %{public}d', frame.sequence);
      }
    }
    this.decoding = false;
  }

  private panelWidth(): number {
    return Math.min(this.viewWidth, this.viewHeight * this.aspect);
  }

  private forwardMouse(event: MouseEvent): void {
    const width = this.panelWidth();
    if (!this.macos || width <= 0 || this.pointerTouchId >= 0) { return; }
    const button: number = event.button === MouseButton.Left ? 1 :
      event.button === MouseButton.Right ? 2 : event.button === MouseButton.Middle ? 4 : 0;
    if (event.action === MouseAction.Press) { this.mouseButtons |= button; }
    if (event.action === MouseAction.Release) { this.mouseButtons &= 7 ^ button; }
    this.panel.pointer(this.mouseButtons, event.x / width, event.y * this.aspect / width);
  }

  private forwardTouch(event: TouchEvent): void {
    const phase = event.type === TouchType.Down ? 0 : event.type === TouchType.Move ? 1 :
      event.type === TouchType.Up ? 2 : event.type === TouchType.Cancel ? 3 : -1;
    const width = this.panelWidth();
    if (phase < 0 || width <= 0) { return; }
    if (this.macos) {
      if (event.source === SourceType.Mouse || this.mouseButtons !== 0) { return; }
      for (const touch of event.changedTouches) {
        if (phase === 0 && this.pointerTouchId < 0) { this.pointerTouchId = touch.id; }
        if (this.pointerTouchId !== touch.id) { continue; }
        this.panel.pointer(phase < 2 ? 1 : 0, touch.x / width, touch.y * this.aspect / width);
        if (phase >= 2) { this.pointerTouchId = -1; }
        break;
      }
      return;
    }
    for (const touch of event.changedTouches) {
      let finger = this.fingers.get(touch.id);
      if (phase === 0 && finger === undefined) {
        const used = Array.from(this.fingers.values());
        for (let i = 0; i < 5; ++i) {
          if (!used.includes(i)) {
            this.fingers.set(touch.id, i);
            finger = i;
            break;
          }
        }
      }
      if (finger === undefined) { continue; }
      this.panel.touch(phase, touch.x / width, touch.y * this.aspect / width, finger);
      if (phase >= 2) { this.fingers.delete(touch.id); }
    }
  }

  build() {
    Stack({ alignContent: Alignment.Center }) {
      if (this.pixels && this.on) {
        Image(this.pixels)
          .width(this.panelWidth())
          .height(this.panelWidth() / this.aspect)
          .objectFit(ImageFit.Fill)
          .draggable(false)
          .onTouch((event: TouchEvent) => { this.forwardTouch(event); })
          .onMouse((event: MouseEvent) => { this.forwardMouse(event); })
      } else if (!this.pixels) {
        Text(this.showPanel ? (this.macos ? '正在启动 macOS…' : '正在启动 iOS…') : 'iHarmony 真机探针')
          .fontSize(18)
          .fontColor('#DFE3E9')
      }
    }
    .width('100%')
    .height('100%')
    .focusable(this.macos)
    .defaultFocus(this.macos)
    .onKeyEvent((event: KeyEvent): boolean => {
      if (!this.macos || !this.pixels || !this.on ||
        (event.type !== KeyType.Down && event.type !== KeyType.Up)) { return false; }
      return this.panel.key(event.keyCode, event.type === KeyType.Down);
    })
    .onBlur(() => { this.panel.releaseKeys(); })
    .backgroundColor('#101114')
    .onSizeChange((oldSize: SizeOptions, newSize: SizeOptions) => {
      this.viewWidth = Number(newSize.width);
      this.viewHeight = Number(newSize.height);
    })
  }
}
