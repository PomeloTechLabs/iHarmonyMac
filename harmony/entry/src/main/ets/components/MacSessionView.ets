// SPDX-License-Identifier: GPL-3.0-or-later
import { common } from '@kit.AbilityKit';
import { HostWifiInfo } from './HostWifiInfo';
import { displaySync } from '@kit.ArkGraphics2D';
import { image } from '@kit.ImageKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { deviceInfo } from '@kit.BasicServicesKit';
import { window } from '@kit.ArkUI';
import { sessionBrightness } from '../runtime/SessionBrightness';
import { PanelConnection, PanelFrame } from '../pages/PanelConnection';
import { setPanelSurface } from 'libiharmony.so';
import {
  cloneInputProfile,
  ControlElement,
  ControlElementKind,
  defaultLaunchPreferences,
  defaultSessionControlState,
  InputProfile,
  LaunchPreferences,
  SessionControlState
} from '../model/MacModels';
import {
  createPresetProfile,
  HID_ENTER,
  HID_LSHIFT,
  newControl,
  keyName,
  MAC_INPUT_PRESETS,
  PresetDescriptor,
  QUICK_ACCESSORY_KEYS,
  QuickAccessoryKey
} from '../input/MacInputPresets';
import { MacPreferences } from '../runtime/MacPreferences';
import { MacRuntimeManager } from '../runtime/MacRuntimeManager';
import { VirtualInputOverlay } from './VirtualInputOverlay';
import { InputLayoutEditor } from './InputLayoutEditor';
import { MacBootScreen } from './MacBootScreen';
import { PerformanceHud } from './PerformanceHud';
import { VideoBrowser } from './VideoBrowser';

// Map printable ASCII typed via HarmonyOS IME TextInput into USB HID usages.
interface AsciiHidMapping {
  usage: number;
  shift: boolean;
}

function asciiToHid(ch: string): AsciiHidMapping | null {
  const code = ch.charCodeAt(0);
  if (code >= 97 && code <= 122) { return { usage: 4 + (code - 97), shift: false }; } // a-z
  if (code >= 65 && code <= 90) { return { usage: 4 + (code - 65), shift: true }; }   // A-Z
  if (code >= 49 && code <= 57) { return { usage: 30 + (code - 49), shift: false }; } // 1-9
  switch (ch) {
    case '0': return { usage: 39, shift: false };
    case ' ': return { usage: 44, shift: false };
    case '-': return { usage: 45, shift: false };
    case '_': return { usage: 45, shift: true };
    case '=': return { usage: 46, shift: false };
    case '+': return { usage: 46, shift: true };
    case '[': return { usage: 47, shift: false };
    case '{': return { usage: 47, shift: true };
    case ']': return { usage: 48, shift: false };
    case '}': return { usage: 48, shift: true };
    case '\\': return { usage: 49, shift: false };
    case '|': return { usage: 49, shift: true };
    case ';': return { usage: 51, shift: false };
    case ':': return { usage: 51, shift: true };
    case '\'': return { usage: 52, shift: false };
    case '"': return { usage: 52, shift: true };
    case '`': return { usage: 53, shift: false };
    case '~': return { usage: 53, shift: true };
    case ',': return { usage: 54, shift: false };
    case '<': return { usage: 54, shift: true };
    case '.': return { usage: 55, shift: false };
    case '>': return { usage: 55, shift: true };
    case '/': return { usage: 56, shift: false };
    case '?': return { usage: 56, shift: true };
    case '!': return { usage: 30, shift: true };
    case '@': return { usage: 31, shift: true };
    case '#': return { usage: 32, shift: true };
    case '$': return { usage: 33, shift: true };
    case '%': return { usage: 34, shift: true };
    case '^': return { usage: 35, shift: true };
    case '&': return { usage: 36, shift: true };
    case '*': return { usage: 37, shift: true };
    case '(': return { usage: 38, shift: true };
    case ')': return { usage: 39, shift: true };
    default: return null;
  }
}

@Component
export struct MacSessionView {
  @Prop @Watch('onOpenStateChanged') active: boolean = false;
  @StorageLink('iHarmonyMacOS') private macos: boolean = true;
  @StorageLink('macSessionRunning') @Watch('onRuntimeChanged') private sessionRunning: boolean = false;
  @StorageLink('macSessionMode') private sessionMode: string = '';
  @StorageLink('macBootDismissed') private bootDismissed: boolean = false;
  @StorageLink('macHasFirstFrame') private hasFirstFrame: boolean = false;
  @StorageLink('macLaunchDeferredAt') @Watch('onLaunchDeferred') private launchDeferredAt: number = 0;
  @StorageLink('macBootStage') private bootStage: number = 0;
  @StorageLink('macHudMode') private hudMode: number = 1;
  @StorageLink('macHudTransparency') private hudTransparency: number = 20;

  @State private pixels: image.PixelMap | undefined = undefined;
  @StorageLink('macNativePanel') @Watch('syncDisplayRate') private nativePanel: boolean = false;
  @StorageLink('macHostForeground') @Watch('syncDisplayRate') private hostForeground: boolean = true;
  @StorageLink('macSurfacePixels') private surfacePixels: number = 1920;
  private panelGeneration: number = 0;
  private panelSurface: XComponentController = new XComponentController();
  @State private on: boolean = true;
  @State private viewWidth: number = 0;
  @State private viewHeight: number = 0;
  @State private aspect: number = 1920 / 1280;

  // HSL-style session overlay state
  @State private controlState: SessionControlState = defaultSessionControlState();
  @State private profile: InputProfile = createPresetProfile('macos-office');
  @State private launchPrefs: LaunchPreferences = defaultLaunchPreferences();
  @State private settingsOpen: boolean = false;
  @StorageLink('macVideoOpen') private videoOpen: boolean = false;
  @State private presetsExpanded: boolean = false;
  @State private editMode: boolean = false;
  @State private selectedElementId: string = '';
  @State private keyboardBarOpen: boolean = false;
  @State private imeDraft: string = '';
  @State private directIme: boolean = true;
  private composing: boolean = false;
  private imeController: TextInputController = new TextInputController();
  @State private lockedAccessoryUsages: number[] = [];
  @StorageLink('macWindowBrightness') private windowLevel: number = -1;
  @StorageLink('macBrightnessError') private brightnessError: boolean = false;
  @State private brightnessDrag: number = -1;
  @State private windowExpanded: boolean = false;
  private windowChange: Promise<void> = Promise.resolve();

  private editSnapshot: InputProfile | undefined = undefined;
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
  private lastPointerX: number = 0.5;
  private lastPointerY: number = 0.5;
  private lastPointerButtons: number = 0;
  private lastDragTime: number = -1;
  private dragTimer: number = -1;
  private panelRefreshHz: number = 60;
  private refreshSync: displaySync.DisplaySync | undefined = undefined;
  private refreshSyncHz: number = 0;
  private readonly onDisplaySyncFrame: (info: displaySync.IntervalInfo) => void = () => {};
  private lastMemoryHint: number = 0;

  private stopDisplayRate(): void {
    const ds = this.refreshSync;
    this.refreshSync = undefined;
    this.refreshSyncHz = 0;
    if (!ds) { return; }
    try {
      ds.off('frame', this.onDisplaySyncFrame);
    } catch {
    }
    try {
      ds.stop();
    } catch {
    }
  }

  private syncDisplayRate(): void {
    const want = this.macos && this.visible && this.active && this.hostForeground &&
      this.sessionRunning && this.nativePanel && this.on && this.panelRefreshHz > 60;
    if (!want) {
      this.stopDisplayRate();
      return;
    }
    const targetHz = Math.min(120, Math.max(60, Math.round(this.panelRefreshHz)));
    if (this.refreshSync && this.refreshSyncHz === targetHz) { return; }
    this.stopDisplayRate();
    try {
      const ds = displaySync.create();
      const range: ExpectedFrameRateRange = { expected: targetHz, min: 60, max: targetHz };
      ds.setExpectedFrameRateRange(range);
      ds.on('frame', this.onDisplaySyncFrame);
      ds.start();
      this.refreshSync = ds;
      this.refreshSyncHz = targetHz;
      hilog.info(0x1200, 'IHarmony', 'OHOS panel displaySync expected=%{public}d Hz', targetHz);
    } catch {
      this.refreshSync = undefined;
      this.refreshSyncHz = 0;
    }
  }

  private onLaunchDeferred(): void {
    if (!this.visible || !this.active || !this.sessionRunning || !this.hasFirstFrame) { return; }
    const now = this.launchDeferredAt;
    if (now >= this.lastMemoryHint && now - this.lastMemoryHint < 60000) { return; }
    this.lastMemoryHint = now;
    this.getUIContext().getPromptAction().showToast({
      message: '内存紧张，已暂缓打开新应用或网页。请退出不用的应用或关闭标签页后重试。',
      duration: 3500
    });
  }

  private panel: PanelConnection = new PanelConnection((frame: PanelFrame) => {
    this.nativePanel = false;
    if (this.pending) {
      frame.include(this.pending);
      ++this.dropped;
    }
    this.pending = frame;
    if (this.visible && this.active) {
      void this.present();
    }
  }, (on: boolean, refreshHz?: number) => {
    this.on = on;
    if (refreshHz && refreshHz >= 60 && refreshHz <= 240) {
      this.panelRefreshHz = refreshHz;
    }
    this.syncDisplayRate();
  }, () => {
    this.clearReadback();
    this.nativePanel = true;
    this.syncDisplayRate();
    this.focusDesktop();
    this.hasFirstFrame = true;
    hilog.info(0x1200, 'IHarmony', 'OHOS panel switched to Vulkan');
  });

  private context(): common.UIAbilityContext {
    return this.getUIContext().getHostContext() as common.UIAbilityContext;
  }

  aboutToAppear(): void {
    this.visible = true;
    this.loadPreferences();
    if (this.sessionRunning) { this.panel.start(); }
    if (this.active && this.macos) { this.requestFullscreen(true); }
    this.syncDisplayRate();
  }

  aboutToDisappear(): void {
    void sessionBrightness.release();
    this.visible = false;
    this.stopDisplayRate();
    this.videoOpen = false;
    if (this.active && this.macos) { this.requestFullscreen(false); }
    this.releaseAllInputs();
    this.panel.stop();
    this.nativePanel = false;
    this.clearReadback();
  }

  private clearReadback(): void {
    ++this.panelGeneration;
    this.pending = undefined;
    if (this.spare) { void this.spare.release(); }
    this.spare = undefined;
    this.frontWidth = this.frontHeight = this.partial = 0;
    this.reportAt = this.decoded = this.decodeMs = this.dropped = 0;
    AppStorage.setOrCreate('macPanelFps', '—');
    AppStorage.setOrCreate('macPanelFrameMs', '—');
    AppStorage.setOrCreate('macPanelRegionWrites', 0);
    const pixels = this.pixels;
    this.pixels = undefined;
    if (pixels) { void pixels.release(); }
  }

  private onRuntimeChanged(): void {
    if (this.sessionRunning) {
      if (this.visible) { this.panel.start(); }
      this.syncDisplayRate();
      return;
    }
    this.stopDisplayRate();
    void sessionBrightness.release();
    this.brightnessDrag = -1;
    this.releaseAllInputs();
    this.settingsOpen = false;
    this.videoOpen = false;
    this.keyboardBarOpen = false;
    if (this.editMode) { this.cancelLayoutEdit(); }
    this.panel.stop();
    this.clearReadback();
    this.nativePanel = false;
    this.hasFirstFrame = false;
    this.bootDismissed = false;
  }

  private onOpenStateChanged(): void {
    if (!this.active) { this.videoOpen = false; }
    if (this.macos) { this.requestFullscreen(this.active); }
    if (!this.active) {
      void sessionBrightness.release();
      this.brightnessDrag = -1;
      this.releaseAllInputs();
      this.settingsOpen = false;
      this.keyboardBarOpen = false;
      if (this.editMode) { this.cancelLayoutEdit(); }
    } else if (this.pending) {
      void this.present();
    }
    this.syncDisplayRate();
  }

  private loadPreferences(): void {
    const ctx = this.context();
    this.controlState = MacPreferences.loadSessionControl(ctx);
    this.launchPrefs = MacPreferences.loadLaunch(ctx);
    this.hudMode = this.launchPrefs.hudMode;
    this.hudTransparency = this.launchPrefs.hudTransparency;
    this.profile = MacPreferences.loadInputProfile(ctx, createPresetProfile('macos-office'));
  }

  private persistControls(next: SessionControlState): void {
    this.controlState = next;
    MacPreferences.saveSessionControl(this.context(), next);
  }

  private persistLaunchPrefs(next: LaunchPreferences): void {
    this.launchPrefs = next;
    this.hudMode = next.hudMode;
    this.hudTransparency = next.hudTransparency;
    MacPreferences.saveLaunch(this.context(), next);
  }

  private flushDrag(): void {
    if (this.dragTimer < 0) { return; }
    clearTimeout(this.dragTimer);
    this.dragTimer = -1;
    this.lastDragTime = Date.now();
    this.panel.pointer(this.lastPointerButtons, this.lastPointerX, this.lastPointerY);
  }

  private forwardPointer(buttons: number, nx: number, ny: number): void {
    // Down, the first motion and button transitions go through immediately.
    // For dense left drags only, keep the latest motion until the next slot.
    // Use one timer so a stationary finger still delivers its last position.
    const drag = this.macos && buttons === 1 && this.lastPointerButtons === 1;
    if (!drag) {
      this.flushDrag();
      this.lastDragTime = -1;
    }
    this.lastPointerButtons = buttons;
    this.lastPointerX = nx;
    this.lastPointerY = ny;
    if (drag) {
      const slot = this.panelRefreshHz > 60 ? Math.max(4, Math.floor(1000 / this.panelRefreshHz)) : 16;
      const now = Date.now();
      const elapsed = now - this.lastDragTime;
      if (this.lastDragTime >= 0 && elapsed >= 0 && elapsed < slot) {
        if (this.dragTimer < 0) {
          this.dragTimer = setTimeout(() => { this.flushDrag(); }, slot - elapsed);
        }
        return;
      }
      if (this.dragTimer >= 0) {
        clearTimeout(this.dragTimer);
        this.dragTimer = -1;
      }
      this.lastDragTime = now;
    }
    this.panel.pointer(buttons, nx, ny);
  }

  private releaseAllInputs(): void {
    this.lockedAccessoryUsages = [];
    this.flushDrag();
    this.lastDragTime = -1;
    this.lastPointerButtons = 0;
    this.panel.releaseAll(this.lastPointerX, this.lastPointerY);
  }

  // Keep the exact alternating two-buffer PixelMap update contract verified by panel_rows_test.mjs.
  private async decode(frame: PanelFrame): Promise<image.PixelMap> {
    const back = this.spare;
    this.spare = undefined;
    if (back) {
      const top = Math.min(frame.top, this.lastTop);
      const height = Math.max(frame.bottom, this.lastBottom) - top;
      // PositionArea accepts only BGRA_8888, including on RGBA PixelMaps.
      if (this.macos && frame.bgra && frame.width === this.frontWidth && frame.height === this.frontHeight &&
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
      srcPixelFormat: frame.bgra ? image.PixelMapFormat.BGRA_8888 : image.PixelMapFormat.RGBA_8888,
      pixelFormat: image.PixelMapFormat.RGBA_8888,
      editable: this.macos
    });
  }

  private async present(): Promise<void> {
    if (this.decoding) { return; }
    this.decoding = true;
    while (this.visible && this.active && this.pending) {
      const frame = this.pending;
      this.pending = undefined;
      try {
        const started = Date.now();
        const generation = this.panelGeneration;
        const pixels = await this.decode(frame);
        if (this.visible && generation === this.panelGeneration) {
          const done = Date.now();
          if (!this.reportAt) { this.reportAt = started; }
          ++this.decoded;
          this.decodeMs += done - started;
          if (done - this.reportAt >= 1000) {
            const elapsedSec = Math.max(0.25, (done - this.reportAt) / 1000);
            const avgMs = Math.round(this.decodeMs / Math.max(1, this.decoded));
            AppStorage.setOrCreate('macPanelFps', (this.decoded / elapsedSec).toFixed(1));
            AppStorage.setOrCreate('macPanelFrameMs', String(avgMs));
            AppStorage.setOrCreate('macPanelRegionWrites', this.partial);
            hilog.info(0x1200, 'IHarmony',
              'window frames: %{public}d PixelMaps at %{public}d ms each, %{public}d pending frames replaced, %{public}d region writes',
              this.decoded, avgMs, this.dropped, this.partial);
            this.partial = 0;
            this.reportAt = done;
            this.decoded = this.decodeMs = this.dropped = 0;
          }
          const old = this.pixels;
          this.aspect = frame.width / frame.height;
          this.pixels = pixels;
          // Count completed PixelMap updates only, never queued downloads.
          if (this.bootStage < 4) {
            AppStorage.setOrCreate('macBootReadbacks', (AppStorage.get<number>('macBootReadbacks') ?? 0) + 1);
          }
          if (!this.hasFirstFrame) {
            this.hasFirstFrame = true;
          }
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
      } finally {
        this.panel.releaseFrame(frame);
      }
    }
    this.decoding = false;
  }

  private panelWidth(): number {
    if (this.viewWidth <= 0 || this.viewHeight <= 0) { return 0; }
    return Math.min(this.viewWidth, this.viewHeight * this.aspect);
  }

  private panelHeight(): number {
    const w = this.panelWidth();
    return w > 0 ? w / this.aspect : 0;
  }

  // Keep ArkUI layout in guest pixels. Only transform the displayed layer,
  // so a fullscreen layout pass cannot resize the producer to the host screen.
  // The input overlay and readback image continue to use the fitted VP rect.
  private presentationScale(): number {
    const w = this.panelWidth();
    return w > 0 ? this.getUIContext().vp2px(w) / this.surfacePixels : 1;
  }

  private panelOffsetX(): number {
    return Math.max(0, (this.viewWidth - this.panelWidth()) / 2);
  }

  private panelOffsetY(): number {
    return Math.max(0, (this.viewHeight - this.panelHeight()) / 2);
  }

  private requestFullscreen(expand: boolean): void {
    this.windowChange = this.windowChange.then(() => this.applyFullscreen(expand));
  }

  private async applyFullscreen(expand: boolean): Promise<void> {
    try {
      const win = await window.getLastWindow(this.context());
      let freeform = deviceInfo.deviceType === '2in1' || deviceInfo.deviceType === 'pc';
      try { freeform = freeform || win.isInFreeWindowMode(); } catch (_) {}
      if (freeform) {
        const status = win.getWindowStatus();
        if (expand && status !== window.WindowStatusType.FULL_SCREEN) {
          await win.maximize(window.MaximizePresentation.ENTER_IMMERSIVE_DISABLE_TITLE_AND_DOCK_HOVER);
        }
        try { win.setWindowDecorVisible(!expand); } catch (_) {}
        try { win.setWindowTitleButtonVisible(!expand, !expand, !expand); } catch (_) {}
        try { await win.setTitleAndDockHoverShown(!expand, !expand); } catch (_) {}
        if (!expand && (status === window.WindowStatusType.FULL_SCREEN ||
          status === window.WindowStatusType.MAXIMIZE)) { await win.recover(); }
      } else if (deviceInfo.deviceType === 'tablet') {
        try {
          await win.setPreferredOrientation(expand ?
            window.Orientation.AUTO_ROTATION_LANDSCAPE : window.Orientation.UNSPECIFIED);
        } catch (_) {}
      }
      try { await win.setWindowLayoutFullScreen(expand); } catch (_) {}
      try { await win.setSpecificSystemBarEnabled('status', !expand, false); } catch (_) {}
      try { await win.setSpecificSystemBarEnabled('navigation', !expand, false); } catch (_) {}
      try { await win.setSpecificSystemBarEnabled('navigationIndicator', !expand, false); } catch (_) {}
      this.windowExpanded = expand;
    } catch (error) {
      hilog.warn(0x1200, 'IHarmony', 'macOS window mode change failed: %{public}s', (error as Error).message);
    }
  }

  private beginLayoutEdit(): void {
    this.releaseAllInputs();
    this.settingsOpen = false;
    this.keyboardBarOpen = false;
    this.editSnapshot = cloneInputProfile(this.profile);
    this.selectedElementId = this.profile.elements.length > 0 ? this.profile.elements[0].id : '';
    this.editMode = true;
  }

  private cancelLayoutEdit(): void {
    if (this.editSnapshot) {
      this.profile = this.editSnapshot;
      this.editSnapshot = undefined;
    }
    this.editMode = false;
    this.selectedElementId = '';
  }

  private saveLayoutEdit(): void {
    const invalid = this.profile.elements.find((el: ControlElement) =>
      !el.label.trim() || (el.kind === ControlElementKind.COMBO && el.usages.length < 2));
    if (invalid) {
      this.selectedElementId = invalid.id;
      this.getUIContext().getPromptAction().showToast({ message: '请填写名称，并为组合键选择至少两个键' });
      return;
    }
    if (!MacPreferences.saveInputProfile(this.context(), this.profile)) {
      this.getUIContext().getPromptAction().showToast({ message: '布局未保存，请重试' });
      return;
    }
    this.persistControls({ barOpacity: this.controlState.barOpacity, x: this.controlState.x, y: this.controlState.y, expanded: this.controlState.expanded,
      controlsVisible: true, windowSwipe: this.controlState.windowSwipe, touchpadMode: this.controlState.touchpadMode });
    this.editSnapshot = undefined;
    this.editMode = false;
    this.selectedElementId = '';
  }

  private moveElement(id: string, x: number, y: number): void {
    const next = cloneInputProfile(this.profile);
    next.elements.forEach((el: ControlElement) => {
      if (el.id === id) { el.x = x; el.y = y; }
    });
    this.profile = next;
  }

  private scaleElement(id: string, delta: number): void {
    const next = cloneInputProfile(this.profile);
    next.elements.forEach((el: ControlElement) => {
      if (el.id === id) { el.scale = Math.max(0.65, Math.min(1.65, Number((el.scale + delta).toFixed(2)))); }
    });
    this.profile = next;
  }

  private changeControl(element: ControlElement): void {
    const next = cloneInputProfile(this.profile);
    next.elements = next.elements.map((el: ControlElement) => el.id === element.id ? element : el);
    this.profile = next;
  }

  private addControl(kind: ControlElementKind): void {
    const next = cloneInputProfile(this.profile);
    const element = newControl(kind, next.elements.length);
    next.elements.push(element);
    this.profile = next;
    this.selectedElementId = element.id;
  }

  private deleteControl(id: string): void {
    const next = cloneInputProfile(this.profile);
    next.elements = next.elements.filter((el: ControlElement) => el.id !== id);
    this.profile = next;
    this.selectedElementId = '';
  }

  private applyPreset(preset: PresetDescriptor): void {
    this.releaseAllInputs();
    this.profile = createPresetProfile(preset.id, this.profile.overlayOpacity);
    MacPreferences.saveInputProfile(this.context(), this.profile);
    this.persistControls({
      barOpacity: this.controlState.barOpacity,
      x: this.controlState.x,
      y: this.controlState.y,
      expanded: this.controlState.expanded,
      controlsVisible: true,
      windowSwipe: this.controlState.windowSwipe,
      touchpadMode: this.controlState.touchpadMode
    });
    this.presetsExpanded = false;
  }

  private focusDesktop(): void {
    if (!this.active || this.editMode || this.settingsOpen || this.videoOpen) { return; }
    const focus = this.getUIContext().getFocusController();
    focus.requestFocus(this.keyboardBarOpen ? 'mac-ime-field' : 'mac-session-panel');
  }

  private toggleIme(): void {
    this.releaseAllInputs();
    this.keyboardBarOpen = !this.keyboardBarOpen;
    this.composing = false;
    setTimeout(() => { if (this.visible) { this.focusDesktop(); } }, 80);
  }

  private canSwitchWindow(): boolean {
    return this.controlState.windowSwipe !== 0 && this.visible && this.active && this.hostForeground &&
      this.sessionRunning && this.macos && this.on && (this.nativePanel || !!this.pixels) &&
      !this.editMode && !this.settingsOpen && !this.videoOpen && !this.keyboardBarOpen &&
      !this.shouldShowBootOverlay();
  }

  private switchWindow(next: boolean): void {
    if (!this.canSwitchWindow() || this.lastPointerButtons !== 0) { return; }
    try {
      if (!this.context().windowStage.getMainWindowSync().isFocused()) { return; }
    } catch (_) { return; }
    this.flushDrag();
    this.panel.switchWindow(this.controlState.windowSwipe, next);
  }

  private seenKeyboard: boolean = false;

  private physicalKey(event: KeyEvent): boolean {
    if (!this.active || !this.sessionRunning || !this.macos || this.keyboardBarOpen || this.settingsOpen || this.editMode ||
        (!this.nativePanel && !this.pixels) || !this.on ||
        (event.type !== KeyType.Down && event.type !== KeyType.Up)) { return false; }
    if (!this.seenKeyboard) { this.seenKeyboard = true; hilog.info(0x1200, 'IHarmony', 'OHOS panel keyboard connected'); }
    this.flushDrag();
    return this.panel.key(event.keyCode, event.type === KeyType.Down);
  }

  private sendImeText(text: string): void {
    this.flushDrag();
    if (/[^ -~]/.test(text)) {
      this.releaseAllInputs();
      this.panel.commitText(text);
      return;
    }
    for (let i = 0; i < text.length; ++i) {
      const mapped = asciiToHid(text.charAt(i));
      if (!mapped) { continue; }
      if (mapped.shift) {
        this.panel.tapCombo([HID_LSHIFT, mapped.usage]);
      } else {
        this.panel.tapCombo([mapped.usage]);
      }
    }
  }

  private accessoryKeys(): QuickAccessoryKey[] {
    if (!this.profile.accessory) { return QUICK_ACCESSORY_KEYS; }
    return this.profile.accessory.map((code: number): QuickAccessoryKey => {
      return { label: keyName(code), usage: code, lockable: code >= 224 && code <= 231 };
    });
  }

  private editAccessory(codes: number[]): void {
    const next = cloneInputProfile(this.profile);
    next.accessory = codes;
    this.profile = next;
  }

  private draftChanged(value: string, preview?: PreviewText): void {
    this.composing = !!preview?.value;
    this.imeDraft = value;
    if (!this.directIme || !this.keyboardBarOpen || !this.active || !value || this.composing) { return; }
    this.sendImeText(value);
    this.imeDraft = '';
    this.imeController.deleteText();
  }

  private toggleAccessoryKey(item: QuickAccessoryKey): void {
    this.flushDrag();
    if (item.lockable) {
      const active = this.lockedAccessoryUsages.includes(item.usage);
      if (active) {
        this.lockedAccessoryUsages = this.lockedAccessoryUsages.filter((u: number) => u !== item.usage);
        this.panel.keyUsage(item.usage, false);
      } else {
        this.lockedAccessoryUsages = this.lockedAccessoryUsages.concat([item.usage]);
        this.panel.keyUsage(item.usage, true);
      }
    } else {
      this.panel.tapCombo([item.usage]);
    }
  }

  @Builder
  private sessionSettingsPopover() {
    Scroll() {
      Column({ space: 14 }) {
        Row() {
          Text('会话设置').fontSize(18).fontWeight(FontWeight.Bold).fontColor($r('app.color.mac_text')).layoutWeight(1)
          Button('完成', { type: ButtonType.Capsule }).height(32).fontSize(12).padding({ left: 14, right: 14 })
            .backgroundColor($r('app.color.mac_selected')).fontColor($r('app.color.mac_accent'))
            .onClick(() => { this.settingsOpen = false; })
        }.width('100%')

        HostWifiInfo()

        Row({ space: 12 }) {
          Column({ space: 3 }) {
            Text('网页视频').fontSize(14).fontWeight(FontWeight.Medium).fontColor($r('app.color.mac_text'))
            Text('使用鸿蒙浏览内核，登录状态与 Safari 独立。')
              .fontSize(12).fontColor($r('app.color.mac_muted'))
          }.alignItems(HorizontalAlign.Start).layoutWeight(1)
          Button('打开').height(32).fontSize(13).backgroundColor($r('app.color.mac_accent_fill'))
            .onClick(() => {
              this.releaseAllInputs();
              this.keyboardBarOpen = false;
              this.settingsOpen = false;
              this.videoOpen = true;
            })
        }.width('100%')

        Column({ space: 6 }) {
          Row({ space: 10 }) {
            Text('窗口亮度').fontSize(13).fontWeight(FontWeight.Medium)
              .fontColor($r('app.color.mac_text')).layoutWeight(1)
            Text(this.brightnessDrag >= 0 ? this.brightnessDrag + '%' :
              (this.windowLevel < 0 ? '跟随系统' : this.windowLevel + '%'))
              .fontSize(12).fontColor($r('app.color.mac_muted'))
            Button('恢复系统亮度').height(28).fontSize(12).padding({ left: 10, right: 10 })
              .backgroundColor($r('app.color.mac_selected')).fontColor($r('app.color.mac_accent'))
              .onClick(() => { this.brightnessDrag = -1; void sessionBrightness.set(-1); })
          }.width('100%')
          Slider({ value: this.brightnessDrag >= 0 ? this.brightnessDrag :
            (this.windowLevel < 0 ? 50 : this.windowLevel), min: 5, max: 100, step: 1 })
            .selectedColor($r('app.color.mac_accent'))
            .onChange((value: number, mode: SliderChangeMode) => {
              this.brightnessDrag = Math.round(value);
              if (mode === SliderChangeMode.End || mode === SliderChangeMode.Click) {
                void sessionBrightness.set(value);
                this.brightnessDrag = -1;
              }
            })
          Text(this.brightnessError ? '未能调整窗口亮度，请使用鸿蒙控制中心。' :
            '仅当前台窗口获得焦点时生效，离开桌面后恢复。')
            .fontSize(11.5).fontColor($r('app.color.mac_muted')).width('100%')
        }.width('100%')

        Column({ space: 8 }) {
          Text('三指左右滑动').fontSize(13).fontWeight(FontWeight.Medium)
            .fontColor($r('app.color.mac_text')).width('100%')
          Row({ space: 4 }) {
            ForEach(['关闭', '全屏与桌面', '应用', '应用内窗口'], (title: string, idx: number) => {
              Button(title, { type: ButtonType.Normal })
                .height(30).fontSize(12).borderRadius(7).padding({ left: 2, right: 2 })
                .layoutWeight(idx === 0 || idx === 2 ? 1 : 1.9)
                .backgroundColor(this.controlState.windowSwipe === idx ?
                  $r('app.color.mac_accent_fill') : $r('app.color.mac_surface_alt'))
                .fontColor(this.controlState.windowSwipe === idx ?
                  $r('app.color.mac_on_accent') : $r('app.color.mac_text'))
                .onClick(() => {
                  this.controlState.windowSwipe = idx;
                  MacPreferences.saveSessionControl(this.context(), this.controlState);
                })
            }, (title: string) => title)
          }.width('100%')
          if (this.controlState.windowSwipe !== 0) {
            Text(this.controlState.windowSwipe === 1 ?
              '在桌面上三指左滑进入右侧空间，右滑返回。需先打开全屏窗口或另一个桌面。' :
              (this.controlState.windowSwipe === 2 ? '三指左右滑动切换 macOS 应用。' : '三指左右滑动切换当前应用的窗口。'))
              .fontSize(11.5).fontColor($r('app.color.mac_muted')).width('100%')
            Text('若实体触控板的三指手势由鸿蒙接管，可在悬浮栏上双指横滑，或点按左右箭头。')
              .fontSize(11.5).fontColor($r('app.color.mac_muted')).width('100%')
          }
        }.width('100%')

        // Performance HUD mode
        Column({ space: 8 }) {
          Row() {
            Text('性能监控浮层 (HUD)').fontSize(13).fontWeight(FontWeight.Medium)
              .fontColor($r('app.color.mac_text')).layoutWeight(1)
            Row({ space: 4 }) {
              ForEach(['关', '简', '详'], (label: string, idx: number) => {
                Button(label, { type: ButtonType.Normal })
                  .height(28).fontSize(12).borderRadius(7).padding({ left: 10, right: 10 })
                  .backgroundColor(this.hudMode === idx ? $r('app.color.mac_accent_fill') : $r('app.color.mac_surface_alt'))
                  .fontColor(this.hudMode === idx ? $r('app.color.mac_on_accent') : $r('app.color.mac_text'))
                  .onClick(() => {
                    this.persistLaunchPrefs({
                      nativePac: this.launchPrefs.nativePac,
                      uiTestProfile: this.launchPrefs.uiTestProfile,
                      hudMode: idx,
                      hudTransparency: this.launchPrefs.hudTransparency,
                      hudX: this.launchPrefs.hudX,
                      hudY: this.launchPrefs.hudY
                    });
                  })
              }, (label: string) => label)
            }
          }.width('100%')
        }

        Divider().strokeWidth(0.5).color($r('app.color.mac_border'))

        Column({ space: 6 }) {
          Row() {
            Text('控制栏不透明度').fontSize(12.5).fontColor($r('app.color.mac_text')).layoutWeight(1)
            Text(this.controlState.barOpacity + '%').fontSize(12).fontFamily('monospace')
              .fontColor($r('app.color.mac_muted'))
          }.width('100%')
          Slider({ value: this.controlState.barOpacity, min: 20, max: 100, step: 1 })
            .selectedColor($r('app.color.mac_accent'))
            .onChange((value: number, mode: SliderChangeMode) => {
              this.controlState.barOpacity = Math.round(value);
              if (mode === SliderChangeMode.End || mode === SliderChangeMode.Click) {
                MacPreferences.saveSessionControl(this.context(), this.controlState);
              }
            })
          Text('拖动控制栏可调整位置，轻点箭头可收起或展开。')
            .fontSize(11.5).fontColor($r('app.color.mac_muted')).width('100%')
        }.width('100%')

        // Virtual keys & presets
        Column({ space: 10 }) {
          Button('自定义按键布局', { type: ButtonType.Normal })
            .width('100%').height(40).borderRadius(12).fontSize(14).fontWeight(FontWeight.Medium)
            .backgroundColor($r('app.color.mac_accent_fill')).fontColor($r('app.color.mac_on_accent'))
            .onClick(() => { this.beginLayoutEdit(); })
          Text('添加单键、组合键、鼠标键或方向盘，拖动调整位置。')
            .fontSize(11.5).fontColor($r('app.color.mac_muted')).width('100%')

          Row() {
            Text('按键透明度').fontSize(12.5).fontColor($r('app.color.mac_text')).layoutWeight(1)
            Text(this.profile.overlayOpacity + '%').fontSize(12).fontFamily('monospace')
              .fontColor($r('app.color.mac_muted'))
          }.width('100%')
          Slider({ value: this.profile.overlayOpacity, min: 20, max: 100, step: 1 })
            .selectedColor($r('app.color.mac_accent'))
            .onChange((val: number) => {
              const next = cloneInputProfile(this.profile);
              next.overlayOpacity = Math.round(val);
              this.profile = next;
            })
            .onTouch((event: TouchEvent) => {
              if (event.type === TouchType.Up) { MacPreferences.saveInputProfile(this.context(), this.profile); }
            })

          Button(this.presetsExpanded ? '收起预设布局' : '切换预设布局（' + this.profile.name + '）', { type: ButtonType.Normal })
            .width('100%').height(36).borderRadius(10).fontSize(12.5)
            .backgroundColor($r('app.color.mac_surface_alt')).fontColor($r('app.color.mac_text'))
            .onClick(() => { this.presetsExpanded = !this.presetsExpanded; })

          if (this.presetsExpanded) {
            Column({ space: 6 }) {
              ForEach(MAC_INPUT_PRESETS, (preset: PresetDescriptor) => {
                Button({ type: ButtonType.Normal }) {
                  Column({ space: 2 }) {
                    Text(preset.name).fontSize(13).fontWeight(FontWeight.Medium)
                      .fontColor(this.profile.id === preset.id ? $r('app.color.mac_accent') : $r('app.color.mac_text'))
                    Text(preset.description).fontSize(11).fontColor($r('app.color.mac_muted')).maxLines(2)
                  }.width('100%').alignItems(HorizontalAlign.Start)
                }
                .width('100%').padding(10).borderRadius(10)
                .backgroundColor(this.profile.id === preset.id ? $r('app.color.mac_selected') : $r('app.color.mac_surface_alt'))
                .onClick(() => { this.applyPreset(preset); })
              }, (preset: PresetDescriptor) => preset.id)
            }.width('100%')
          }
        }.width('100%')

        Divider().strokeWidth(0.5).color($r('app.color.mac_border'))

        // Session power & recovery actions
        Column({ space: 8 }) {
          Row({ space: 8 }) {
            Button('释放卡键', { type: ButtonType.Normal })
              .layoutWeight(1).height(36).borderRadius(10).fontSize(12.5)
              .backgroundColor($r('app.color.mac_surface_alt')).fontColor($r('app.color.mac_text'))
              .onClick(() => { this.releaseAllInputs(); })
            Button('返回主界面', { type: ButtonType.Normal })
              .layoutWeight(1).height(36).borderRadius(10).fontSize(12.5)
              .backgroundColor($r('app.color.mac_selected')).fontColor($r('app.color.mac_accent'))
              .onClick(() => {
                this.settingsOpen = false;
                this.releaseAllInputs();
                MacRuntimeManager.returnToLauncher();
              })
          }.width('100%')
          Button('停止 macOS 会话', { type: ButtonType.Normal })
            .width('100%').height(38).borderRadius(10).fontSize(13).fontWeight(FontWeight.Medium)
            .backgroundColor($r('app.color.mac_danger_bg')).fontColor($r('app.color.mac_danger'))
            .onClick(() => {
              this.settingsOpen = false;
              this.releaseAllInputs();
              MacRuntimeManager.stop();
            })
        }.width('100%')
      }.width('100%').padding(20).alignItems(HorizontalAlign.Start)
    }
    .width(Math.min(340, Math.max(270, this.viewWidth - 28)))
    .constraintSize({ maxHeight: Math.max(320, this.viewHeight - 90) })
    .borderRadius(20)
    .backgroundColor($r('app.color.mac_overlay'))
    .backgroundBlurStyle(BlurStyle.COMPONENT_REGULAR)
    .border({ width: 0.6, color: $r('app.color.mac_glass_border') })
    .shadow({ radius: 24, color: '#40000000', offsetY: 8 })
    .position({ x: '100%', y: 64 })
    .translate({ x: -(Math.min(340, Math.max(270, this.viewWidth - 28)) + 14) })
    .hitTestBehavior(HitTestMode.Default)
    .zIndex(100)
  }

  @Builder
  private quickKeyboardAccessoryBar() {
    Column({ space: 8 }) {
      Row({ space: 6 }) {
        TextInput({ text: this.imeDraft, controller: this.imeController,
          placeholder: this.directIme ? '直接输入，选词后上屏' : '输入中文或英文，回车发送' })
          .id('mac-ime-field').maxLength(4096).enablePreviewText(true)
          .layoutWeight(1).height(36).fontSize(13).borderRadius(10)
          .backgroundColor($r('app.color.mac_input')).fontColor($r('app.color.mac_text'))
          .placeholderColor($r('app.color.mac_muted'))
          .enterKeyType(EnterKeyType.Send)
          .onChange((val: string, preview?: PreviewText) => { this.draftChanged(val, preview); })
          .onKeyPreIme((event: KeyEvent): boolean => {
            if (!this.directIme || this.composing || this.imeDraft.length > 0 ||
              ![2012, 2013, 2014, 2015, 2049, 2055, 2070, 2071, 2081, 2082].includes(event.keyCode)) { return false; }
            this.flushDrag();
            return this.panel.key(event.keyCode, event.type === KeyType.Down);
          })
          .onSubmit(() => {
            if (this.imeDraft.length > 0) {
              this.sendImeText(this.imeDraft);
              this.imeDraft = '';
            }
            this.flushDrag();
            this.panel.tapCombo([HID_ENTER]);
          })
        Button(this.directIme ? '直输' : '整段', { type: ButtonType.Normal })
          .height(36).fontSize(12).borderRadius(10).padding({ left: 10, right: 10 })
          .backgroundColor($r('app.color.mac_selected')).fontColor($r('app.color.mac_accent'))
          .enabled(!this.composing && !this.imeDraft)
          .onClick(() => { this.directIme = !this.directIme; this.focusDesktop(); })
        if (!this.directIme) {
        Button('发送', { type: ButtonType.Normal }).height(36).fontSize(12).borderRadius(10)
          .padding({ left: 12, right: 12 })
          .backgroundColor($r('app.color.mac_accent_fill')).fontColor($r('app.color.mac_on_accent'))
          .onClick(() => {
            if (this.imeDraft.length > 0) {
              this.sendImeText(this.imeDraft);
              this.imeDraft = '';
            }
          })
        }
        Button('收起', { type: ButtonType.Normal }).height(36).fontSize(12).borderRadius(10)
          .padding({ left: 10, right: 10 })
          .backgroundColor($r('app.color.mac_surface_alt')).fontColor($r('app.color.mac_text'))
          .onClick(() => { this.toggleIme(); })
      }.width('100%')

      Scroll() {
        Row({ space: 6 }) {
          ForEach(this.accessoryKeys(), (item: QuickAccessoryKey) => {
            Button(item.label, { type: ButtonType.Normal })
              .height(32).fontSize(12.5).fontWeight(FontWeight.Medium).borderRadius(8)
              .padding({ left: 11, right: 11 })
              .backgroundColor(this.lockedAccessoryUsages.includes(item.usage) ?
                $r('app.color.mac_accent_fill') : $r('app.color.mac_surface_alt'))
              .fontColor(this.lockedAccessoryUsages.includes(item.usage) ?
                $r('app.color.mac_on_accent') : $r('app.color.mac_text'))
              .onClick(() => { this.toggleAccessoryKey(item); })
          }, (item: QuickAccessoryKey) => item.label + ':' + item.usage)
        }
      }.width('100%').scrollable(ScrollDirection.Horizontal).scrollBar(BarState.Off)
    }
    .width('94%').constraintSize({ maxWidth: 680 }).padding(10).borderRadius(16)
    .backgroundColor($r('app.color.mac_overlay'))
    .backgroundBlurStyle(BlurStyle.COMPONENT_REGULAR)
    .border({ width: 0.6, color: $r('app.color.mac_glass_border') })
    .shadow({ radius: 20, color: '#45000000', offsetY: 6 })
    .position({ x: '50%', y: '100%' }).translate({ x: '-50%', y: -102 })
    .hitTestBehavior(HitTestMode.Default)
    .zIndex(90)
  }

  private shouldShowBootOverlay(): boolean {
    const waitingForFinder = this.sessionMode === 'macos-native-full-desktop' && this.bootStage < 4;
    return !this.sessionRunning || (!this.bootDismissed && (!this.hasFirstFrame || waitingForFinder));
  }

  build() {
    Stack({ alignContent: Alignment.Center }) {
      // Surface registration must precede the native process running event.
      if (this.macos) {
        XComponent({ id: 'mac-vulkan-panel', type: XComponentType.SURFACE, controller: this.panelSurface })
          .width(this.surfacePixels + 'px').height(this.surfacePixels * 2 / 3 + 'px')
          .constraintSize({ minWidth: this.surfacePixels + 'px', minHeight: this.surfacePixels * 2 / 3 + 'px' })
          .scale({ x: this.presentationScale(), y: this.presentationScale() })
          .hitTestBehavior(HitTestMode.None)
          .id('mac-session-panel')
          .focusable(this.active && this.sessionRunning && !this.videoOpen)
          .defaultFocus(this.active && this.sessionRunning)
          .onKeyPreIme((event: KeyEvent): boolean => this.physicalKey(event))
          .onKeyEvent((event: KeyEvent): boolean => this.physicalKey(event))
          .onBlur(() => { this.releaseAllInputs(); })
          .onLoad(() => { setPanelSurface(this.panelSurface.getXComponentSurfaceId()); })
          .onDestroy(() => { setPanelSurface('0'); })
      }
      if (this.pixels && this.on && !this.nativePanel) {
        Image(this.pixels)
          .width(this.panelWidth())
          .height(this.panelHeight())
          .objectFit(ImageFit.Fill)
          .draggable(false)
      } else if (!this.shouldShowBootOverlay() && (!this.nativePanel || !this.on)) {
        Column({ space: 10 }) {
          Text(!this.sessionRunning ? 'macOS 会话尚未运行' :
            (this.on ? '正在等待 macOS 画面刷新…' : 'macOS 显示器已休眠'))
            .fontSize(16).fontWeight(FontWeight.Medium).fontColor('#DFE3E9')
          if (this.sessionRunning && !this.on && this.macos) {
            Button('唤醒显示器', { type: ButtonType.Capsule }).height(38).fontSize(13)
              .padding({ left: 20, right: 20 })
              .backgroundColor($r('app.color.mac_accent_fill')).fontColor($r('app.color.mac_on_accent'))
              .onClick(() => { this.panel.wakeDisplay(); })
          }
          Button('返回主界面', { type: ButtonType.Capsule }).height(38).fontSize(13)
            .padding({ left: 20, right: 20 })
            .backgroundColor($r('app.color.mac_accent_fill')).fontColor($r('app.color.mac_on_accent'))
            .onClick(() => { MacRuntimeManager.returnToLauncher(); })
        }
        .zIndex(10)
      }

      // Layer 1 & 2: HSL-style Virtual Input Overlay + Draggable Collapsible Floating Control Bar
      VirtualInputOverlay({
        profile: this.profile,
        controlsVisible: this.controlState.controlsVisible,
        touchpadMode: this.controlState.touchpadMode,
        editMode: this.editMode,
        selectedElementId: this.selectedElementId,
        controlBarX: this.controlState.x,
        controlBarOpacity: this.controlState.barOpacity,
        controlBarY: this.controlState.y,
        controlBarExpanded: this.controlState.expanded,
        keyboardBarVisible: this.keyboardBarOpen,
        swipeEnabled: this.canSwitchWindow(),
        onWindowSwitch: (next: boolean) => { this.switchWindow(next); },
        panelOffsetX: this.panelOffsetX(),
        panelOffsetY: this.panelOffsetY(),
        panelWidth: this.panelWidth(),
        panelHeight: this.panelHeight(),
        windowExpanded: this.windowExpanded,
        onControlBarPositionChange: (x: number, y: number) => {
          this.persistControls({
            barOpacity: this.controlState.barOpacity,
            x: x, y: y, expanded: this.controlState.expanded,
            controlsVisible: this.controlState.controlsVisible,
            windowSwipe: this.controlState.windowSwipe,
            touchpadMode: this.controlState.touchpadMode
          });
        },
        onControlBarExpandedChange: (expanded: boolean) => {
          this.persistControls({
            barOpacity: this.controlState.barOpacity,
            x: this.controlState.x, y: this.controlState.y, expanded: expanded,
            controlsVisible: this.controlState.controlsVisible,
            windowSwipe: this.controlState.windowSwipe,
            touchpadMode: this.controlState.touchpadMode
          });
        },
        onReturnToLauncher: () => {
          this.releaseAllInputs();
          MacRuntimeManager.returnToLauncher();
        },
        onToggleSettings: () => {
          if (!this.editMode) { this.settingsOpen = !this.settingsOpen; }
        },
        onControlsVisibleChange: (visible: boolean) => {
          // The hidden overlay can no longer deliver key or pointer Up.
          if (!visible) { this.releaseAllInputs(); }
          this.persistControls({
            barOpacity: this.controlState.barOpacity,
            x: this.controlState.x, y: this.controlState.y,
            expanded: this.controlState.expanded,
            controlsVisible: visible,
            windowSwipe: this.controlState.windowSwipe,
            touchpadMode: this.controlState.touchpadMode
          });
        },
        onTouchpadModeChange: (enabled: boolean) => {
          this.persistControls({
            barOpacity: this.controlState.barOpacity,
            x: this.controlState.x, y: this.controlState.y,
            expanded: this.controlState.expanded,
            controlsVisible: this.controlState.controlsVisible,
            windowSwipe: this.controlState.windowSwipe,
            touchpadMode: enabled
          });
        },
        onToggleKeyboard: () => {
          this.toggleIme();
        },
        onToggleWindowSize: () => { this.requestFullscreen(!this.windowExpanded); },
        onPointer: (buttons: number, nx: number, ny: number) => {
          const pressed = buttons !== 0 && this.lastPointerButtons === 0;
          if (pressed && this.active && this.macos && !this.keyboardBarOpen) {
            this.getUIContext().getFocusController().requestFocus('mac-session-panel');
          }
          this.forwardPointer(buttons, nx, ny);
        },
        onWheel: (buttons: number, nx: number, ny: number, dx: number, dy: number) => {
          if (!this.active || !this.sessionRunning || !this.macos || !this.on ||
              this.settingsOpen || this.videoOpen || this.shouldShowBootOverlay()) { return; }
          this.flushDrag();
          this.lastPointerX = nx;
          this.lastPointerY = ny;
          this.panel.wheel(buttons, nx, ny, dx, dy);
        },
        onKeyUsage: (usage: number, down: boolean) => {
          this.flushDrag();
          this.panel.keyUsage(usage, down);
        },
        onCombo: (usages: number[]) => {
          this.flushDrag();
          this.panel.tapCombo(usages);
        },
        onElementMove: (id: string, x: number, y: number) => { this.moveElement(id, x, y); },
        onElementSelect: (id: string) => { this.selectedElementId = id; },
        onGuestInteract: () => {
          if (this.settingsOpen) { this.settingsOpen = false; }
        }
      })

      // Layer 4: Draggable Performance HUD
      PerformanceHud({
        viewportWidth: this.viewWidth,
        viewportHeight: this.viewHeight,
        posX: this.launchPrefs.hudX,
        posY: this.launchPrefs.hudY,
        onPositionChange: (x: number, y: number) => {
          this.persistLaunchPrefs({
            nativePac: this.launchPrefs.nativePac,
            uiTestProfile: this.launchPrefs.uiTestProfile,
            hudMode: this.launchPrefs.hudMode,
            hudTransparency: this.launchPrefs.hudTransparency,
            hudX: x,
            hudY: y
          });
        }
      })

      // Layer 5: Quick Keyboard Accessory Bar
      if (this.keyboardBarOpen && !this.editMode) {
        this.quickKeyboardAccessoryBar()
      }

      // Layer 6: Session Settings Popover
      if (this.settingsOpen && !this.editMode) {
        this.sessionSettingsPopover()
      }

      // Layer 7: Layout Editor Top Bar
      if (this.editMode) {
        Column() {
          InputLayoutEditor({
            profile: this.profile,
            selectedId: this.selectedElementId,
            onScale: (id: string, delta: number) => { this.scaleElement(id, delta); },
            onAccessory: (codes: number[]) => { this.editAccessory(codes); },
            onChangeKey: (element: ControlElement) => { this.changeControl(element); },
            onAdd: (kind: ControlElementKind) => { this.addControl(kind); },
            onDelete: (id: string) => { this.deleteControl(id); },
            onSave: () => { this.saveLayoutEdit(); },
            onCancel: () => { this.cancelLayoutEdit(); }
          })
        }
        .width('100%').position({ x: 0, y: 64 }).alignItems(HorizontalAlign.Center)
        .hitTestBehavior(HitTestMode.Transparent).zIndex(120)
      }

      if (this.videoOpen && this.active && this.sessionRunning) {
        VideoBrowser({
          onClose: () => {
            this.videoOpen = false;
            setTimeout(() => { if (this.visible) { this.focusDesktop(); } }, 80);
          }
        }).zIndex(125)
      }

      // Layer 8: HSL-style Boot Screen Overlay
      if (this.shouldShowBootOverlay()) {
        MacBootScreen({
          onReturnToLauncher: () => { MacRuntimeManager.returnToLauncher(); },
          onShowCanvas: () => { this.bootDismissed = true; },
          onCancelBoot: () => {
            MacRuntimeManager.stop();
            MacRuntimeManager.returnToLauncher();
          }
        }).zIndex(130)
      }
    }
    .width('100%').height('100%').backgroundColor('#101114')
    .onSizeChange((_oldSize: SizeOptions, newSize: SizeOptions) => {
      this.viewWidth = Number(newSize.width);
      this.viewHeight = Number(newSize.height);
    })
  }
}
