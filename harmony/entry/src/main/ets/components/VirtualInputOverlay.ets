// SPDX-License-Identifier: GPL-3.0-or-later
import { ControlElement, ControlElementKind, InputProfile } from '../model/MacModels';

import { MacWindowSwipe } from '../input/MacWindowSwipe';
import { keyName } from '../input/MacInputPresets';

const LONG_PRESS_LOCK_MS: number = 400;
const DOUBLE_TAP_MS: number = 300;
const TWO_FINGER_TAP_MS: number = 250;
const TAP_MOVE_THRESHOLD: number = 8;

@Component
struct SessionToolbarButton {
  @Prop symbol: Resource;
  @Prop highlighted: boolean = false;
  @Prop label: string;
  onTap: () => void = () => {};

  build() {
    Button({ type: ButtonType.Circle }) {
      Stack({ alignContent: Alignment.Center }) {
        SymbolGlyph(this.symbol).fontSize(16)
          .fontColor([this.highlighted ? $r('app.color.mac_accent') : $r('app.color.mac_text')])
          .translate({ y: this.highlighted ? -2 : 0 })
        if (this.highlighted) {
          Circle({ width: 4, height: 4 }).fill($r('app.color.mac_accent'))
            .position({ x: '50%', y: 27 }).translate({ x: '-50%' })
        }
      }.width(36).height(36)
    }
    .width(36).height(36).focusable(false)
    .backgroundColor(this.highlighted ? $r('app.color.mac_selected') : Color.Transparent)
    .accessibilityText(this.label)
    .hitTestBehavior(HitTestMode.Default)
    .onClick(() => { this.onTap(); })
  }
}

@Component
export struct VirtualInputOverlay {
  @Prop profile: InputProfile;
  @Prop controlsVisible: boolean = false;
  @Prop touchpadMode: boolean = true;
  @Prop @Watch('resetWindowSwipe') swipeEnabled: boolean = false;
  private windowSwipe: MacWindowSwipe = new MacWindowSwipe();
  onWindowSwitch: (next: boolean) => void = () => {};
  @Prop editMode: boolean = false;
  @Prop selectedElementId: string = '';
  @Prop controlBarX: number = 0.5;
  @Prop controlBarY: number = 0.0;
  @Prop controlBarOpacity: number = 100;
  @State private movingBar: boolean = false;
  @State private dragX: number = 0;
  @State private dragY: number = 0;
  @Prop @Watch('revealHandle') controlBarExpanded: boolean = true;
  @Prop keyboardBarVisible: boolean = false;
  @Prop panelOffsetX: number = 0;
  @Prop panelOffsetY: number = 0;
  @Prop panelWidth: number = 1;
  @Prop panelHeight: number = 1;
  @Prop @Watch('revealHandle') windowExpanded: boolean = false;

  onControlBarPositionChange: (x: number, y: number) => void = () => {};
  onControlBarExpandedChange: (expanded: boolean) => void = () => {};
  onReturnToLauncher: () => void = () => {};
  onToggleSettings: () => void = () => {};
  onControlsVisibleChange: (visible: boolean) => void = () => {};
  onTouchpadModeChange: (enabled: boolean) => void = () => {};
  onToggleKeyboard: () => void = () => {};
  onToggleWindowSize: () => void = () => {};
  onPointer: (buttons: number, normX: number, normY: number) => void = () => {};
  onWheel: (buttons: number, normX: number, normY: number, dx: number, dy: number) => void = () => {};
  onKeyUsage: (usage: number, down: boolean) => void = () => {};
  onCombo: (usages: number[]) => void = () => {};
  onElementMove: (id: string, x: number, y: number) => void = () => {};
  onElementSelect: (id: string) => void = () => {};
  onGuestInteract: () => void = () => {};

  @State private overlayW: number = 0;
  @State private overlayH: number = 0;
  @State private handleHidden: boolean = false;
  private hideTimer: number = -1;
  @State private cursorNormX: number = 0.5;
  @State private cursorNormY: number = 0.5;
  @State private virtualCursorVisible: boolean = false;
  @State private pressedIds: string[] = [];
  @State private lockedIds: string[] = [];
  @State private activeDpadDirs: Record<string, number> = {};

  private barDragStartX: number = 0;
  private barDragStartY: number = 0;
  private elementDragOriginX: number = 0;
  private elementDragOriginY: number = 0;
  private toggleDownAt: Map<string, number> = new Map<string, number>();

  // Pointer & mouse button ref-counting so virtual mouse buttons + touchpad never fight.
  private touchpadButtons: number = 0;
  private virtualButtons: number = 0;
  private physicalButtons: number = 0;
  private directTouchId: number = -1;

  // Touchpad state machine (mirrors HSL DesktopLayer / VirtualInputOverlay).
  private tpPrimaryId: number = -1;
  private tpDownAt: number = 0;
  private tpDownX: number = 0;
  private tpDownY: number = 0;
  private tpLastX: number = 0;
  private tpLastY: number = 0;
  private tpMoved: boolean = false;
  private tpDragging: boolean = false;
  private tpLastTapAt: number = 0;
  private tpTwoFingerActive: boolean = false;
  private tpTwoFingerStartAt: number = 0;
  private tpTwoFingerMoved: boolean = false;
  private tpTapDrag: boolean = false;
  private tpScrolling: boolean = false;
  private tpSecondaryId: number = -1;
  private tpSecondDownX: number = 0;
  private tpSecondDownY: number = 0;
  private tpActiveTouchIds: Set<number> = new Set<number>();

  private combinedButtons(): number {
    return (this.touchpadButtons | this.virtualButtons | this.physicalButtons) & 7;
  }

  private emitPointer(): void {
    this.onPointer(this.combinedButtons(), this.cursorNormX, this.cursorNormY);
  }

  private clamp01(value: number): number {
    return Math.max(0, Math.min(1, value));
  }

  private isPressed(id: string): boolean {
    return this.pressedIds.includes(id);
  }

  private isLocked(id: string): boolean {
    return this.lockedIds.includes(id);
  }

  private markPressed(id: string, down: boolean): void {
    if (down) {
      if (!this.pressedIds.includes(id)) { this.pressedIds = this.pressedIds.concat([id]); }
    } else {
      this.pressedIds = this.pressedIds.filter((item: string) => item !== id);
    }
  }

  private markLocked(id: string, locked: boolean): void {
    if (locked) {
      if (!this.lockedIds.includes(id)) { this.lockedIds = this.lockedIds.concat([id]); }
    } else {
      this.lockedIds = this.lockedIds.filter((item: string) => item !== id);
    }
  }

  private releaseLockedKeys(): void {
    this.lockedIds.forEach((id: string) => {
      const el = this.profile.elements.find((item: ControlElement) => item.id === id);
      if (el && el.usages.length > 0) { this.onKeyUsage(el.usages[0], false); }
    });
    this.lockedIds = [];
    this.pressedIds = [];
    this.activeDpadDirs = {};
    this.toggleDownAt.clear();
    this.windowSwipe.reset();
    this.virtualButtons = 0;
    this.physicalButtons = 0;
    this.directTouchId = -1;
    this.resetTouchpad();
  }

  private resetTouchpad(): void {
    this.touchpadButtons = 0;
    this.tpPrimaryId = -1;
    this.tpSecondaryId = -1;
    this.tpLastTapAt = 0;
    this.tpDragging = false;
    this.tpTapDrag = false;
    this.tpTwoFingerActive = false;
    this.tpActiveTouchIds.clear();
  }

  // Leave the whole guest surface available in immersive mode, including
  // the menu bar beneath the collapsed handle. A tap also wakes the handle.
  private revealHandle(): void {
    if (this.hideTimer >= 0) {
      clearTimeout(this.hideTimer);
      this.hideTimer = -1;
    }
    this.handleHidden = false;
    if (this.windowExpanded && !this.controlBarExpanded) {
      this.hideTimer = setTimeout(() => {
        this.hideTimer = -1;
        this.handleHidden = true;
      }, 3000);
    }
  }

  aboutToAppear(): void {
    this.revealHandle();
  }

  aboutToDisappear(): void {
    if (this.hideTimer >= 0) { clearTimeout(this.hideTimer); this.hideTimer = -1; }
    this.releaseLockedKeys();
  }

  private resetWindowSwipe(): void {
    this.windowSwipe.reset();
  }

  private barTravelX(): number {
    return Math.max(0, this.overlayW - (this.controlBarExpanded ? (this.swipeEnabled ? 366 : 286) : 44) - 16);
  }

  private barTravelY(): number {
    return Math.max(0, this.overlayH - (this.controlBarExpanded ? 50 : 44) - 20);
  }

  private barPosX(): number {
    return 8 + (this.movingBar ? this.dragX : this.controlBarX) * this.barTravelX();
  }

  private barPosY(): number {
    return 10 + (this.movingBar ? this.dragY : this.controlBarY) * this.barTravelY();
  }

  private moveBar(dx: number, dy: number): void {
    const w = this.barTravelX();
    const h = this.barTravelY();
    this.dragX = w > 0 ? this.clamp01(this.barDragStartX + dx / w) : this.barDragStartX;
    this.dragY = h > 0 ? this.clamp01(this.barDragStartY + dy / h) : this.barDragStartY;
  }

  private viewportScale(): number {
    if (this.overlayW <= 0 || this.overlayH <= 0) { return 1; }
    const longSide = Math.max(this.overlayW, this.overlayH);
    const shortSide = Math.min(this.overlayW, this.overlayH);
    return Math.max(0.85, Math.min(1.35, Math.min(longSide / 960, shortSide / 540)));
  }

  private elemWidth(el: ControlElement): number {
    return Math.round(el.width * el.scale * this.viewportScale());
  }

  private elemHeight(el: ControlElement): number {
    return Math.round(el.height * el.scale * this.viewportScale());
  }

  private elemLeft(el: ControlElement): number {
    const w = this.elemWidth(el);
    return Math.max(4, Math.min(Math.max(4, this.overlayW - w - 4), el.x * this.overlayW - w / 2));
  }

  private elemTop(el: ControlElement): number {
    const h = this.elemHeight(el);
    return Math.max(4, Math.min(Math.max(4, this.overlayH - h - 4), el.y * this.overlayH - h / 2));
  }

  // ---- Background Touchpad / Direct Touch Routing ----

  private toGuestNormX(overlayX: number): number {
    if (this.panelWidth <= 0) { return 0.5; }
    return this.clamp01((overlayX - this.panelOffsetX) / this.panelWidth);
  }

  private toGuestNormY(overlayY: number): number {
    if (this.panelHeight <= 0) { return 0.5; }
    return this.clamp01((overlayY - this.panelOffsetY) / this.panelHeight);
  }

  private checkTwoFingerTap(touch: TouchObject): void {
    if (this.tpTwoFingerMoved) { return; }
    const primary = touch.id === this.tpPrimaryId;
    const dx = touch.x - (primary ? this.tpDownX : this.tpSecondDownX);
    const dy = touch.y - (primary ? this.tpDownY : this.tpSecondDownY);
    if (Math.hypot(dx, dy) > TAP_MOVE_THRESHOLD) { this.tpTwoFingerMoved = true; }
  }

  // As in iDroid #3238, use the midpoint of both contacts. ArkUI gives
  // the complete sample in touches, even when only one contact changed.
  private scrollTouchpad(event: TouchEvent): void {
    if (this.tpSecondaryId < 0) { return; }
    if (this.tpActiveTouchIds.size !== 2) {
      // The remaining finger can cancel a tap, but should never move the pointer.
      for (const touch of event.changedTouches) { this.checkTwoFingerTap(touch); }
      return;
    }
    const first = event.touches.find((p: TouchObject) => p.id === this.tpPrimaryId);
    const second = event.touches.find((p: TouchObject) => p.id === this.tpSecondaryId);
    if (!first || !second) {
      this.tpTwoFingerMoved = true;
      return;
    }
    // Opposing movements can be a pinch with a stationary midpoint.
    this.checkTwoFingerTap(first);
    this.checkTwoFingerTap(second);
    const x = (first.x + second.x) / 2;
    const y = (first.y + second.y) / 2;
    if (!Number.isFinite(x) || !Number.isFinite(y)) {
      this.tpTwoFingerMoved = true;
      return;
    }
    const dx = x - this.tpLastX;
    const dy = y - this.tpLastY;
    if (Math.hypot(dx, dy) < (this.tpScrolling ? 0.5 : 4)) { return; }
    this.tpScrolling = true;
    this.tpTwoFingerMoved = true;
    this.tpLastX = x;
    this.tpLastY = y;
    // PanelConnection sends one wheel unit per 15 axis units. Follow the
    // fingers at 40 vp per wheel unit and leave the guest cursor in place.
    const scale = -15 / 40;
    this.onWheel(this.combinedButtons(), this.cursorNormX, this.cursorNormY, dx * scale, dy * scale);
  }

  private routeTouch(event: TouchEvent): void {
    if (!this.swipeEnabled || this.editMode || (event.source === SourceType.Mouse &&
      event.sourceTool !== SourceTool.TOUCHPAD)) {
      this.handleCanvasTouch(event);
      return;
    }
    // A fresh single contact starts a new sequence even if a previous
    // three-finger gesture lost its final Up during a window transition.
    if (event.type === TouchType.Down && event.touches.length === 1 && this.windowSwipe.active()) {
      this.windowSwipe.reset();
    }
    if (!this.windowSwipe.active()) {
      if (event.type !== TouchType.Down || event.touches.length < 3) {
        this.handleCanvasTouch(event);
        return;
      }
      // A direct-touch press can precede the third finger. Release it
      // without moving the guest pointer or generating a secondary tap.
      const pressed = this.touchpadButtons !== 0;
      this.directTouchId = -1;
      this.resetTouchpad();
      if (pressed) { this.emitPointer(); }
    }
    event.stopPropagation();
    const direction = this.windowSwipe.touch(event);
    if (direction && !this.combinedButtons()) { this.onWindowSwitch(direction > 0); }
  }

  private toolbarScroll(event: AxisEvent): void {
    if (!this.swipeEnabled || this.editMode || this.movingBar || this.combinedButtons()) { return; }
    const direction = this.windowSwipe.toolbarAxis(event);
    if (direction) { this.onWindowSwitch(direction > 0); }
  }

  private handleCanvasTouch(event: TouchEvent): void {
    if (this.editMode) { return; }
    if (event.source === SourceType.Mouse) { return; }
    if (event.type === TouchType.Down && this.windowExpanded && !this.controlBarExpanded) {
      this.revealHandle();
    }
    this.onGuestInteract();

    if (!this.touchpadMode) {
      // Direct touch: 1st finger owns primary pointer; extra fingers do not steal or cancel drag.
      this.virtualCursorVisible = false;
      if (event.type === TouchType.Cancel) {
        this.directTouchId = -1;
        if (this.touchpadButtons) { this.touchpadButtons = 0; this.emitPointer(); }
        return;
      }
      for (const touch of event.changedTouches) {
        if (event.type === TouchType.Down && this.directTouchId < 0) {
          this.directTouchId = touch.id;
        }
        if (touch.id !== this.directTouchId) { continue; }
        this.cursorNormX = this.toGuestNormX(touch.x);
        this.cursorNormY = this.toGuestNormY(touch.y);
        // A finger can jump across the display between taps. Position the
        // macOS pointer before pressing so a drag starts on its new target.
        if (event.type === TouchType.Down && this.combinedButtons() === 0) {
          this.emitPointer();
        }
        if (event.type === TouchType.Down || event.type === TouchType.Move) {
          this.touchpadButtons = 1;
        } else {
          this.touchpadButtons = 0;
          this.directTouchId = -1;
        }
        this.emitPointer();
        break;
      }
      return;
    }

    // A second contact can turn a pending tap-and-drag into a scroll.
    const now = Date.now();
    this.virtualCursorVisible = true;
    if (event.type === TouchType.Cancel) {
      this.resetTouchpad();
      this.emitPointer();
      return;
    }
    if (this.tpTwoFingerActive && event.type === TouchType.Move) {
      this.scrollTouchpad(event);
      return;
    }
    for (const touch of event.changedTouches) {
      if (event.type === TouchType.Down) {
        if (this.tpActiveTouchIds.has(touch.id)) { continue; }
        this.tpActiveTouchIds.add(touch.id);
        if (this.tpActiveTouchIds.size === 1) {
          this.tpPrimaryId = touch.id;
          this.tpDownAt = now;
          this.tpDownX = touch.x;
          this.tpDownY = touch.y;
          this.tpLastX = touch.x;
          this.tpLastY = touch.y;
          this.tpMoved = false;
          this.tpTapDrag = this.tpLastTapAt > 0 && now >= this.tpLastTapAt && now - this.tpLastTapAt <= DOUBLE_TAP_MS;
          this.tpLastTapAt = 0;
        } else if (this.tpTwoFingerActive) {
          // Ignore extra or replacement contacts until every finger lifts.
          this.tpSecondaryId = -1;
          this.tpTwoFingerMoved = true;
        } else {
          this.tpTwoFingerActive = true;
          this.tpTwoFingerStartAt = now;
          this.tpTwoFingerMoved = this.tpMoved;
          this.tpTapDrag = false;
          this.tpScrolling = false;
          this.tpSecondaryId = touch.id;
          this.tpSecondDownX = touch.x;
          this.tpSecondDownY = touch.y;
          this.tpDownX = this.tpLastX;
          this.tpDownY = this.tpLastY;
          this.tpLastX = (this.tpDownX + touch.x) / 2;
          this.tpLastY = (this.tpDownY + touch.y) / 2;
          if (this.tpDragging) {
            this.tpDragging = false;
            this.touchpadButtons = 0;
            this.emitPointer();
          }
        }
      } else if (event.type === TouchType.Move) {
        if (touch.id === this.tpPrimaryId) {
          if (Math.hypot(touch.x - this.tpDownX, touch.y - this.tpDownY) > TAP_MOVE_THRESHOLD) {
            this.tpMoved = true;
          }
          if (this.tpTapDrag) {
            if (!this.tpMoved) { continue; }
            this.tpTapDrag = false;
            this.tpDragging = true;
            this.touchpadButtons = 1;
            this.emitPointer();
          }
          const dx = touch.x - this.tpLastX;
          const dy = touch.y - this.tpLastY;
          this.tpLastX = touch.x;
          this.tpLastY = touch.y;
          if (this.panelWidth > 0 && this.panelHeight > 0) {
            this.cursorNormX = this.clamp01(this.cursorNormX + (dx * 1.15) / this.panelWidth);
            this.cursorNormY = this.clamp01(this.cursorNormY + (dy * 1.15) / this.panelHeight);
            this.emitPointer();
          }
        }
      } else if (event.type === TouchType.Up) {
        if (!this.tpActiveTouchIds.delete(touch.id)) { continue; }
        if (this.tpTwoFingerActive) { this.checkTwoFingerTap(touch); }
        if (this.tpActiveTouchIds.size === 0) {
          if (this.tpTwoFingerActive) {
            if (!this.tpTwoFingerMoved && now - this.tpTwoFingerStartAt <= TWO_FINGER_TAP_MS) {
              // Two-finger quick tap -> right click.
              this.touchpadButtons = 2;
              this.emitPointer();
              this.touchpadButtons = 0;
              this.emitPointer();
            }
          } else if (this.tpDragging) {
            this.tpDragging = false;
            this.touchpadButtons = 0;
            this.emitPointer();
          } else if (!this.tpMoved && (this.tpTapDrag || now - this.tpDownAt <= 260)) {
            // Single-finger tap -> left click.
            this.touchpadButtons = 1;
            this.emitPointer();
            this.touchpadButtons = 0;
            this.emitPointer();
            this.tpLastTapAt = now;
          }
          this.tpPrimaryId = -1;
          this.tpTwoFingerActive = false;
        }
      }
    }
  }

  private handleCanvasAxis(event: AxisEvent): void {
    if (this.editMode || (event.action !== AxisAction.BEGIN && event.action !== AxisAction.UPDATE)) { return; }
    if (event.x < this.panelOffsetX || event.x >= this.panelOffsetX + this.panelWidth ||
        event.y < this.panelOffsetY || event.y >= this.panelOffsetY + this.panelHeight) { return; }
    const dx = event.getHorizontalAxisValue();
    const dy = event.getVerticalAxisValue();
    if (!Number.isFinite(dx) || !Number.isFinite(dy) || (!dx && !dy)) { return; }
    this.onWheel(this.combinedButtons(), this.toGuestNormX(event.x), this.toGuestNormY(event.y), dx, dy);
  }

  private handleCanvasMouse(event: MouseEvent): void {
    if (event.action === MouseAction.CANCEL) {
      this.windowSwipe.reset();
      if (this.physicalButtons) { this.physicalButtons = 0; this.emitPointer(); }
      return;
    }
    if (this.editMode) { return; }
    this.virtualCursorVisible = false;
    this.cursorNormX = this.toGuestNormX(event.x);
    this.cursorNormY = this.toGuestNormY(event.y);
    const button: number = event.button === MouseButton.Left ? 1 :
      event.button === MouseButton.Right ? 2 : event.button === MouseButton.Middle ? 4 : 0;
    if (event.action === MouseAction.Press) {
      if (this.windowExpanded && !this.controlBarExpanded) { this.revealHandle(); }
      this.onGuestInteract();
      this.physicalButtons |= button;
    } else if (event.action === MouseAction.Release) {
      this.physicalButtons &= (7 ^ button);
    }
    this.emitPointer();
  }

  // ---- Virtual Key & D-Pad Handling ----

  private handleElementTouch(el: ControlElement, event: TouchEvent): void {
    event.stopPropagation();
    if (this.editMode) {
      if (event.type === TouchType.Down) { this.onElementSelect(el.id); }
      return;
    }
    this.onGuestInteract();
    if (event.type === TouchType.Down) {
      this.markPressed(el.id, true);
      if (el.kind === ControlElementKind.KEY && el.usages.length > 0) {
        if (el.lockable) {
          this.toggleDownAt.set(el.id, Date.now());
          if (!this.isLocked(el.id)) {
            this.onKeyUsage(el.usages[0], true);
          }
        } else {
          this.onKeyUsage(el.usages[0], true);
        }
      } else if (el.kind === ControlElementKind.MOUSE) {
        this.virtualButtons |= el.mouseButton;
        this.emitPointer();
      } else if (el.kind === ControlElementKind.COMBO) {
        this.onCombo(el.usages);
      }
    } else if (event.type === TouchType.Up || event.type === TouchType.Cancel) {
      // A late Up after hiding the overlay must not re-lock a modifier.
      if (!this.isPressed(el.id)) { return; }
      this.markPressed(el.id, false);
      if (el.kind === ControlElementKind.KEY && el.usages.length > 0) {
        if (el.lockable) {
          const started = this.toggleDownAt.get(el.id) ?? 0;
          this.toggleDownAt.delete(el.id);
          const heldMs = Date.now() - started;
          if (event.type === TouchType.Cancel) {
            this.markLocked(el.id, false);
            this.onKeyUsage(el.usages[0], false);
          } else if (this.isLocked(el.id)) {
            // Second tap unlocks held modifier.
            this.markLocked(el.id, false);
            this.onKeyUsage(el.usages[0], false);
          } else if (heldMs >= LONG_PRESS_LOCK_MS) {
            // Long press locks modifier active!
            this.markLocked(el.id, true);
          } else {
            this.onKeyUsage(el.usages[0], false);
          }
        } else {
          this.onKeyUsage(el.usages[0], false);
        }
      } else if (el.kind === ControlElementKind.MOUSE) {
        this.virtualButtons &= (7 ^ el.mouseButton);
        this.emitPointer();
      }
    }
  }

  private updateDpadMask(el: ControlElement, mask: number): void {
    const prev = this.activeDpadDirs[el.id] ?? 0;
    if (prev === mask) { return; }
    for (let bit = 0; bit < 4 && bit < el.usages.length; ++bit) {
      const wasOn = (prev & (1 << bit)) !== 0;
      const nowOn = (mask & (1 << bit)) !== 0;
      if (wasOn !== nowOn) {
        this.onKeyUsage(el.usages[bit], nowOn);
      }
    }
    const next: Record<string, number> = {};
    Object.keys(this.activeDpadDirs).forEach((k: string) => { next[k] = this.activeDpadDirs[k]; });
    next[el.id] = mask;
    this.activeDpadDirs = next;
  }

  private handleDpadTouch(el: ControlElement, event: TouchEvent): void {
    event.stopPropagation();
    if (this.editMode) {
      if (event.type === TouchType.Down) { this.onElementSelect(el.id); }
      return;
    }
    if (event.type === TouchType.Up || event.type === TouchType.Cancel) {
      this.updateDpadMask(el, 0);
      return;
    }
    if (event.touches.length === 0) { return; }
    const pt = event.touches[0];
    const halfW = this.elemWidth(el) / 2;
    const halfH = this.elemHeight(el) / 2;
    const dx = (pt.x - halfW) / Math.max(1, halfW);
    const dy = (pt.y - halfH) / Math.max(1, halfH);
    let mask = 0;
    if (dy < -0.28) { mask |= 1; } // Up (W)
    if (dy > 0.28) { mask |= 2; }  // Down (S)
    if (dx < -0.28) { mask |= 4; } // Left (A)
    if (dx > 0.28) { mask |= 8; }  // Right (D)
    this.updateDpadMask(el, mask);
  }

  // ---- Builders ----

  @Builder
  private controlElementView(el: ControlElement) {
    if (el.kind === ControlElementKind.DPAD) {
      Stack({ alignContent: Alignment.Center }) {
        Circle().width('100%').height('100%')
          .fill('#B822262E')
          .stroke(this.selectedElementId === el.id ? '#64B5FF' : '#4DFFFFFF')
          .strokeWidth(this.selectedElementId === el.id ? 2 : 1)
        Text(keyName(el.usages[0])).fontSize(13).fontWeight(FontWeight.Bold)
          .fontColor(((this.activeDpadDirs[el.id] ?? 0) & 1) ? '#64B5FF' : '#E6FFFFFF')
          .position({ x: '50%', y: 10 }).translate({ x: '-50%' })
        Text(keyName(el.usages[1])).fontSize(13).fontWeight(FontWeight.Bold)
          .fontColor(((this.activeDpadDirs[el.id] ?? 0) & 2) ? '#64B5FF' : '#E6FFFFFF')
          .position({ x: '50%', y: '100%' }).translate({ x: '-50%', y: -26 })
        Text(keyName(el.usages[2])).fontSize(13).fontWeight(FontWeight.Bold)
          .fontColor(((this.activeDpadDirs[el.id] ?? 0) & 4) ? '#64B5FF' : '#E6FFFFFF')
          .position({ x: 12, y: '50%' }).translate({ y: '-50%' })
        Text(keyName(el.usages[3])).fontSize(13).fontWeight(FontWeight.Bold)
          .fontColor(((this.activeDpadDirs[el.id] ?? 0) & 8) ? '#64B5FF' : '#E6FFFFFF')
          .position({ x: '100%', y: '50%' }).translate({ x: -24, y: '-50%' })
        Circle().width(38).height(38).fill('#33FFFFFF').stroke('#66FFFFFF').strokeWidth(1)
      }
      .width(this.elemWidth(el)).height(this.elemHeight(el))
      .position({ x: this.elemLeft(el), y: this.elemTop(el) })
      .opacity(this.profile.overlayOpacity / 100)
      .hitTestBehavior(HitTestMode.Block)
      .onTouch((event: TouchEvent) => { this.handleDpadTouch(el, event); })
      .gesture(PanGesture({ fingers: 1, distance: 3 })
        .onActionStart(() => {
          if (!this.editMode) { return; }
          this.onElementSelect(el.id);
          this.elementDragOriginX = el.x;
          this.elementDragOriginY = el.y;
        })
        .onActionUpdate((event: GestureEvent) => {
          if (!this.editMode || this.overlayW <= 0 || this.overlayH <= 0) { return; }
          this.onElementMove(el.id,
            this.clamp01(this.elementDragOriginX + event.offsetX / this.overlayW),
            this.clamp01(this.elementDragOriginY + event.offsetY / this.overlayH));
        }))
    } else {
      Column({ space: 1 }) {
        Text(el.label).fontSize(el.label.length > 4 ? 11.5 : 13.5).fontWeight(FontWeight.Medium)
          .fontColor(Color.White).maxLines(1)
        if (el.subLabel) {
          Text(this.isLocked(el.id) ? '已锁' : el.subLabel).fontSize(9.5)
            .fontColor(this.isLocked(el.id) ? '#BCE2FF' : '#B8FFFFFF').maxLines(1)
        }
      }
      .width(this.elemWidth(el)).height(this.elemHeight(el))
      .justifyContent(FlexAlign.Center).alignItems(HorizontalAlign.Center)
      .borderRadius(el.round ? Math.round(this.elemWidth(el) / 2) : 12)
      .backgroundColor(this.isPressed(el.id) || this.isLocked(el.id) ? '#D91A84F0' : '#B822262E')
      .border({
        width: this.selectedElementId === el.id ? 2 : 1,
        color: this.selectedElementId === el.id ? '#64B5FF' :
          (this.isLocked(el.id) ? '#99D2FF' : '#4DFFFFFF')
      })
      .position({ x: this.elemLeft(el), y: this.elemTop(el) })
      .opacity(this.profile.overlayOpacity / 100)
      .hitTestBehavior(HitTestMode.Block)
      .onTouch((event: TouchEvent) => { this.handleElementTouch(el, event); })
      .gesture(PanGesture({ fingers: 1, distance: 3 })
        .onActionStart(() => {
          if (!this.editMode) { return; }
          this.onElementSelect(el.id);
          this.elementDragOriginX = el.x;
          this.elementDragOriginY = el.y;
        })
        .onActionUpdate((event: GestureEvent) => {
          if (!this.editMode || this.overlayW <= 0 || this.overlayH <= 0) { return; }
          this.onElementMove(el.id,
            this.clamp01(this.elementDragOriginX + event.offsetX / this.overlayW),
            this.clamp01(this.elementDragOriginY + event.offsetY / this.overlayH));
        }))
    }
  }

  @Builder
  private floatingControlBar() {
    Row({ space: 4 }) {
      Button({ type: ButtonType.Circle }) {
        SymbolGlyph(this.controlBarExpanded ? $r('sys.symbol.chevron_left') : $r('sys.symbol.chevron_right'))
          .fontSize(14).fontColor([$r('app.color.mac_text')])
      }
      .width(32).height(32).focusable(false)
      .backgroundColor(this.controlBarExpanded ? Color.Transparent : $r('app.color.mac_selected'))
      .accessibilityText(this.controlBarExpanded ? '收起控制栏' : '展开控制栏')
      .onClick(() => { this.onControlBarExpandedChange(!this.controlBarExpanded); })

      if (this.controlBarExpanded) {
        SessionToolbarButton({
          symbol: $r('sys.symbol.house'), label: '返回主界面',
          onTap: () => {
            this.releaseLockedKeys();
            this.onReturnToLauncher();
          }
        })
        SessionToolbarButton({
          symbol: $r('sys.symbol.gearshape'), label: '会话设置',
          onTap: () => { this.onToggleSettings(); }
        })
        SessionToolbarButton({
          symbol: this.controlsVisible ? $r('sys.symbol.gamecontroller') : $r('sys.symbol.eye_slash'),
          highlighted: this.controlsVisible,
          label: this.controlsVisible ? '隐藏屏幕按键' : '显示屏幕按键',
          onTap: () => {
            if (this.controlsVisible) { this.releaseLockedKeys(); }
            this.onControlsVisibleChange(!this.controlsVisible);
          }
        })
        SessionToolbarButton({
          symbol: $r('sys.symbol.hand_tap'), highlighted: this.touchpadMode,
          label: this.touchpadMode ? '切换为坐标直触' : '切换为触控板模式',
          onTap: () => {
            this.resetTouchpad();
            this.directTouchId = -1;
            this.virtualCursorVisible = false;
            this.emitPointer();
            this.onTouchpadModeChange(!this.touchpadMode);
          }
        })
        SessionToolbarButton({
          symbol: $r('sys.symbol.keyboard'), highlighted: this.keyboardBarVisible,
          label: '系统键盘与快捷修饰条', onTap: () => { this.onToggleKeyboard(); }
        })
        if (this.swipeEnabled) {
          SessionToolbarButton({
            symbol: $r('sys.symbol.arrow_left'), label: '切换到上一个 macOS 窗口或空间',
            onTap: () => { this.onWindowSwitch(false); }
          })
          SessionToolbarButton({
            symbol: $r('sys.symbol.arrow_right'), label: '切换到下一个 macOS 窗口或空间',
            onTap: () => { this.onWindowSwitch(true); }
          })
        }
        SessionToolbarButton({
          symbol: this.windowExpanded ? $r('sys.symbol.arrow_down_right_and_arrow_up_left') :
            $r('sys.symbol.arrow_up_left_and_arrow_down_right'),
          label: this.windowExpanded ? '还原窗口' : '全屏切换',
          onTap: () => { this.onToggleWindowSize(); }
        })
      }
    }
    .padding(this.controlBarExpanded ? 6 : 5)
    .borderRadius(26)
    .backgroundColor($r('app.color.mac_overlay'))
    .backgroundBlurStyle(BlurStyle.COMPONENT_THIN)
    .border({ width: 0.6, color: $r('app.color.mac_glass_border') })
    .shadow({ radius: 18, color: '#38000000', offsetY: 5 })
    .position({ x: this.barPosX(), y: this.barPosY() })
    .opacity(this.controlBarOpacity / 100)
    .hitTestBehavior(HitTestMode.Default)
    .onAxisEvent((event: AxisEvent) => { this.toolbarScroll(event); })
    .priorityGesture(PanGesture({ fingers: 1, distance: 5 })
      .onActionStart((event: GestureEvent) => {
        if (event.sourceTool === SourceTool.TOUCHPAD) { return; }
        if (this.hideTimer >= 0) { clearTimeout(this.hideTimer); this.hideTimer = -1; }
        this.barDragStartX = this.controlBarX;
        this.barDragStartY = this.controlBarY;
        this.moveBar(event.offsetX, event.offsetY);
        this.movingBar = true;
      })
      .onActionUpdate((event: GestureEvent) => {
        if (!this.movingBar) { return; }
        this.moveBar(event.offsetX, event.offsetY);
      })
      .onActionEnd(() => {
        if (this.movingBar) { this.onControlBarPositionChange(this.dragX, this.dragY); }
        this.movingBar = false;
        this.revealHandle();
      })
      .onActionCancel(() => {
        this.movingBar = false;
        this.revealHandle();
      }))
    .zIndex(30)
  }

  build() {
    Stack({ alignContent: Alignment.TopStart }) {
      // Keep guest input behind the controls. A handler on the parent would
      // also forward toolbar and virtual key taps to the guest.
      Stack() {}
        .width('100%').height('100%')
        .hitTestBehavior(HitTestMode.Block)
        .onTouch((event: TouchEvent) => { this.routeTouch(event); })
        .onMouse((event: MouseEvent) => { this.handleCanvasMouse(event); })
        .onAxisEvent((event: AxisEvent) => { this.handleCanvasAxis(event); })

      // Virtual touchpad pointer arrow (hidden during direct touch or physical mouse).
      if (this.touchpadMode && this.virtualCursorVisible && this.panelWidth > 0 && this.panelHeight > 0) {
        Text('➤')
          .fontSize(20).fontColor(Color.White)
          .textShadow({ radius: 3, color: Color.Black, offsetX: 1, offsetY: 1 })
          .rotate({ angle: -135 })
          .position({
            x: this.panelOffsetX + this.cursorNormX * this.panelWidth - 4,
            y: this.panelOffsetY + this.cursorNormY * this.panelHeight - 4
          })
          .hitTestBehavior(HitTestMode.None)
          .zIndex(50)
      }

      // Alignment crosshairs when editing layout.
      if (this.editMode && this.selectedElementId && this.overlayW > 0 && this.overlayH > 0) {
        ForEach(this.profile.elements.filter((item: ControlElement) => item.id === this.selectedElementId),
          (el: ControlElement) => {
            Rect().width('100%').height(1).fill('#6664B5FF')
              .position({ x: 0, y: el.y * this.overlayH }).hitTestBehavior(HitTestMode.None)
            Rect().width(1).height('100%').fill('#6664B5FF')
              .position({ x: el.x * this.overlayW, y: 0 }).hitTestBehavior(HitTestMode.None)
          }, (el: ControlElement) => 'cross-' + el.id)
      }

      // Screen keys overlay (zero touch interception when hidden!).
      if (this.overlayW > 0 && this.overlayH > 0 && (this.controlsVisible || this.editMode)) {
        ForEach(this.profile.elements, (el: ControlElement) => {
          this.controlElementView(el)
        }, (el: ControlElement) => el.id + ':' + el.label + ':' + el.scale.toFixed(2) + ':' + el.usages.join('-') + ':' + el.mouseButton + ':' + el.round + ':' + el.lockable)
      }

      // Floating HSL-style control bar.
      if (!this.handleHidden || this.editMode || this.keyboardBarVisible) {
        this.floatingControlBar()
      }
    }
    .width('100%').height('100%')
    .onAreaChange((_old: Area, current: Area) => {
      this.overlayW = Number(current.width);
      this.overlayH = Number(current.height);
    })
  }
}
