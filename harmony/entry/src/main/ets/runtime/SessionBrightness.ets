// SPDX-License-Identifier: GPL-3.0-or-later
import { window } from '@kit.ArkUI';

// A session view can disappear during a write. Keep the queue with the
// window stage so that a delayed write is always followed by the restore.
export class SessionBrightness {
  private stage?: window.WindowStage;
  private foreground: boolean = false;
  private previous?: number;
  private target?: number;
  private revision: number = 0;
  private queue: Promise<void> = Promise.resolve();

  bind(stage?: window.WindowStage): void {
    ++this.revision;
    this.stage = stage;
    this.target = undefined;
    this.previous = undefined;
    this.display(-1);
  }

  private display(value: number): void {
    AppStorage.setOrCreate('macWindowBrightness', value < 0 ? -1 : Math.round(value * 100));
    AppStorage.setOrCreate('macBrightnessError', false);
  }

  setForeground(active: boolean): void {
    this.foreground = active;
    if (active && (this.previous !== undefined || this.target !== undefined)) {
      void this.schedule();
    }
  }

  set(percent: number): Promise<void> {
    if (!this.foreground || !Number.isFinite(percent)) { return Promise.resolve(); }
    this.target = percent === -1 ? -1 : Math.min(100, Math.max(5, Math.round(percent))) / 100;
    return this.schedule();
  }

  release(): Promise<void> {
    this.target = undefined;
    return this.schedule();
  }

  private schedule(): Promise<void> {
    const revision = ++this.revision;
    this.queue = this.queue.then(async (): Promise<void> => {
      const stage = this.stage;
      const target = this.target;
      if (!stage || !this.foreground || revision !== this.revision) { return; }
      if (target === undefined && this.previous === undefined) { return; }
      try {
        const win = stage.getMainWindowSync();
        const current = win.getWindowProperties().brightness;
        const value = target ?? this.previous ?? -1;
        if (current !== value) { await win.setWindowBrightness(value); }
        if (this.stage !== stage) { return; }
        if (target === undefined) {
          this.previous = undefined;
        } else if (this.previous === undefined) {
          this.previous = current;
        }
        this.display(value);
      } catch (_) {
        if (this.stage === stage && revision === this.revision) {
          AppStorage.setOrCreate('macBrightnessError', true);
        }
      }
    });
    return this.queue;
  }
}

export const sessionBrightness = new SessionBrightness();
