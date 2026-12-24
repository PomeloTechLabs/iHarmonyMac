// SPDX-License-Identifier: GPL-3.0-or-later
import { MacRuntimeManager } from '../runtime/MacRuntimeManager';
import { common } from '@kit.AbilityKit';
import { MacDiagnosticExport } from '../runtime/MacDiagnosticExport';

@Component
export struct RunningProcessesPanel {
  @StorageLink('macSessionRunning') private running: boolean = false;
  @StorageLink('macSessionMode') private mode: string = '';
  @StorageLink('macBootUuid') private bootUuid: string = '';
  @StorageLink('macBootSeconds') private elapsedSec: number = 0;
  @StorageLink('macBootDetail') private stageDetail: string = '';
  @StorageLink('macGpuState') private gpuState: string = 'idle';
  @StorageLink('macGpuName') private gpuName: string = '';
  @StorageLink('macRssKiB') private rssKiB: number = 0;
  @StorageLink('macRecentLogsJson') private logsJson: string = '[]';
  @State private exporting: boolean = false;
  @State private result: string = '';
  @State private failed: boolean = false;
  onNotice: (text: string, isError: boolean) => void = () => {};

  private async exportLogs(share: boolean): Promise<void> {
    if (this.exporting) { return; }
    this.exporting = true;
    this.failed = false;
    this.result = share ? '正在生成日志，随后打开系统分享…' : '正在导出日志…';
    try {
      const ctx = this.getUIContext().getHostContext() as common.UIAbilityContext;
      this.result = await MacDiagnosticExport.run(ctx, MacRuntimeManager.pollNow(),
        MacRuntimeManager.inspect(ctx), MacRuntimeManager.importStatus(), share);
    } catch (error) {
      this.failed = true;
      this.result = '导出失败，请检查下载目录和剩余空间。' + String(error);
    } finally { this.exporting = false; }
  }

  private parsedLogs(): string[] {
    try {
      const list = JSON.parse(this.logsJson) as string[];
      if (Array.isArray(list)) { return list; }
    } catch (_) {
      // Fall through.
    }
    return [];
  }

  private rssText(): string {
    return this.rssKiB > 0 ? (this.rssKiB / 1024).toFixed(1) + ' MiB' : '—';
  }

  build() {
    Column({ space: 16 }) {
      Column({ space: 12 }) {
        Row({ space: 12 }) {
          Column({ space: 4 }) {
            Row({ space: 8 }) {
              Circle({ width: 8, height: 8 })
                .fill(this.running ? $r('app.color.mac_success') : $r('app.color.mac_muted'))
              Text(this.running ? 'macOS 会话运行中' : '当前无活跃 macOS 会话')
                .fontSize(16).fontWeight(FontWeight.Bold).fontColor($r('app.color.mac_text'))
            }
            Text(this.running ?
              ('模式：' + this.mode + ' · 已运行 ' + this.elapsedSec + ' s · 宿主 RSS ' + this.rssText()) :
              '可导出最近的诊断日志，无需重新启动桌面。')
              .fontSize(12).fontColor($r('app.color.mac_muted'))
            if (this.bootUuid) {
              Text('Boot UUID: ' + this.bootUuid)
                .fontSize(11).fontFamily('monospace').fontColor($r('app.color.mac_muted'))
            }
          }.alignItems(HorizontalAlign.Start).layoutWeight(1)

          if (this.running) {
            Button('返回画面', { type: ButtonType.Capsule }).height(36).fontSize(12.5)
              .padding({ left: 14, right: 14 })
              .backgroundColor($r('app.color.mac_selected')).fontColor($r('app.color.mac_accent'))
              .onClick(() => { MacRuntimeManager.openExistingSession(); })
            Button('停止会话', { type: ButtonType.Capsule }).height(36).fontSize(12.5)
              .padding({ left: 14, right: 14 })
              .backgroundColor($r('app.color.mac_danger_bg')).fontColor($r('app.color.mac_danger'))
              .onClick(() => {
                MacRuntimeManager.stop();
                this.onNotice('已发送停止信号回收 macOS 原生子进程。', false);
              })
          }
        }.width('100%')

        // Key Subsystem Summary Rows
        Column({ space: 8 }) {
          Row() {
            Text('当前阶段').fontSize(13).fontColor($r('app.color.mac_text_secondary')).layoutWeight(1)
            Text(this.stageDetail || '空闲').fontSize(13).fontWeight(FontWeight.Medium)
              .fontColor($r('app.color.mac_text'))
          }.width('100%').padding(12).borderRadius(12).backgroundColor($r('app.color.mac_surface_alt'))

          Row() {
            Text('GPU 宿主服务 (reims-vgpu' + (this.gpuName ? ' / ' + this.gpuName : '') + ')').fontSize(13)
              .fontColor($r('app.color.mac_text_secondary')).layoutWeight(1)
            Text(this.gpuState === 'ready' ? '已就绪' : (this.gpuState === 'starting' ? '启动中' : this.gpuState))
              .fontSize(12).fontWeight(FontWeight.Medium)
              .fontColor(this.gpuState === 'ready' ? $r('app.color.mac_success') : $r('app.color.mac_muted'))
          }.width('100%').padding(12).borderRadius(12).backgroundColor($r('app.color.mac_surface_alt'))
        }.width('100%')
      }
      .width('100%').padding(20).borderRadius(18)
      .backgroundColor($r('app.color.mac_surface'))
      .border({ width: 0.6, color: $r('app.color.mac_border') })

      Column({ space: 10 }) {
        Text('诊断日志').fontSize(16).fontWeight(FontWeight.Bold).fontColor($r('app.color.mac_text'))
        Text('包含设备型号、版本、镜像准备、会话、内存、Vulkan 初始化、图形性能和异常记录。不会收集输入内容或个人文件。')
          .fontSize(12).fontColor($r('app.color.mac_text_secondary'))
        Row({ space: 12 }) {
          Button(this.exporting ? '处理中…' : '导出诊断日志').id('mac-export-logs').height(38).fontSize(13)
            .layoutWeight(1).enabled(!this.exporting)
            .backgroundColor($r('app.color.mac_accent_fill')).fontColor($r('app.color.mac_on_accent'))
            .onClick(() => { this.exportLogs(false); })
          Button('分享日志').id('mac-share-logs').height(38).fontSize(13)
            .layoutWeight(1).enabled(!this.exporting)
            .backgroundColor($r('app.color.mac_selected')).fontColor($r('app.color.mac_accent'))
            .onClick(() => { this.exportLogs(true); })
        }.width('100%')
        Text(this.result || '导出到系统下载目录，保留最近两份 ZIP。仅在你选择分享对象后发送。')
          .fontSize(12).fontColor(this.failed ? $r('app.color.mac_danger') : $r('app.color.mac_muted'))
          .copyOption(CopyOptions.LocalDevice)
      }
      .width('100%').padding(20).borderRadius(18).alignItems(HorizontalAlign.Start)
      .backgroundColor($r('app.color.mac_surface'))
      .border({ width: 0.6, color: $r('app.color.mac_border') })

      // Live Ring-Buffer Log Console
      Column({ space: 10 }) {
        Row() {
          Text('实时子进程日志（最近 ' + this.parsedLogs().length + ' 行）')
            .fontSize(14).fontWeight(FontWeight.Medium).fontColor($r('app.color.mac_text')).layoutWeight(1)
          Button('刷新', { type: ButtonType.Capsule }).height(30).fontSize(11.5)
            .padding({ left: 12, right: 12 })
            .backgroundColor($r('app.color.mac_surface_alt')).fontColor($r('app.color.mac_text'))
            .onClick(() => { MacRuntimeManager.pollNow(); })
        }.width('100%')

        Scroll() {
          Text(this.parsedLogs().length > 0 ? this.parsedLogs().join('\n') : '暂无实时日志输出。')
            .fontFamily('monospace').fontSize(11.5).fontColor($r('app.color.mac_text_secondary'))
            .width('100%').copyOption(CopyOptions.InApp)
        }
        .width('100%').height(280).padding(14).borderRadius(12)
        .backgroundColor($r('app.color.mac_surface_alt'))
        .align(Alignment.TopStart)
      }
      .width('100%').padding(20).borderRadius(18)
      .backgroundColor($r('app.color.mac_surface'))
      .border({ width: 0.6, color: $r('app.color.mac_border') })
    }.width('100%')
  }
}
