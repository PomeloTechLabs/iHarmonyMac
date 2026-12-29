// SPDX-License-Identifier: GPL-3.0-or-later
import { TECH_PREVIEW } from '../runtime/MacStorage';
import { AbilityConstant, UIAbility, Want } from '@kit.AbilityKit';
import process from '@ohos.process';
import { hiAppEvent, hidebug, hilog } from '@kit.PerformanceAnalysisKit';
import { window } from '@kit.ArkUI';
import { sessionBrightness } from '../runtime/SessionBrightness';
import { isPanelMode, MacRuntimeManager } from '../runtime/MacRuntimeManager';
import { reportMemoryLevel } from 'libiharmony.so';
import { MacJournal } from '../runtime/MacJournal';
import { MacPreferences } from '../runtime/MacPreferences';

// System events can be delivered on a later launch. Keep their original
// time and PID separate from the emitting host, and never log raw payloads.
interface CrashSignal {
  signo?: number;
  code?: number;
}

interface CrashBrief {
  signal?: CrashSignal;
  tid?: number;
  frames?: CrashFrame[];
}

interface CrashFrame {
  file?: string;
  pc?: string;
}

interface HostExitDetail {
  pid?: string | number;
  pss?: string | number;
  rss?: string | number;
  kill_reason?: string;
}

interface HostEventFields {
  time?: number;
  pid?: number;
  reason?: number | string;
  kill_reason?: number | string;
  rss?: number;
  crash_type?: string;
  exception?: CrashBrief;
  last_exit_detail_info?: HostExitDetail;
}

function eventCategory(detail: string): string {
  // AppMS and HiAppEvent can spell the same kill reason differently.
  if (/\boom[_ -]?killer\b/i.test(detail)) { return 'OomKiller'; }
  if (/\bmemory[_ -]pressure\b/i.test(detail)) { return 'Memory Pressure'; }
  const kinds: string[] = ['CPU Highload', 'CPU_EXT Highload', 'IO Manage Control',
    'App Memory Deterioration', 'Temperature Control'];
  return kinds.find((kind: string) => detail.includes(kind)) ?? 'other';
}

function numericField(value?: string | number): number {
  if (value === undefined || value === '') return -1;
  const n = Number(value);
  return Number.isSafeInteger(n) && n >= 0 ? n : -1;
}

function matchesHostOom(previous: string, opened: number, eventPid: number, time: number,
  category: string): boolean {
  if (category !== 'OomKiller' || !Number.isSafeInteger(eventPid) || eventPid <= 0 ||
    !Number.isSafeInteger(time) || time >= opened || !/^[1-9][0-9]*\/[1-9][0-9]*$/.test(previous)) {
    return false;
  }
  const parts = previous.split('/');
  const started = Number(parts[1]);
  return Number(parts[0]) === eventPid && Number.isSafeInteger(started) && started <= time;
}

function crashComponent(file: string): string {
  const name = file.substring(file.lastIndexOf('/') + 1);
  switch (name) {
    case 'libiharmony.so':
    case 'libiharmony_gpu.so':
    case 'libiharmony_runtime.so':
    case 'libiharmony_speaker.so':
    case 'libmine_restore.so':
    case 'libreims_vgpu.so':
    case 'libvulkan.so':
    case 'libnative_window.so':
    case 'libnative_buffer.so':
    case 'libc.so':
      return name;
    default:
      return file.startsWith('/vendor/') && /vulkan|maleoon|mali/i.test(name) ? 'vendor-gpu' : 'other';
  }
}

function journalCrashFrames(fields: HostEventFields): void {
  const pid = numericField(fields.pid);
  const time = numericField(fields.time);
  const brief = fields.exception;
  if (pid <= 0 || time <= 0 || !brief || numericField(brief.tid) <= 0 ||
      numericField(brief.signal?.signo) <= 0 || !Array.isArray(brief.frames)) { return; }
  // The SDK supplies module-relative PCs. Export a few frames from the
  // faulting thread, with fixed component names and no paths or symbols.
  for (let i = 0; i < Math.min(8, brief.frames.length); ++i) {
    const frame = brief.frames[i];
    if (!frame || typeof frame.file !== 'string' || typeof frame.pc !== 'string' ||
        !/^(?:0x)?[0-9a-f]{1,16}$/i.test(frame.pc)) { continue; }
    const pc = parseInt(frame.pc, 16);
    if (!Number.isSafeInteger(pc)) { continue; }
    const component = crashComponent(frame.file);
    MacJournal.event('native crash frame ' + component, [time, pid, numericField(brief.tid), i,
      component === 'other' ? -1 : pc]);
  }
}

export default class EntryAbility extends UIAbility {
  private bootRequested: boolean = false;
  private hostWatcher?: hiAppEvent.Watcher;
  private previousHost: string = '';
  private openedAt: number = 0;

  private checkLastExit(pid: number, time: number, category: string): void {
    if (AppStorage.get<string>('macPreviousOom') === 'waiting' &&
      matchesHostOom(this.previousHost, this.openedAt, pid, time, category)) {
      AppStorage.setOrCreate('macPreviousOom', 'confirmed');
    }
  }

  private watchHost(): void {
    const watcher: hiAppEvent.Watcher = {
      name: 'MineHostEvents',
      appEventFilters: [{ domain: hiAppEvent.domain.OS, names: [
        hiAppEvent.event.APP_KILLED, hiAppEvent.event.APP_CRASH, hiAppEvent.event.APP_FREEZE,
        hiAppEvent.event.RESOURCE_OVERLIMIT
      ] }],
      onReceive: (_domain: string, groups: hiAppEvent.AppEventGroup[]) => {
        for (const group of groups) {
          for (const event of group.appEventInfos) {
            const fields = event.params as HostEventFields;
            const exit = fields.last_exit_detail_info;
            const reason = exit?.kill_reason ?? fields.kill_reason ?? fields.reason;
            const category = typeof reason === 'string' ? eventCategory(reason) : 'other';
            if (event.name === hiAppEvent.event.APP_KILLED) {
              this.checkLastExit(numericField(exit?.pid ?? fields.pid), numericField(fields.time), category);
            }
            MacJournal.event('host ' + event.name + ' ' + category + ' time pid reason rss pss',
              [numericField(fields.time), numericField(exit?.pid ?? fields.pid), numericField(reason),
                numericField(exit?.rss ?? fields.rss), numericField(exit?.pss)]);
            hilog.info(0x1200, 'IHarmony',
              'macOS host event %{public}s time=%{public}s pid=%{public}d reason=%{public}d rss=%{public}d category=%{public}s pss=%{public}d',
              event.name, String(fields.time ?? -1), numericField(exit?.pid ?? fields.pid),
              typeof reason === 'number' ? reason : -1, numericField(exit?.rss ?? fields.rss), category,
              numericField(exit?.pss));
            if (event.name === hiAppEvent.event.APP_CRASH) {
              const kind = fields.crash_type === 'NativeCrash' ? 'native' :
                fields.crash_type === 'JsError' ? 'js' : 'unknown';
              const brief = fields.exception;
              MacJournal.event('crash ' + kind + ' pid tid signo code',
                [fields.pid ?? -1, brief?.tid ?? -1, brief?.signal?.signo ?? -1, brief?.signal?.code ?? -1]);
              if (kind === 'native') { journalCrashFrames(fields); }
              hilog.info(0x1200, 'IHarmony',
                'macOS host event detail pid=%{public}d type=%{public}s tid=%{public}d signo=%{public}d code=%{public}d',
                fields.pid ?? -1, kind, brief?.tid ?? -1, brief?.signal?.signo ?? -1, brief?.signal?.code ?? -1);
            }
          }
        }
        MacJournal.flush();
      }
    };
    try {
      if (hiAppEvent.addWatcher(watcher)) this.hostWatcher = watcher;
    } catch {
      // Device support is optional. Missing diagnostics must never prevent launch.
    }
    hilog.info(0x1200, 'IHarmony', 'macOS host event watcher=%{public}d', this.hostWatcher ? 1 : 0);
  }

  onCreate(want: Want, launch: AbilityConstant.LaunchParam): void {
    // Report OS exit metadata separately from the guest child wait status.
    // The OS message may contain private information. Only log known categories.
    const detail = launch.lastExitDetailInfo;
    const reported = eventCategory(detail?.killReason ?? '');
    const message = eventCategory(detail?.exitMsg ?? '');
    const category = reported !== 'other' ? reported :
      (message !== 'other' ? message : eventCategory(launch.lastExitMessage ?? ''));
    MacJournal.start(this.context.filesDir);
    MacJournal.event('host started previous ' + category + ' pid reason sub rssKiB',
      [detail?.pid ?? -1, launch.lastExitReason, detail?.exitSubReason ?? -1, detail?.rss ?? -1]);
    MacJournal.event('host process pid', [process.pid]);
    hilog.info(0x1200, 'IHarmony', 'macOS previous host pid=%{public}d reason=%{public}d sub=%{public}d rssKiB=%{public}d category=%{public}s',
      detail?.pid ?? -1, launch.lastExitReason, detail?.exitSubReason ?? -1, detail?.rss ?? -1, category);
    try {
      const limit = hidebug.getAppMemoryLimit();
      // Unbounded OS limits can exceed Number.MAX_SAFE_INTEGER. The journal
      // reports those as unknown (-1), never as a usable memory budget.
      MacJournal.event('host limits rssKiB vssKiB jsHeapKiB',
        [Number(limit.rssLimit), Number(limit.vssLimit), Number(limit.vmHeapLimit)]);
      hilog.info(0x1200, 'IHarmony', 'macOS host process limits KiB rss=%{public}s vss=%{public}s jsHeap=%{public}s',
        limit.rssLimit.toString(), limit.vssLimit.toString(), limit.vmHeapLimit.toString());
    } catch {
      hilog.info(0x1200, 'IHarmony', 'macOS host process limits unavailable');
    }
    MacRuntimeManager.initAppStorage();
    this.openedAt = Date.now();
    this.previousHost = MacPreferences.replaceHostStart(this.context, process.pid, this.openedAt);
    AppStorage.setOrCreate('macPreviousOom', 'waiting');
    if (detail) { this.checkLastExit(detail.pid, detail.timestamp, reported); }
    MacRuntimeManager.attachContext(this.context);
    this.handleWant(want);
    this.watchHost();
  }

  onNewWant(want: Want): void {
    this.handleWant(want);
  }

  onWindowStageCreate(stage: window.WindowStage): void {
    sessionBrightness.bind(stage);
    stage.loadContent('pages/Index', (err) => {
      if (err && err.code) {
        hilog.error(0x1200, 'IHarmony', 'loadContent failed code=%{public}d', err.code);
      }
    });
  }

  onMemoryLevel(level: AbilityConstant.MemoryLevel): void {
    const sent = reportMemoryLevel(level);
    MacJournal.event('memory level forwarded', [level, Number(sent)]);
    MacJournal.memory();
    MacJournal.flush();
    hilog.info(0x1200, 'IHarmony', 'macOS memory level %{public}d forwarded=%{public}d', level, sent ? 1 : 0);
  }

  onForeground(): void {
    sessionBrightness.setForeground(true);
    if (AppStorage.get<boolean>('macHostForeground') === false) {
      MacRuntimeManager.refreshAfterResume();
    }
    AppStorage.setOrCreate('macHostForeground', true);
    MacJournal.event('foreground');
    hilog.info(0x1200, 'IHarmony', 'macOS host lifecycle foreground');
  }

  onBackground(): void {
    sessionBrightness.setForeground(false);
    AppStorage.setOrCreate('macHostForeground', false);
    MacJournal.event('background');
    MacJournal.flush();
    hilog.info(0x1200, 'IHarmony', 'macOS host lifecycle background');
  }

  onWindowStageDestroy(): void {
    sessionBrightness.bind();
    hilog.info(0x1200, 'IHarmony', 'macOS host lifecycle stage destroyed');
  }

  onDestroy(): void {
    MacJournal.event('ability destroyed');
    MacJournal.flush();
    hilog.info(0x1200, 'IHarmony', 'macOS host lifecycle ability destroyed');
    MacRuntimeManager.stopPolling();
    if (this.hostWatcher) {
      try {
        hiAppEvent.removeWatcher(this.hostWatcher);
      } catch {
        hilog.warn(0x1200, 'IHarmony', 'macOS host event watcher removal failed');
      }
      this.hostWatcher = undefined;
    }
  }

  private async handleWant(want: Want): Promise<void> {
    if (TECH_PREVIEW) { return; }
    const requested = want.parameters?.['mode'];
    if (typeof requested !== 'string' || requested.length === 0) {
      // Normal user launch from home screen opens the HSL-style MacLauncher.
      return;
    }
    // Preserve automated CLI / HDC launch behavior: `--ps mode <mode>`.
    const showPanel = isPanelMode(requested);
    if (showPanel && this.bootRequested) { return; }
    const status = await MacRuntimeManager.launchMode(this.context, requested, showPanel);
    if (showPanel && status === 0) {
      this.bootRequested = true;
    }
    hilog.info(0x1200, 'IHarmony', 'want mode=%{public}s status=%{public}d', requested, status);
  }
}
