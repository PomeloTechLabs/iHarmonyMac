// SPDX-License-Identifier: GPL-3.0-or-later
// Recognize only contacts actually delivered to the guest canvas. ArkUI
// scroll axes do not carry a finger count, so they must never be treated
// as three-finger gestures over a document.
interface Contact {
  id: number;
  x: number;
  y: number;
  dx: number;
  dy: number;
}

export class MacWindowSwipe {
  private remaining: Set<number> = new Set<number>();
  private contacts: Contact[] = [];
  private axisX: number = 0;
  private axisY: number = 0;
  private axisActive: boolean = false;

  reset(): void {
    this.remaining.clear();
    this.contacts = [];
    this.axisActive = false;
  }

  active(): boolean { return this.remaining.size > 0; }

  private direction(): number {
    if (this.contacts.length !== 3) { return 0; }
    let dx = 0;
    for (const p of this.contacts) { dx += p.dx / 3; }
    if (!Number.isFinite(dx) || Math.abs(dx) < 48) { return 0; }
    for (const p of this.contacts) {
      if (!Number.isFinite(p.dy) || p.dx * Math.sign(dx) < 24 ||
        Math.abs(p.dy) * 1.5 > Math.abs(p.dx)) { return 0; }
    }
    // Dragging content left exposes the space on the right.
    return dx < 0 ? 1 : -1;
  }

  // Commit on the first lift, only once. A cancel, a fourth contact or
  // a change of fingers invalidates the entire sequence until all lift.
  touch(event: TouchEvent): number {
    if (event.type === TouchType.Cancel) { this.reset(); return 0; }
    if (event.type === TouchType.Down) {
      const start = !this.active() && event.touches.length === 3;
      this.contacts = [];
      for (const p of event.touches) {
        this.remaining.add(p.id);
        if (start) { this.contacts.push({ id: p.id, x: p.x, y: p.y, dx: 0, dy: 0 }); }
      }
      if (this.remaining.size !== 3) { this.contacts = []; }
    } else if (event.type === TouchType.Move && this.contacts.length === 3) {
      if (event.touches.length !== 3) { this.contacts = []; return 0; }
      for (const p of this.contacts) {
        const sample = event.touches.find((item: TouchObject) => item.id === p.id);
        if (!sample) { this.contacts = []; return 0; }
        p.dx = sample.x - p.x;
        p.dy = sample.y - p.y;
      }
    } else if (event.type === TouchType.Up) {
      let valid = false;
      for (const p of event.changedTouches) {
        if (!this.remaining.delete(p.id)) { this.contacts = []; }
        else { valid = true; }
      }
      // ArkUI can deliver a final Up with no changed contacts. There
      // must be no active IDs left once the canvas has no fingers.
      if (event.touches.length === 0) { this.remaining.clear(); }
      const result = valid ? this.direction() : 0;
      this.contacts = [];
      return result;
    }
    return 0;
  }

  // When the OS owns the touchpad swipe, allow an ordinary two-finger
  // horizontal scroll strictly over the floating toolbar. Use the same
  // axis sign as PanelConnection.wheel. Ignore momentum after END.
  toolbarAxis(event: AxisEvent): number {
    if (event.sourceTool !== SourceTool.TOUCHPAD || event.action === AxisAction.CANCEL) {
      this.axisActive = false;
      return 0;
    }
    if (event.action === AxisAction.BEGIN) {
      this.axisActive = true;
      this.axisX = this.axisY = 0;
    }
    if (!this.axisActive) { return 0; }
    if (event.action === AxisAction.END) {
      this.axisActive = false;
      if (Math.abs(this.axisX) < 36 || Math.abs(this.axisX) < 1.5 * Math.abs(this.axisY)) { return 0; }
      return this.axisX > 0 ? 1 : -1;
    }
    if (event.action !== AxisAction.BEGIN && event.action !== AxisAction.UPDATE) { return 0; }
    this.axisX += event.getHorizontalAxisValue();
    this.axisY += event.getVerticalAxisValue();
    if (!Number.isFinite(this.axisX) || !Number.isFinite(this.axisY)) { this.axisActive = false; }
    return 0;
  }
}
