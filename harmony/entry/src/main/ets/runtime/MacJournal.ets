// SPDX-License-Identifier: GPL-3.0-or-later
import { fileIo } from '@kit.CoreFileKit';
import { hidebug } from '@kit.PerformanceAnalysisKit';
import { takeDiagnosticLog } from 'libiharmony.so';
import { SessionStatus } from '../model/MacModels';

const PART_LIMIT: number = 128 * 1024;
const PENDING_LIMIT: number = 64 * 1024;

// Private host files, outside the guest and shared folders. Only structured
// ASCII events enter this journal. Never pass a log line, Want or error text.
export class MacJournal {
  private static root: string = '';
  private static pending: string = '';
  private static writer?: Promise<void>;
  private static snapshotting: boolean = false;
  private static lastState: string = '';
  private static sampleAt: number = 0;
  static lost: number = 0;

  static start(filesDir: string): void {
    MacJournal.root = filesDir + '/ihmac-diagnostics';
    MacJournal.lastState = '';
  }

  static event(name: string, values: number[] = []): void {
    if (!/^[a-zA-Z0-9_ .-]{1,96}$/.test(name)) { return; }
    const data = values.map((n: number) => Number.isSafeInteger(n) ? n : -1);
    MacJournal.queue(Date.now() + ' ' + name + (data.length ? ' ' + data.join(' ') : '') + '\n');
  }

  // Device headroom, including reclaimable memory. The session RSS is only
  // the UI process and never describes the entire container.
  static memory(): void {
    try {
      const mem = hidebug.getSystemMemInfo();
      MacJournal.event('system memory totalKiB availableKiB freeKiB',
        [Number(mem.totalMem), Number(mem.availableMem), Number(mem.freeMem)]);
    } catch (_) {
      MacJournal.event('system memory unavailable');
    }
  }

  private static queue(data: string): void {
    if (!data.length) { return; }
    if (MacJournal.pending.length + data.length > PENDING_LIMIT) {
      MacJournal.lost++;
      MacJournal.pending = '';
    }
    MacJournal.pending += data;
  }

  static sample(s: SessionStatus): void {
    if (!MacJournal.root) { return; }
    try {
      const events = takeDiagnosticLog();
      MacJournal.queue(events);
      if (s.running && s.stageIndex === 4 &&
        (events.includes(' guest launch deferred page=') || events.includes(' guest window expired pid='))) {
        AppStorage.setOrCreate('macLaunchDeferredAt', Date.now());
      }
    } catch (_) { MacJournal.lost++; }
    const state = 'session running=' + Number(s.running) + ' pid=' + s.pid + ' exit=' + s.lastExitCode +
      ' stage=' + s.stageIndex + ' gpu=' + s.gpuState + ' direct=' + Number(AppStorage.get<boolean>('macNativePanel') ?? false) +
      ' frame=' + Number(AppStorage.get<boolean>('macHasFirstFrame') ?? false);
    const now = Date.now();
    if (state !== MacJournal.lastState || (s.running && (now < MacJournal.sampleAt || now - MacJournal.sampleAt >= 10000))) {
      MacJournal.memory();
      MacJournal.queue(now + ' ' + state + ' elapsedSec=' + s.elapsedSec + ' rssKiB=' + s.rssKiB +
        ' presents=' + s.panelPresents + '\n');
      // A readback-only launch never advances the Vulkan swapchain counter.
      // This separate counter includes only PixelMaps applied by the view.
      if (s.running && s.stageIndex <= 4) {
        const completed = AppStorage.get<number>('macBootReadbacks') ?? 0;
        if (completed > 0) { MacJournal.event('boot readbacks', [completed]); }
      }
      MacJournal.sampleAt = now;
      MacJournal.lastState = state;
    }
    MacJournal.flush();
  }

  // Polling is already once per second. Do not wait for storage on the UI
  // thread and do not queue an unbounded chain of writes under pressure.
  static flush(): void {
    if (!MacJournal.root || !MacJournal.pending || MacJournal.writer || MacJournal.snapshotting) { return; }
    MacJournal.writer = MacJournal.append().catch(() => { MacJournal.lost++; })
      .finally(() => { MacJournal.writer = undefined; });
  }

  private static async append(): Promise<void> {
    const data = MacJournal.pending;
    MacJournal.pending = '';
    if (!data) { return; }
    if (!await fileIo.access(MacJournal.root)) { await fileIo.mkdir(MacJournal.root); }
    const root = await fileIo.lstat(MacJournal.root);
    if (!root.isDirectory() || root.isSymbolicLink()) { throw new Error('诊断目录不可用'); }
    const path = MacJournal.root + '/session.log';
    if (await fileIo.access(path)) {
      const stat = await fileIo.lstat(path);
      if (!stat.isFile() || stat.isSymbolicLink()) { throw new Error('诊断记录不可用'); }
      if (stat.size + data.length > PART_LIMIT) {
        await fileIo.rename(path, MacJournal.root + '/session-older.log');
      }
    }
    const file = await fileIo.open(path, fileIo.OpenMode.WRITE_ONLY | fileIo.OpenMode.CREATE |
      fileIo.OpenMode.APPEND | fileIo.OpenMode.NOFOLLOW);
    try {
      if (await fileIo.write(file.fd, data) !== data.length) { throw new Error('诊断记录写入不完整'); }
    } finally { await fileIo.close(file); }
  }

  static async snapshot(staging: string): Promise<string[]> {
    if (!MacJournal.root || MacJournal.snapshotting) { throw new Error('诊断记录暂不可用'); }
    MacJournal.snapshotting = true;
    try {
      if (MacJournal.writer) { await MacJournal.writer; }
      MacJournal.queue(takeDiagnosticLog());
      MacJournal.event('snapshot');
      await MacJournal.append();
      const result: string[] = [];
      for (const name of ['session-older.log', 'session.log']) {
        const path = MacJournal.root + '/' + name;
        if (name === 'session-older.log' && !await fileIo.access(path)) { continue; }
        const stat = await fileIo.lstat(path);
        if (!stat.isFile() || stat.isSymbolicLink() || stat.size > PART_LIMIT) { throw new Error('诊断记录异常'); }
        const copy = staging + '/' + name;
        await fileIo.copyFile(path, copy);
        if ((await fileIo.stat(copy)).size !== stat.size) { throw new Error('诊断记录复制不完整'); }
        result.push(copy);
      }
      return result;
    } finally {
      MacJournal.snapshotting = false;
      MacJournal.flush();
    }
  }
}
