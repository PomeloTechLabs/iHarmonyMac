// SPDX-License-Identifier: GPL-3.0-or-later
import { desktopFiles } from '../runtime/MacStorage';
import { common } from '@kit.AbilityKit';
import { statfs } from '@kit.CoreFileKit';
import { formatByteSize, StorageCategory, StorageReport } from '../model/MacModels';
import { MacRuntimeManager } from '../runtime/MacRuntimeManager';

@Component
export struct StorageCleanupPanel {
  @StorageLink('macSessionRunning') private sessionRunning: boolean = false;
  onNotice: (text: string, isError: boolean) => void = () => {};

  @State private report: StorageReport | undefined = undefined;
  @State private scanning: boolean = false;
  @State private capacity: string = '';
  @State private cleaning: boolean = false;
  private scanId: number = 0;

  private context(): common.UIAbilityContext {
    return this.getUIContext().getHostContext() as common.UIAbilityContext;
  }

  aboutToAppear(): void {
    void this.scan();
  }

  aboutToDisappear(): void {
    ++this.scanId;
    this.scanning = false;
  }

  private async scan(): Promise<void> {
    if (this.scanning) { return; }
    const id = ++this.scanId;
    this.scanning = true;
    const path = desktopFiles(this.context());
    try {
      const total = await statfs.getTotalSize(path);
      const free = await statfs.getFreeSize(path);
      if (this.scanId !== id) { return; }
      this.capacity = total > 0 && free >= 0 && free <= total ?
        '宿主磁盘可用 ' + (free / 1e9).toFixed(2) + ' GB，共 ' + (total / 1e9).toFixed(2) + ' GB' : '暂时无法读取磁盘容量';
    } catch (_) {
      if (this.scanId !== id) { return; }
      this.capacity = '暂时无法读取磁盘容量';
    }
    try {
      const report = await MacRuntimeManager.scanStorage(this.context());
      if (this.scanId === id) { this.report = report; }
    } catch (_) {
      if (this.scanId === id) { this.onNotice('存储统计失败，请重新扫描。', true); }
    } finally {
      if (this.scanId === id) { this.scanning = false; }
    }
  }

  private runCleanup(): void {
    if (this.cleaning) { return; }
    if (this.sessionRunning) {
      this.onNotice('请先停止运行中的 macOS 会话后再执行安全清理。', true);
      return;
    }
    this.cleaning = true;
    try {
      const res = MacRuntimeManager.cleanup(this.context());
      if (res.ok) {
        this.onNotice(res.message + ' · 移除 ' + res.removedFiles + ' 个文件，释放 ' + formatByteSize(res.freedBytes), false);
        void this.scan();
      } else {
        this.onNotice(res.message, true);
      }
    } finally {
      this.cleaning = false;
    }
  }

  private categoryLabel(id: string): string {
    switch (id) {
      case 'system': return 'macOS System 与 Cryptex（只读）';
      case 'activeData': return '当前活动 Data 卷';
      case 'standbyData': return '备用 Data 卷（macos-test-profile）';
      case 'pacCache': return 'Native PAC 缓存与原生切片';
      case 'minimalRoot': return '精简启动卷（macos-root）';
      case 'session': return '会话暂存与共享状态';
      case 'inbox': return '镜像导入收件箱（可清理）';
      default: return id;
    }
  }

  private categoryColor(id: string): string {
    switch (id) {
      case 'system': return '#0071E3';
      case 'activeData': return '#1D946B';
      case 'standbyData': return '#8B5CF6';
      case 'pacCache': return '#0EA5E9';
      case 'minimalRoot': return '#64748B';
      case 'session': return '#E5A93C';
      case 'inbox': return '#F97316';
      default: return '#64748B';
    }
  }

  private barItems(): StorageCategory[] {
    if (!this.report || this.report.totalBytes <= 0) { return []; }
    const total = this.report.totalBytes;
    return this.report.categories.filter((c: StorageCategory) => c.bytes > 0 && c.bytes * 100 / total >= 0.5);
  }

  private barWeight(item: StorageCategory): number {
    return Math.max(1, Math.round(item.bytes / 1048576));
  }

  build() {
    Column({ space: 16 }) {
      Column({ space: 14 }) {
        Row({ space: 12 }) {
          Column({ space: 4 }) {
            Text('容器存储空间统计').fontSize(16).fontWeight(FontWeight.Bold).fontColor($r('app.color.mac_text'))
            if (this.capacity) {
              Text(this.capacity).fontSize(13).fontColor($r('app.color.mac_text'))
            }
            Text(this.report ?
              ((this.report.complete ? '容器占用 ' : '已扫描到 ') + formatByteSize(this.report.totalBytes) +
                (this.report.complete ? '' : '（未完成的项目不计入总量）')) :
              (this.scanning ? '正在扫描应用私有目录…' : '未获取到统计结果'))
              .fontSize(12).fontColor($r('app.color.mac_muted'))
          }.alignItems(HorizontalAlign.Start).layoutWeight(1)

          Button(this.scanning ? '扫描中…' : '重新扫描', { type: ButtonType.Capsule })
            .height(34).fontSize(12).padding({ left: 14, right: 14 })
            .backgroundColor($r('app.color.mac_selected')).fontColor($r('app.color.mac_accent'))
            .enabled(!this.scanning)
            .onClick(() => { void this.scan(); })
        }.width('100%')

        // Segmented Color Bar (HSL StorageSettings style)
        if (this.barItems().length > 0) {
          Row({ space: 2 }) {
            ForEach(this.barItems(), (item: StorageCategory) => {
              Rect().height(12).radius(4).layoutWeight(this.barWeight(item))
                .fill(this.categoryColor(item.id))
            }, (item: StorageCategory) => item.id)
          }.width('100%').padding({ top: 2, bottom: 2 })
        }

        if (this.report) {
          Column({ space: 8 }) {
            ForEach(this.report.categories, (item: StorageCategory) => {
              Row({ space: 10 }) {
                Circle({ width: 9, height: 9 }).fill(this.categoryColor(item.id))
                Column({ space: 2 }) {
                  Text(this.categoryLabel(item.id)).fontSize(13).fontWeight(FontWeight.Medium)
                    .fontColor($r('app.color.mac_text'))
                  Text(item.files + ' 个文件').fontSize(11).fontColor($r('app.color.mac_muted'))
                }.alignItems(HorizontalAlign.Start).layoutWeight(1)
                Text(!this.report?.complete && item.files === 0 && item.bytes === 0 ? '未确认' : formatByteSize(item.bytes))
                  .fontSize(13).fontFamily('monospace')
                  .fontColor($r('app.color.mac_text_secondary'))
              }
              .width('100%').padding(12).borderRadius(12).backgroundColor($r('app.color.mac_surface_alt'))
            }, (item: StorageCategory) => item.id + ':' + item.bytes)
          }.width('100%')
        }

        Divider().strokeWidth(0.5).color($r('app.color.mac_border'))

        Row({ space: 12 }) {
          Text('仅清理导入收件箱和会话中的临时文件。已导入的系统、个人文件和下载目录中的镜像会保留。')
            .fontSize(11.5).fontColor($r('app.color.mac_muted')).layoutWeight(1).lineHeight(17)
          Button(this.cleaning ? '清理中…' : '安全清理缓存', { type: ButtonType.Capsule })
            .height(36).fontSize(12.5).fontWeight(FontWeight.Medium).padding({ left: 16, right: 16 })
            .backgroundColor($r('app.color.mac_accent_fill')).fontColor($r('app.color.mac_on_accent'))
            .enabled(!this.scanning && !this.cleaning && !this.sessionRunning)
            .onClick(() => { this.runCleanup(); })
        }.width('100%')
      }
      .width('100%').padding(20).borderRadius(18)
      .backgroundColor($r('app.color.mac_surface'))
      .border({ width: 0.6, color: $r('app.color.mac_border') })
    }.width('100%')
  }
}
