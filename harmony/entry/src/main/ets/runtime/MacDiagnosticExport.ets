// SPDX-License-Identifier: GPL-3.0-or-later
import { bundleManager, common } from '@kit.AbilityKit';
import { fileIo, fileUri, picker } from '@kit.CoreFileKit';
import { deviceInfo, zlib } from '@kit.BasicServicesKit';
import { uniformTypeDescriptor as utd } from '@kit.ArkData';
import { systemShare } from '@kit.ShareKit';
import { util } from '@kit.ArkTS';
import { MacJournal } from './MacJournal';
import { EnvironmentStatus, ImportStatus, SessionStatus } from '../model/MacModels';

const ARCHIVE = 'hsm-diagnostics-current.zip';
const PREVIOUS = 'hsm-diagnostics-previous.zip';
const PART = '.hsm-diagnostics.part';

interface Report {
  schema: number;
  capturedAt: string;
  bundle: string;
  version: string;
  build: number;
  debug: boolean;
  model: string;
  os: string;
  sdk: number;
  gpu: string;
  gpuState: string;
  network: string;
  imageReady: boolean;
  cacheReady: boolean;
  importActive: boolean;
  importFailed: boolean;
  importBytes: number;
  running: boolean;
  pid: number;
  exit: number;
  stage: number;
  elapsedSec: number;
  rssKiB: number;
  direct: boolean;
  smallPanel: boolean;
  presents: number;
  lostBatches: number;
  logs: string[];
}

async function directory(path: string): Promise<void> {
  if (!await fileIo.access(path)) { await fileIo.mkdir(path); }
  const stat = await fileIo.lstat(path);
  if (!stat.isDirectory() || stat.isSymbolicLink()) { throw new Error('日志目录不可用'); }
}

async function remove(path: string): Promise<void> {
  if (await fileIo.access(path)) { await fileIo.unlink(path); }
}

async function downloads(context: common.UIAbilityContext, bundle: string): Promise<string> {
  const expected = new fileUri.FileUri('file://docs/storage/Users/currentUser/Download/' + bundle).path;
  // DOWNLOAD grants just the calling app's folder. Do not use user-configured shares.
  const pickerView = new picker.DocumentViewPicker(context);
  const uris = await pickerView.save({ pickerMode: picker.DocumentPickerMode.DOWNLOAD });
  if (uris.length !== 1 || new fileUri.FileUri(uris[0]).path.replace(/\/$/, '') !== expected) {
    throw new Error('无法获取应用下载目录，请重试');
  }
  await directory(expected);
  await directory(expected + '/logs');
  return expected + '/logs/';
}

async function writeReport(path: string, report: Report): Promise<void> {
  const bytes = new util.TextEncoder().encodeInto(JSON.stringify(report, null, 2));
  const file = await fileIo.open(path, fileIo.OpenMode.CREATE | fileIo.OpenMode.TRUNC |
    fileIo.OpenMode.WRITE_ONLY | fileIo.OpenMode.NOFOLLOW);
  try {
    if (await fileIo.write(file.fd, bytes.buffer) !== bytes.byteLength) { throw new Error('日志清单写入不完整'); }
  } finally { await fileIo.close(file); }
}

// Never truncate a published ZIP. Both renames stay on the same volume.
async function publish(zip: string, logs: string): Promise<void> {
  const temp = logs + PART;
  const current = logs + ARCHIVE;
  const previous = logs + PREVIOUS;
  await remove(temp);
  try {
    const file = await fileIo.open(temp, fileIo.OpenMode.CREATE | fileIo.OpenMode.WRITE_ONLY | fileIo.OpenMode.NOFOLLOW);
    try {
      await fileIo.copyFile(zip, file.fd);
      const size = (await fileIo.stat(file.fd)).size;
      if (!size || size !== (await fileIo.stat(zip)).size) { throw new Error('日志复制不完整'); }
      await fileIo.fsync(file.fd);
    } finally { await fileIo.close(file); }
    const rotate = await fileIo.access(current);
    if (rotate) { await fileIo.rename(current, previous); }
    try { await fileIo.rename(temp, current); }
    catch (_) {
      if (rotate) { await fileIo.rename(previous, current); }
      throw new Error('无法保存日志，请检查剩余空间');
    }
  } finally { await remove(temp); }
}

async function shareZip(context: common.UIAbilityContext, zip: string): Promise<void> {
  // Only delegate an immutable private copy. A recipient can open it after
  // the panel closes, and the public Download file may have been replaced.
  const dir = context.cacheDir + '/ihmac-shares';
  await directory(dir);
  const name = 'hsm-' + Date.now() + '.zip';
  await fileIo.rename(zip, dir + '/' + name);
  const old = (await fileIo.listFile(dir)).filter((item: string) =>
    /^hsm-\d+\.zip$/.test(item) && item !== name).sort();
  for (let i = 0; i + 1 < old.length; i++) { await fileIo.unlink(dir + '/' + old[i]); }
  const item = new systemShare.SharedData({
    utd: utd.UniformDataType.OBJECT, title: '旧柚果易通 诊断日志', uri: fileUri.getUriFromPath(dir + '/' + name)
  });
  await new systemShare.ShareController(item).show(context, {
    selectionMode: systemShare.SelectionMode.SINGLE, previewMode: systemShare.SharePreviewMode.DETAIL
  });
}

export class MacDiagnosticExport {
  private static busy: boolean = false;

  static async run(context: common.UIAbilityContext, s: SessionStatus, env: EnvironmentStatus,
    image: ImportStatus, share: boolean): Promise<string> {
    if (MacDiagnosticExport.busy) { throw new Error('日志正在处理中'); }
    MacDiagnosticExport.busy = true;
    const staging = context.cacheDir + '/ihmac-export';
    const zip = staging + '/report.zip';
    const manifest = staging + '/manifest.json';
    const files = [zip, manifest, staging + '/session-older.log', staging + '/session.log'];
    let prepared = false;
    try {
      await directory(staging);
      prepared = true;
      for (const path of files) { await remove(path); }
      const info = bundleManager.getBundleInfoForSelfSync(bundleManager.BundleFlag.GET_BUNDLE_INFO_WITH_APPLICATION);
      const logs = await MacJournal.snapshot(staging);
      // Whitelist fields: no boot UUID, device IDs, guest console, user
      // paths, error messages, filenames, share grants or network addresses.
      const report: Report = {
        schema: 1, capturedAt: new Date().toISOString(), bundle: info.name, version: info.versionName,
        build: info.versionCode, debug: info.appInfo.debug, model: deviceInfo.productModel,
        os: deviceInfo.osFullName, sdk: deviceInfo.sdkApiVersion, gpu: s.gpuName, gpuState: s.gpuState,
        network: AppStorage.get<string>('macHostNetwork') ?? '', imageReady: env.fullImportReady,
        cacheReady: env.nativeCacheReady, importActive: image.active, importFailed: image.failed,
        importBytes: image.bytesCopied, running: s.running, pid: s.pid, exit: s.lastExitCode,
        stage: s.stageIndex, elapsedSec: s.elapsedSec, rssKiB: s.rssKiB,
        smallPanel: s.running ? AppStorage.get<number>('macSurfacePixels') === 1536 : env.panelSmall,
        direct: AppStorage.get<boolean>('macNativePanel') ?? false, presents: s.panelPresents,
        lostBatches: MacJournal.lost, logs: logs.map((path: string) => path.slice(staging.length + 1))
      };
      await writeReport(manifest, report);
      await zlib.compressFiles([manifest, ...logs], zip, {});
      await publish(zip, await downloads(context, info.name));
      const path = 'Download/' + info.name + '/logs/' + ARCHIVE;
      if (share) {
        try { await shareZip(context, zip); }
        catch (_) { return '分享未完成，日志已保存到 ' + path; }
      }
      return '日志已保存到 ' + path + (report.lostBatches ? '（部分记录缺失）' : '');
    } finally {
      if (prepared) {
        for (const path of files) {
          try { await remove(path); } catch (_) { /* Retry on next export. */ }
        }
      }
      MacDiagnosticExport.busy = false;
    }
  }
}
