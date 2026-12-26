// SPDX-License-Identifier: GPL-3.0-or-later
import { common } from '@kit.AbilityKit';
import { fileIo, picker, statfs } from '@kit.CoreFileKit';
import { TECH_PREVIEW } from '../runtime/MacStorage';
import {
  EnvironmentStatus,
  formatByteSize,
  ImportStatus
} from '../model/MacModels';
import { MacRuntimeManager } from '../runtime/MacRuntimeManager';

const RESTORE_URL: string = 'https://updates.cdn-apple.com/2026FallFCS/c202a724-db7e-4d56-917b-110aa0226507/UniversalMac_27.2.1_26B131_Restore.ipsw';

@Component
export struct ImageVolumeManager {
  @Prop env: EnvironmentStatus;
  onRefresh: () => void = () => {};
  onNotice: (text: string, isError: boolean) => void = () => {};
  onLaunch: (compatibility: boolean) => void = () => {};

  @Prop @Watch('onImportChanged') importState: ImportStatus;
  onImportStarted: () => void = () => {};
  @State private choosing: boolean = false;
  @State private password: string = '';
  @State private confirmation: string = '';
  @State private automatic: boolean = false;
  @State private space: string = '';
  @State private graphics: string = '';
  @State private switching: boolean = false;

  private context(): common.UIAbilityContext {
    return this.getUIContext().getHostContext() as common.UIAbilityContext;
  }

  aboutToAppear(): void {
    void this.checkSpace();
    if (TECH_PREVIEW && !this.env.sessionRunning) {
      this.graphics = '正在检查 Vulkan 图形设备…';
      MacRuntimeManager.graphicsCheck().then((summary: string) => { this.graphics = summary; });
    }
  }

  private async checkSpace(): Promise<void> {
    try {
      const free = await statfs.getFreeSize(this.context().filesDir);
      this.space = '本机可用 ' + (free / 1073741824).toFixed(1) + ' GiB';
    } catch (_) {
      this.space = '';
    }
  }

  private validPassword(): boolean {
    return /^[!-~]{6,64}$/.test(this.password) && this.confirmation === this.password;
  }

  private readyToImport(): boolean {
    return this.validPassword() && (!TECH_PREVIEW || this.automatic);
  }

  private onImportChanged(): void {
    if (!this.importState.active) { void this.checkSpace(); }
  }

  aboutToDisappear(): void {
    this.password = '';
    this.confirmation = '';
  }

  private async pickAndImportArchive(app: boolean = false): Promise<void> {
    if (this.choosing || this.importState.active || this.env.sessionRunning) { return; }
    if (app ? !this.env.fullImportReady : (this.env.fullImportReady || !this.readyToImport())) { return; }
    this.choosing = true;
    try {
      const options = new picker.DocumentSelectOptions();
      options.maxSelectNumber = 1;
      options.fileSuffixFilters = app ? ['Mac 应用安装包|.dmg'] : ['macOS 恢复镜像|.ipsw'];
      const selected = await new picker.DocumentViewPicker(this.context()).select(options);
      if (!selected || selected.length === 0) { return; }
      const uri = selected[0];
      const parts = uri.split('/');
      const rawName = decodeURIComponent(parts[parts.length - 1] || 'macOS.ipsw');
      const opened = fileIo.openSync(uri, fileIo.OpenMode.READ_ONLY);
      try {
        const code = app ? MacRuntimeManager.installApplication(this.context(), opened.fd) :
          MacRuntimeManager.startImport(this.context(), opened.fd, rawName, this.password, this.automatic);
        if (code !== 0) {
          this.onNotice(code === -16 ? '请先停止会话并等待其他导入任务结束。' :
            code === -17 ? '已有系统卷，请重新检测或启动 macOS。' :
            '无法开始导入（错误码 ' + code + '）', true);
        } else {
          this.password = '';
          this.confirmation = '';
          this.onNotice('', false);
          this.onImportStarted();
        }
      } finally {
        fileIo.closeSync(opened);
      }
    } catch (error) {
      this.onNotice('选择镜像文件未完成：' + String(error), true);
    } finally {
      this.choosing = false;
    }
  }

  private switchVolume(target: string): void {
    if (this.switching) { return; }
    if (this.env.sessionRunning) {
      this.onNotice('请先停止运行中的 macOS 会话，再切换活动 Data 卷。', true);
      return;
    }
    this.switching = true;
    try {
      const code = MacRuntimeManager.switchDataVolume(this.context(), target);
      if (code === 0) {
        this.onNotice(target === 'finder' ? '已原子切换活动卷至：Finder 独立 Data 卷' : '已原子切换活动卷至：原版首次设置 Data 卷', false);
        this.onRefresh();
      } else {
        this.onNotice('切换数据卷失败（错误码 ' + code + '），请确认已导入双卷配置。', true);
      }
    } finally {
      this.switching = false;
    }
  }

  private importProgressPercent(): number {
    if (this.importState.bytesTotal <= 0) { return 0; }
    return Math.min(100, Math.round(this.importState.bytesCopied * 100 / this.importState.bytesTotal));
  }

  @Builder
  private volumeCard(title: string, subtitle: string, desc: string, target: string, isActive: boolean, inode: number) {
    Column({ space: 10 }) {
      Row({ space: 8 }) {
        Column({ space: 3 }) {
          Row({ space: 8 }) {
            Text(title).fontSize(15).fontWeight(FontWeight.Bold).fontColor($r('app.color.mac_text'))
            Text(isActive ? '活动挂载' : '待机')
              .fontSize(11).fontWeight(FontWeight.Medium)
              .fontColor(isActive ? $r('app.color.mac_success') : $r('app.color.mac_muted'))
              .padding({ left: 8, right: 8, top: 2, bottom: 2 }).borderRadius(10)
              .backgroundColor(isActive ? $r('app.color.mac_success_bg') : $r('app.color.mac_surface_alt'))
          }
          Text(subtitle + (inode > 0 ? (' · inode ' + inode) : ''))
            .fontSize(11.5).fontFamily('monospace').fontColor($r('app.color.mac_muted'))
        }.alignItems(HorizontalAlign.Start).layoutWeight(1)
      }.width('100%')

      Text(desc).fontSize(12).fontColor($r('app.color.mac_text_secondary')).lineHeight(18)

      Row({ space: 8 }) {
        Button(isActive ? '当前活动卷' : '切换为活动卷', { type: ButtonType.Capsule })
          .height(34).fontSize(12).fontWeight(FontWeight.Medium).padding({ left: 14, right: 14 })
          .backgroundColor(isActive ? $r('app.color.mac_surface_alt') : $r('app.color.mac_accent_fill'))
          .fontColor(isActive ? $r('app.color.mac_muted') : $r('app.color.mac_on_accent'))
          .enabled(!isActive && !this.switching && this.env.testProfileReady && !this.env.sessionRunning)
          .onClick(() => { this.switchVolume(target); })
      }.width('100%')
    }
    .width('100%').padding(18).borderRadius(16)
    .backgroundColor($r('app.color.mac_surface'))
    .border({
      width: isActive ? 1.5 : 0.6,
      color: isActive ? $r('app.color.mac_accent_fill') : $r('app.color.mac_border')
    })
  }

  build() {
    Column({ space: 18 }) {
      Column({ space: 12 }) {
        Image($r('app.media.app_icon')).width(48).height(48).borderRadius(12).draggable(false)
        Text(this.env.fullImportReady ? 'macOS 已准备' : '导入 macOS 恢复镜像')
          .fontSize(22).fontWeight(FontWeight.Bold).fontColor($r('app.color.mac_text'))
        if (TECH_PREVIEW && this.graphics.length > 0 && !this.env.sessionRunning) {
          Text(this.graphics).id('mac-vulkan-summary').fontSize(13).fontColor($r('app.color.mac_text_secondary'))
        }
        if (!this.env.fullImportReady) {
          Text('请使用有权使用的 Apple Silicon 恢复镜像。仅支持 macOS 27.2.1（26B131）。')
            .fontSize(14).fontColor($r('app.color.mac_text_secondary')).lineHeight(22)
          Text('镜像约 23.8 GiB，下载完成后还需至少 40 GiB 空间。导入时请保持联网、接通电源并留在应用内。' +
            (this.importState.active ? '' : this.space))
            .fontSize(12).fontColor($r('app.color.mac_muted'))
          if (!this.importState.active) {
            Hyperlink(RESTORE_URL, '从 Apple 下载 IPSW ↗').color($r('app.color.mac_accent'))
            Divider().strokeWidth(0.5).color($r('app.color.mac_border'))
            Text('创建本地账户 vintage').fontSize(16).fontWeight(FontWeight.Medium).fontColor($r('app.color.mac_text'))
            Text('只用于此桌面。请设置单独的密码并妥善保存，不要使用 Apple 账户密码。')
              .fontSize(12).fontColor($r('app.color.mac_text_secondary'))
            Flex({ wrap: FlexWrap.Wrap }) {
              TextInput({ placeholder: '6 至 64 位英文字母、数字或英文符号', text: this.password })
                .type(InputType.Password).maxLength(64).enableAutoFill(false).height(42).width('48%')
                .margin({ right: '2%' }).fontSize(14).onChange((value: string) => { this.password = value; })
              TextInput({ placeholder: '再次输入密码', text: this.confirmation })
                .type(InputType.Password).maxLength(64).enableAutoFill(false).height(42).width('48%')
                .fontSize(14).onChange((value: string) => { this.confirmation = value; })
            }.width('100%')
            if (this.confirmation.length > 0 && !this.validPassword()) {
              Text(this.password !== this.confirmation ? '两次输入的密码不一致' : '请检查密码长度和字符，不支持空格。')
                .fontSize(12).fontColor($r('app.color.mac_danger'))
            }
            Row({ space: 10 }) {
              Toggle({ type: ToggleType.Switch, isOn: this.automatic })
                .onChange((value: boolean) => { this.automatic = value; })
              Text('自动登录桌面').fontSize(14).fontColor($r('app.color.mac_text'))
            }
            if (TECH_PREVIEW) {
              Text('手动登录可能停在黑屏。此预览版需开启自动登录才能导入。登录信息可从本地数据卷还原，仅建议在个人设备上使用。')
                .fontSize(12).fontColor($r('app.color.mac_warning')).lineHeight(18)
            } else if (this.automatic) {
              Text('macOS 会在本地数据卷保存可还原的登录信息。请仅在个人设备开启。')
                .fontSize(12).fontColor($r('app.color.mac_warning'))
            }
          }
        }
        if (this.env.fullImportReady && !this.importState.active) {
          Row({ space: 10 }) {
            Button(this.env.sessionRunning ? '返回 macOS' : '启动 macOS')
              .height(42).backgroundColor($r('app.color.mac_accent_fill')).fontColor($r('app.color.mac_on_accent'))
              .onClick(() => { this.onLaunch(false); })
            if (TECH_PREVIEW && this.env.localRestoreReady && !this.env.sessionRunning) {
              Button('兼容启动').id('mac-image-compat-launch')
                .height(42).backgroundColor($r('app.color.mac_selected')).fontColor($r('app.color.mac_accent'))
                .onClick(() => { this.onLaunch(true); })
            }
          }
          if (TECH_PREVIEW && this.env.localRestoreReady && !this.env.sessionRunning) {
            Text('兼容启动使用 Vulkan 回读和 1536 × 1024 分辨率，画面可能较慢。切换模式前请完全退出应用。')
              .fontSize(12).fontColor($r('app.color.mac_muted')).lineHeight(18)
          }
        } else if (!this.importState.active) {
          Button(this.choosing ? '正在选择…' : '选择 IPSW 文件')
            .height(42).backgroundColor($r('app.color.mac_accent_fill')).fontColor($r('app.color.mac_on_accent'))
            .enabled(this.readyToImport() && !this.choosing && !this.env.sessionRunning)
            .onClick(() => { void this.pickAndImportArchive(); })
        }

        if (this.importState.active || this.importState.done || this.importState.failed) {
          Column({ space: 8 }) {
            Row() {
              Text(this.importState.stage).fontSize(12.5).fontWeight(FontWeight.Medium)
                .fontColor(this.importState.failed ? $r('app.color.mac_danger') : $r('app.color.mac_text'))
                .layoutWeight(1).maxLines(2)
              if (this.importState.active) {
                Button('取消', { type: ButtonType.Capsule }).height(28).fontSize(11.5)
                  .padding({ left: 12, right: 12 })
                  .backgroundColor($r('app.color.mac_danger_bg')).fontColor($r('app.color.mac_danger'))
                  .onClick(() => { MacRuntimeManager.abortImport(); })
              }
            }.width('100%')

            if (this.importState.active) {
              if (this.importState.bytesTotal > 0) {
                Progress({ value: this.importProgressPercent(), total: 100, type: ProgressType.Linear })
                  .width('100%').color($r('app.color.mac_accent_fill'))
              }
              Text(this.importState.fileName + (this.importState.bytesTotal === 83 ?
                ' · ' + this.importState.bytesCopied + ' / 83' : (this.importState.bytesCopied > 0 ?
                ' · ' + formatByteSize(this.importState.bytesCopied) : '')))
                .fontSize(11).fontColor($r('app.color.mac_muted'))
            } else if (this.importState.error) {
              Text(this.importState.error).fontSize(11.5).fontColor($r('app.color.mac_danger'))
            } else if (this.importState.savedPath) {
              Text('类型：' + this.importState.detectedKind + ' · 大小：' + formatByteSize(this.importState.bytesCopied))
                .fontSize(11.5).fontColor($r('app.color.mac_success'))
            }
          }
          .width('100%').padding(12).borderRadius(12).backgroundColor($r('app.color.mac_surface_alt'))
        }
      }
      .width('100%').padding(24).borderRadius(18).alignItems(HorizontalAlign.Start)
      .backgroundColor($r('app.color.mac_surface'))
      .border({ width: 0.6, color: $r('app.color.mac_border') })

      if (this.env.fullImportReady || this.env.minimalRootReady) {
      // System & Cryptex Read-only Image Status
      Column({ space: 12 }) {
        Text(TECH_PREVIEW ? '本机系统' : '已部署系统镜像（只读 System + Cryptex + Native PAC）')
          .fontSize(14).fontWeight(FontWeight.Medium).fontColor($r('app.color.mac_text'))

        Row({ space: 14 }) {
          Stack({ alignContent: Alignment.Center }) {
            Text('27').fontSize(18).fontWeight(FontWeight.Bold).fontColor(Color.White)
          }
          .width(48).height(48).borderRadius(14)
          .linearGradient({ angle: 135, colors: [['#0071E3', 0], ['#0EA5E9', 1]] })

          Column({ space: 4 }) {
            Row({ space: 8 }) {
              Text(this.env.fullImportReady ? 'macOS 27.2.1 (26B131) 完整卷' :
                (this.env.minimalRootReady ? 'macOS 精简启动卷 (macos-root)' : '尚未导入 macOS 系统卷'))
                .fontSize(15).fontWeight(FontWeight.Bold).fontColor($r('app.color.mac_text'))
              Text(this.env.fullImportReady ? '已就绪' : (this.env.minimalRootReady ? '精简卷' : '缺失'))
                .fontSize(11).fontWeight(FontWeight.Medium)
                .fontColor(this.env.fullImportReady ? $r('app.color.mac_success') : $r('app.color.mac_warning'))
                .padding({ left: 8, right: 8, top: 2, bottom: 2 }).borderRadius(10)
                .backgroundColor(this.env.fullImportReady ? $r('app.color.mac_success_bg') : $r('app.color.mac_warning_bg'))
            }
            Text(this.env.localRestoreReady ? '中文桌面 · 本地账户 vintage' : 'Native PAC 缓存：' + (this.env.nativeCacheReady ? '已就绪' : '未配置') +
              ' · 原生切片索引：' + (this.env.nativeImagesReady ? '已就绪' : '未配置'))
              .fontSize(12).fontColor($r('app.color.mac_muted'))
          }.alignItems(HorizontalAlign.Start).layoutWeight(1)

          Button('重新检测', { type: ButtonType.Capsule }).height(34).fontSize(12)
            .padding({ left: 14, right: 14 })
            .backgroundColor($r('app.color.mac_selected')).fontColor($r('app.color.mac_accent'))
            .onClick(() => { this.onRefresh(); this.onNotice('已重新核对本地系统镜像与卷状态', false); })
        }
        .width('100%').padding(18).borderRadius(16)
        .backgroundColor($r('app.color.mac_surface'))
        .border({ width: 0.6, color: $r('app.color.mac_border') })
      }.width('100%').alignItems(HorizontalAlign.Start)

      if (this.env.fullImportReady && this.env.localRestoreReady) {
      Column({ space: 12 }) {
        Text('应用安装')
          .fontSize(14).fontWeight(FontWeight.Medium).fontColor($r('app.color.mac_text'))

        Row({ space: 14 }) {
          Stack({ alignContent: Alignment.Center }) {
            Text('DMG').fontSize(13).fontWeight(FontWeight.Bold).fontFamily('monospace')
              .fontColor($r('app.color.mac_accent'))
          }
          .width(48).height(48).borderRadius(14)
          .backgroundColor($r('app.color.mac_selected'))

          Column({ space: 4 }) {
            Row({ space: 8 }) {
              Text('安装 Mac 应用（DMG）')
                .fontSize(15).fontWeight(FontWeight.Bold).fontColor($r('app.color.mac_text'))
              Text('APFS / HFS+')
                .fontSize(11).fontWeight(FontWeight.Medium)
                .fontColor($r('app.color.mac_muted'))
                .padding({ left: 8, right: 8, top: 2, bottom: 2 }).borderRadius(10)
                .backgroundColor($r('app.color.mac_surface_alt'))
            }
            Text(this.env.sessionRunning ?
              '请先停止运行中的 macOS 会话，再导入 DMG 安装包。' :
              '支持导入任意标准 macOS 应用 DMG（含微信等第三方应用），自动安装至访达「应用程序」，已有同名应用将保留。')
              .fontSize(12).fontColor($r('app.color.mac_muted')).lineHeight(18)
          }.alignItems(HorizontalAlign.Start).layoutWeight(1)

          Button(this.choosing ? '正在选择…' : '导入 DMG', { type: ButtonType.Capsule }).id('mac-install-dmg')
            .height(34).fontSize(12).fontWeight(FontWeight.Medium).padding({ left: 14, right: 14 })
            .backgroundColor($r('app.color.mac_selected')).fontColor($r('app.color.mac_accent'))
            .enabled(!this.choosing && !this.importState.active && !this.env.sessionRunning)
            .onClick(() => { void this.pickAndImportArchive(true); })
        }
        .width('100%').padding(18).borderRadius(16)
        .backgroundColor($r('app.color.mac_surface'))
        .border({ width: 0.6, color: $r('app.color.mac_border') })
      }.width('100%').alignItems(HorizontalAlign.Start)
      }

      if (this.env.testProfileReady) {
      Column({ space: 10 }) {
        Row() {
          Text('用户数据卷（System/Volumes/Data）')
            .fontSize(14).fontWeight(FontWeight.Medium).fontColor($r('app.color.mac_text')).layoutWeight(1)
          Text(this.env.testProfileReady ? '双卷原子交换可用' : '单卷模式')
            .fontSize(11.5).fontColor($r('app.color.mac_muted'))
        }.width('100%')

        this.volumeCard(
          'Finder 独立 Data 卷',
          '预置测试账户 UID 501',
          '跳过首次设置向导，直接进入自动登录、控制台 UID 501 与 gui/501 Finder/Dock 会话，适合日常测试与应用持久化。',
          'finder',
          this.env.activeVolume === 'finder',
          this.env.testInode
        )
        this.volumeCard(
          '原版首次设置 Data 卷',
          '原版恢复镜像 Data 模板',
          '保留原版恢复镜像模板，用于验证语言选择器与 SetupAssistant 首次设置流程。通过 renameat2(RENAME_EXCHANGE) 与独立卷原子交换，互不覆盖。',
          'setup',
          this.env.activeVolume === 'setup',
          this.env.originalInode
        )
      }.width('100%').alignItems(HorizontalAlign.Start)
      }
      }
    }.width('100%')
  }
}
