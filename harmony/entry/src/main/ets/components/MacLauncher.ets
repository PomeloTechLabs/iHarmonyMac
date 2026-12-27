// SPDX-License-Identifier: GPL-3.0-or-later
import { TECH_PREVIEW } from '../runtime/MacStorage';
import { window } from '@kit.ArkUI';
import { bundleManager, common } from '@kit.AbilityKit';
import {
  defaultLaunchPreferences,
  emptyEnvironmentStatus,
  emptyImportStatus,
  ImportStatus,
  EnvironmentStatus,
  LaunchPreferences
} from '../model/MacModels';
import { MacPreferences } from '../runtime/MacPreferences';
import { MacRuntimeManager } from '../runtime/MacRuntimeManager';
import { ImageVolumeManager } from './ImageVolumeManager';
import { SharedFolderPanel } from './SharedFolderPanel';
import { StorageCleanupPanel } from './StorageCleanupPanel';
import { RunningProcessesPanel } from './RunningProcessesPanel';
import { RuntimeConfigPanel } from './RuntimeConfigPanel';

function launcherSubtitle(): string {
  if (!TECH_PREVIEW) { return '桌面兼容环境'; }
  try {
    const info = bundleManager.getBundleInfoForSelfSync(bundleManager.BundleFlag.GET_BUNDLE_INFO_DEFAULT);
    if (info.versionName) { return '鸿蒙桌面 · ' + info.versionName; }
  } catch (_) {}
  return '鸿蒙桌面';
}

@Component
export struct MacLauncher {
  @StorageLink('macSessionRunning') @Watch('onSessionChanged') private sessionRunning: boolean = false;
  @StorageLink('macHostNetwork') private hostNetwork: string = '检测中';
  @StorageLink('macSessionMode') private sessionMode: string = '';
  @StorageLink('macGpuState') private gpuState: string = 'idle';
  @StorageLink('macGpuName') private gpuName: string = '';
  @StorageLink('macPreviousOom') private previousOom: string = 'waiting';

  @State private page: number = 0; // 0=Workspace, 1=Images, 2=Shared, 3=Storage, 4=Processes, 5=Settings
  @State private sidebarExpanded: boolean = true;
  @State private compact: boolean = false;
  @State private headerBlurred: boolean = false;
  @State private env: EnvironmentStatus = emptyEnvironmentStatus();
  @State private prefs: LaunchPreferences = defaultLaunchPreferences();
  @State private targetVolume: string = 'finder';
  @State private notice: string = '';
  @State private noticeError: boolean = false;
  @State private launching: boolean = false;

  @State private importState: ImportStatus = emptyImportStatus();
  private importTimer: number = -1;
  private scroller: Scroller = new Scroller();
  private readonly subtitle: string = launcherSubtitle();

  private context(): common.UIAbilityContext {
    return this.getUIContext().getHostContext() as common.UIAbilityContext;
  }

  aboutToAppear(): void {
    const ctx = this.context();
    MacRuntimeManager.attachContext(ctx);
    this.prefs = MacPreferences.loadLaunch(ctx);
    AppStorage.setOrCreate('macHudMode', this.prefs.hudMode);
    AppStorage.setOrCreate('macHudTransparency', this.prefs.hudTransparency);
    this.refreshEnvironment();
    this.pollImport();
    if (!this.env.fullImportReady && !this.env.minimalRootReady && !this.env.sessionRunning) {
      this.page = 1;
    }
  }

  aboutToDisappear(): void {
    this.stopImportPolling();
  }

  // The import belongs to the launcher, even while the image page is hidden.
  private async keepAwake(active: boolean): Promise<void> {
    try {
      const main = await window.getLastWindow(this.context());
      await main.setWindowKeepScreenOn(active);
    } catch (_) {}
  }

  private startImportPolling(): void {
    if (this.importTimer >= 0) { return; }
    void this.keepAwake(true);
    this.importTimer = setInterval(() => { this.pollImport(); }, 400);
  }

  private stopImportPolling(): void {
    if (this.importTimer >= 0) {
      void this.keepAwake(false);
      clearInterval(this.importTimer);
      this.importTimer = -1;
    }
  }

  private pollImport(): void {
    const status = MacRuntimeManager.importStatus();
    this.importState = status;
    if (status.active) {
      this.startImportPolling();
    } else {
      this.stopImportPolling();
      if (status.done) {
        this.refreshEnvironment();
      }
    }
  }

  private onSessionChanged(): void {
    this.refreshEnvironment();
  }

  private refreshEnvironment(): void {
    const inspected = MacRuntimeManager.inspect(this.context());
    this.env = inspected;
    if (inspected.activeVolume === 'finder' || inspected.activeVolume === 'setup') {
      this.targetVolume = inspected.activeVolume;
    }
  }

  private showNotice(text: string, isError: boolean): void {
    this.notice = text;
    this.noticeError = isError;
  }

  private expanded(): boolean {
    return this.sidebarExpanded && !this.compact;
  }

  private pageTitle(): string {
    switch (this.page) {
      case 0: return '工作空间';
      case 1: return this.env.fullImportReady ? '镜像与卷管理' : '准备 macOS';
      case 2: return '共享文件';
      case 3: return '存储与清理';
      case 4: return '运行与日志';
      default: return TECH_PREVIEW ? '偏好设置' : '配置与诊断';
    }
  }

  private pageSubtitle(): string {
    switch (this.page) {
      case 0: return '在鸿蒙设备上运行旧柚果易通桌面环境。';
      case 1: return this.env.fullImportReady ? '查看已准备的系统和数据卷。' : '选择自备的恢复镜像，准备本地桌面。';
      case 2: return '在鸿蒙宿主与 macOS 来宾之间共享目录与文档。';
      case 3: return '查看镜像、数据卷与缓存占用，按需安全清理可恢复空间。';
      case 4: return '查看会话状态和实时日志，导出诊断记录。';
      default: return TECH_PREVIEW ? '调整桌面显示与性能监控。' : '管理硬件配置、HUD 参数与底层诊断探针。';
    }
  }

  private activeVolumeLabel(): string {
    if (this.importState.active) { return '导入中'; }
    if (this.env.localRestoreReady) { return '本地桌面'; }
    if (TECH_PREVIEW) { return '等待导入'; }
    if (this.env.activeVolume === 'finder') { return 'Finder 桌面'; }
    if (this.env.activeVolume === 'setup') { return '首次设置'; }
    if (this.env.activeVolume === 'single') { return '默认数据卷'; }
    return '未导入完整卷';
  }

  private quickSwitchVolume(target: string): void {
    if (this.sessionRunning) {
      this.showNotice('请先停止运行中的 macOS 会话，再切换活动 Data 卷。', true);
      return;
    }
    this.targetVolume = target;
    if (this.env.testProfileReady && this.env.activeVolume !== target) {
      const code = MacRuntimeManager.switchDataVolume(this.context(), target);
      if (code === 0) {
        this.showNotice(target === 'finder' ? '已切换为 Finder 桌面 卷' : '已切换为首次设置 卷', false);
        this.refreshEnvironment();
      } else {
        this.showNotice('切换数据卷失败（错误码 ' + code + '）', true);
      }
    }
  }

  private async launchDesktop(compatibility: boolean = false): Promise<void> {
    if (this.launching) { return; }
    if (this.sessionRunning) {
      MacRuntimeManager.openExistingSession();
      return;
    }
    if (this.importState.active || (!this.env.fullImportReady && !this.env.minimalRootReady)) {
      this.notice = '';
      this.page = 1;
      return;
    }
    const mode = MacRuntimeManager.resolveDesktopMode(this.env, this.prefs, this.targetVolume);
    this.launching = true;
    let code: number = -1;
    try {
      code = await MacRuntimeManager.launchMode(this.context(), mode, true, compatibility);
    } finally {
      this.launching = false;
    }
    if (code === -114) { // EALREADY, the GPU host belongs to the app process.
      this.showNotice('切换显示模式需要完全退出旧柚果易通。请关闭应用后重新打开，再选启动方式。', true);
    } else if (code !== 0) {
      this.showNotice('启动 macOS 失败（状态码 ' + code + '），请查看「运行与日志」。', true);
    } else {
      this.notice = '';
      this.refreshEnvironment();
    }
  }

  @Builder
  private navButton(label: string, symbol: Resource, index: number) {
    Button({ type: ButtonType.Normal }) {
      Row({ space: 12 }) {
        SymbolGlyph(symbol).fontSize(18)
          .fontColor([this.page === index ? $r('app.color.mac_accent') : $r('app.color.mac_muted')])
        if (this.expanded()) {
          Text(label).fontSize(14).fontWeight(this.page === index ? FontWeight.Medium : FontWeight.Regular)
            .fontColor(this.page === index ? $r('app.color.mac_accent') : $r('app.color.mac_text_secondary'))
            .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
        }
      }.width('100%').padding({ left: 12, right: 8 })
    }
    .width('100%').height(42).borderRadius(10)
    .backgroundColor(this.page === index ? $r('app.color.mac_selected') : Color.Transparent)
    .accessibilityText(label)
    .onClick(() => {
      this.page = index;
      this.headerBlurred = false;
      this.refreshEnvironment();
    })
  }

  @Builder
  private sidebar() {
    Column({ space: 6 }) {
      // Brand row (mirrors HSL ApplicationLauncher sidebar)
      Row({ space: 10 }) {
        Image($r('app.media.app_icon')).objectFit(ImageFit.Contain)
        .width(36).height(36).borderRadius(10).draggable(false)
        .onClick(() => {
          if (!this.expanded() && !this.compact) { this.sidebarExpanded = true; }
        })

        if (this.expanded()) {
          Column({ space: 1 }) {
            Text('旧柚果易通').fontSize(15).fontWeight(FontWeight.Bold).fontColor($r('app.color.mac_text'))
              .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
            Text(this.subtitle).fontSize(10.5).fontColor($r('app.color.mac_muted'))
          }.alignItems(HorizontalAlign.Start).layoutWeight(1)

          Button({ type: ButtonType.Circle }) {
            SymbolGlyph($r('sys.symbol.chevron_left')).fontSize(12).fontColor([$r('app.color.mac_muted')])
          }
          .width(28).height(28).backgroundColor(Color.Transparent).accessibilityText('收起侧栏')
          .onClick(() => { this.sidebarExpanded = false; })
        }
      }.width('100%').margin({ top: 14, bottom: 10 })

      if (!this.expanded() && !this.compact) {
        Button({ type: ButtonType.Circle }) {
          SymbolGlyph($r('sys.symbol.chevron_right')).fontSize(13).fontColor([$r('app.color.mac_muted')])
        }
        .width(32).height(30).backgroundColor(Color.Transparent).accessibilityText('展开侧栏')
        .onClick(() => { this.sidebarExpanded = true; })
      }

      Scroll() {
        Column({ space: 4 }) {
          this.navButton('工作空间', $r('sys.symbol.house'), 0)
          this.navButton('镜像与卷管理', $r('sys.symbol.externaldrive'), 1)
          this.navButton('共享文件', $r('sys.symbol.folder'), 2)
          this.navButton('存储与清理', $r('sys.symbol.trash'), 3)
          this.navButton('运行与日志', $r('sys.symbol.list_bullet'), 4)
          this.navButton(TECH_PREVIEW ? '偏好设置' : '配置与诊断', $r('sys.symbol.gearshape'), 5)
        }.width('100%')
      }.width('100%').layoutWeight(1).scrollBar(BarState.Off).align(Alignment.TopStart)

      // Live session quick return pill (HSL style)
      if (this.sessionRunning) {
        Button(this.expanded() ? '返回 macOS 会话' : '返回', { type: ButtonType.Capsule })
          .width('100%').height(38).fontSize(12).fontWeight(FontWeight.Medium)
          .backgroundColor($r('app.color.mac_selected')).fontColor($r('app.color.mac_accent'))
          .onClick(() => { MacRuntimeManager.openExistingSession(); })
      }

      if (this.expanded()) {
        Text('宿主网络  ' + this.hostNetwork)
          .fontSize(11).fontColor($r('app.color.mac_muted'))
        Text(this.sessionRunning ? '● macOS 会话运行中' : 'macOS 桌面')
          .fontSize(10.5)
          .fontColor(this.sessionRunning ? $r('app.color.mac_success') : $r('app.color.mac_muted'))
          .margin({ top: 6, bottom: 14 })
      }
    }
    .width(this.expanded() ? 222 : 68).height('100%')
    .padding({ left: this.expanded() ? 14 : 10, right: this.expanded() ? 14 : 10 })
    .backgroundColor($r('app.color.mac_sidebar'))
    .backgroundBlurStyle(BlurStyle.COMPONENT_THICK)
    .border({ width: { right: 0.5 }, color: $r('app.color.mac_border') })
  }

  @Builder
  private topHeader() {
    Column() {
      Row({ space: 12 }) {
        Column({ space: 3 }) {
          Text(this.pageTitle()).fontSize(this.compact ? 20 : 24).fontWeight(FontWeight.Bold)
            .fontColor($r('app.color.mac_text'))
          if (!this.compact) {
            Text(this.pageSubtitle()).fontSize(12).fontColor($r('app.color.mac_muted'))
              .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
          }
        }.alignItems(HorizontalAlign.Start).layoutWeight(1)

        if (!this.compact) {
          Text('活动卷：' + this.activeVolumeLabel())
            .fontSize(11.5).fontColor($r('app.color.mac_text_secondary'))
            .padding({ left: 12, right: 12, top: 6, bottom: 6 }).borderRadius(16)
            .backgroundColor($r('app.color.mac_surface_alt'))
        }

        Button({ type: ButtonType.Circle }) {
          SymbolGlyph($r('sys.symbol.arrow_clockwise')).fontSize(16).fontColor([$r('app.color.mac_text_secondary')])
        }
        .width(36).height(36).backgroundColor($r('app.color.mac_surface_alt')).accessibilityText('刷新状态')
        .onClick(() => {
          this.refreshEnvironment();
          MacRuntimeManager.pollNow();
          this.showNotice('已刷新镜像、数据卷与会话状态。', false);
        })
      }
      .width('100%')
      .padding({ left: this.compact ? 14 : 24, right: this.compact ? 14 : 24, top: 14, bottom: 12 })

      Divider().strokeWidth(0.5).color($r('app.color.mac_border'))
        .visibility(this.headerBlurred ? Visibility.Visible : Visibility.Hidden)
    }
    .width('100%')
    .backgroundColor(this.headerBlurred ? $r('app.color.mac_topbar_blur') : Color.Transparent)
    .backgroundBlurStyle(this.headerBlurred ? BlurStyle.COMPONENT_THICK : BlurStyle.NONE)
  }

  @Builder
  private statusCard(title: string, value: string, badge: string, ok: boolean, sub: string) {
    Column({ space: 6 }) {
      Text(title).fontSize(11.5).fontColor($r('app.color.mac_muted'))
      Row() {
        Text(value).fontSize(14).fontWeight(FontWeight.Medium).fontColor($r('app.color.mac_text')).layoutWeight(1)
        Text(badge).fontSize(10.5).fontWeight(FontWeight.Medium)
          .fontColor(ok ? $r('app.color.mac_success') : $r('app.color.mac_warning'))
          .padding({ left: 8, right: 8, top: 2, bottom: 2 }).borderRadius(10)
          .backgroundColor(ok ? $r('app.color.mac_success_bg') : $r('app.color.mac_warning_bg'))
      }.width('100%')
      Text(sub).fontSize(11).fontColor($r('app.color.mac_muted')).maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
    }
    .width('100%').padding(14).borderRadius(16)
    .backgroundColor($r('app.color.mac_surface'))
    .border({ width: 0.6, color: $r('app.color.mac_border') })
    .alignItems(HorizontalAlign.Start)
  }

  @Builder
  private workspacePage() {
    Column({ space: 18 }) {
      // HSL-style Hero Launch Card
      Column({ space: 16 }) {
        Row({ space: 16 }) {
          Column({ space: 8 }) {
            Flex({ wrap: FlexWrap.Wrap }) {
              Row({ space: 6 }) {
                Circle({ width: 6, height: 6 }).fill($r('app.color.mac_accent'))
                Text(this.sessionRunning ? 'macOS 运行中' :
                  (this.importState.active ? (this.env.fullImportReady ? '正在安装应用' : '正在导入系统') :
                    (this.env.fullImportReady ? 'macOS 27.2.1' : '等待导入系统')))
                  .fontSize(11).fontWeight(FontWeight.Medium).fontColor($r('app.color.mac_accent'))
              }
              .padding({ left: 10, right: 10, top: 4, bottom: 4 }).borderRadius(12)
              .backgroundColor($r('app.color.mac_selected')).margin({ right: 8, bottom: 6 })

              Text(this.gpuName ? this.gpuName : '图形加速')
                .fontSize(11).fontWeight(FontWeight.Medium).fontColor($r('app.color.mac_success'))
                .padding({ left: 10, right: 10, top: 4, bottom: 4 }).borderRadius(12)
                .backgroundColor($r('app.color.mac_success_bg')).margin({ bottom: 6 })
            }

            Text('旧柚果易通 · 桌面工作台').fontSize(this.compact ? 21 : 26).fontWeight(FontWeight.Bold)
              .fontColor($r('app.color.mac_text'))
            Text('通过访达管理文件、在终端运行命令与桌面应用。支持键鼠直连、触控板手势与自定义屏幕快捷键。')
              .fontSize(12.5).fontColor($r('app.color.mac_text_secondary')).lineHeight(18)
          }.alignItems(HorizontalAlign.Start).layoutWeight(1)
        }.width('100%')

        // Quick Data Volume Selector
        if (this.env.testProfileReady) {
          Row({ space: 8 }) {
            Text('目标卷').fontSize(12).fontColor($r('app.color.mac_text_secondary'))
            Button('Finder 独立卷', { type: ButtonType.Capsule }).height(30).fontSize(11.5)
              .padding({ left: 12, right: 12 })
              .backgroundColor(this.targetVolume === 'finder' ? $r('app.color.mac_accent_fill') : $r('app.color.mac_surface'))
              .fontColor(this.targetVolume === 'finder' ? $r('app.color.mac_on_accent') : $r('app.color.mac_text'))
              .enabled(!this.sessionRunning)
              .onClick(() => { this.quickSwitchVolume('finder'); })
            Button('首次设置卷', { type: ButtonType.Capsule }).height(30).fontSize(11.5)
              .padding({ left: 12, right: 12 })
              .backgroundColor(this.targetVolume === 'setup' ? $r('app.color.mac_accent_fill') : $r('app.color.mac_surface'))
              .fontColor(this.targetVolume === 'setup' ? $r('app.color.mac_on_accent') : $r('app.color.mac_text'))
              .enabled(!this.sessionRunning)
              .onClick(() => { this.quickSwitchVolume('setup'); })
          }.width('100%')
        }

        if (this.previousOom === 'confirmed' && !this.sessionRunning && !this.importState.active &&
          this.env.fullImportReady) {
          Text('上次运行时，鸿蒙因内存紧张关闭了旧柚果易通。建议先退出不用的应用，再启动桌面。')
            .id('mac-previous-oom').fontSize(13).lineHeight(19).fontColor($r('app.color.mac_text'))
            .width('100%')
        }

        // Primary Action Buttons
        Flex({ wrap: FlexWrap.Wrap }) {
          Button(this.sessionRunning ? '返回 macOS 桌面' :
            (this.importState.active ? '查看导入进度' :
              (this.env.fullImportReady || this.env.minimalRootReady ? '启动 macOS 桌面' : '导入 macOS 镜像')),
            { type: ButtonType.Capsule })
            .height(42).fontSize(14).fontWeight(FontWeight.Medium).padding({ left: 22, right: 22 })
            .margin({ right: 10, bottom: 8 })
            .backgroundColor($r('app.color.mac_accent_fill')).fontColor($r('app.color.mac_on_accent'))
            .onClick(() => { this.launchDesktop(); })

          if (TECH_PREVIEW && this.env.localRestoreReady && this.env.fullImportReady && !this.sessionRunning) {
            Button('兼容启动', { type: ButtonType.Capsule }).id('mac-compat-launch')
              .height(42).fontSize(13).fontWeight(FontWeight.Medium).padding({ left: 18, right: 18 })
              .margin({ right: 10, bottom: 8 }).enabled(!this.launching)
              .backgroundColor($r('app.color.mac_selected')).fontColor($r('app.color.mac_accent'))
              .onClick(() => { this.launchDesktop(true); })
          }

          Button('镜像与卷管理', { type: ButtonType.Capsule })
            .height(42).fontSize(13).fontWeight(FontWeight.Medium).padding({ left: 18, right: 18 })
            .margin({ right: 10, bottom: 8 })
            .backgroundColor($r('app.color.mac_selected')).fontColor($r('app.color.mac_accent'))
            .onClick(() => { this.page = 1; })

          if (this.sessionRunning) {
            Button('停止会话', { type: ButtonType.Capsule })
              .height(42).fontSize(13).fontWeight(FontWeight.Medium).padding({ left: 18, right: 18 })
              .margin({ bottom: 8 })
              .backgroundColor($r('app.color.mac_danger_bg')).fontColor($r('app.color.mac_danger'))
              .onClick(() => {
                MacRuntimeManager.stop();
                this.showNotice('已停止 macOS 会话。', false);
                this.refreshEnvironment();
              })
          }
        }.width('100%')
      }
      .width('100%').padding(this.compact ? 18 : 24).borderRadius(20)
      .linearGradient({ angle: 120, colors: [[$r('app.color.mac_hero_start'), 0], [$r('app.color.mac_hero_end'), 1]] })
      .border({ width: 0.6, color: $r('app.color.mac_border') })
      .alignItems(HorizontalAlign.Start)

      // Pre-flight Readiness Grid
      Grid() {
        GridItem() {
          this.statusCard(
            '系统镜像',
            this.importState.active ? (this.env.fullImportReady ? 'Mac 应用（DMG）' : 'macOS 27.2.1') :
              (this.env.fullImportReady ? 'macOS 27.2.1' : (this.env.minimalRootReady ? '精简卷' : '未就绪')),
            this.importState.active ? '导入中' : (this.env.fullImportReady ? '已就绪' : '待导入'),
            this.env.fullImportReady,
            this.importState.active ? this.importState.stage :
              (this.env.fullImportReady ? '可以启动桌面' : '前往镜像管理导入固件')
          )
        }
        GridItem() {
          this.statusCard(
            '启动加速',
            this.env.nativeCacheReady ? '缓存已就绪' : '标准启动',
            this.prefs.nativePac && this.env.nativeCacheReady ? '已启用' : '兼容',
            this.env.nativeCacheReady,
            this.env.nativeImagesReady ? '应用索引已就绪' : '首次启动可能需要较长时间'
          )
        }
        GridItem() {
          this.statusCard(
            '图形显示',
            this.gpuName || '图形加速',
            this.gpuState === 'ready' ? '运行中' : '就绪',
            this.gpuState !== 'failed',
            TECH_PREVIEW && this.env.localRestoreReady && !this.sessionRunning && this.previousOom !== 'confirmed' ?
              '遇到黑屏或闪退，可完全退出后选「兼容启动」' : 'Metal 与 Vulkan'
          )
        }
        GridItem() {
          this.statusCard(
            '活动数据卷',
            this.activeVolumeLabel(),
            this.env.testProfileReady ? '双卷' : '单卷',
            this.env.activeVolume !== 'missing',
            '用于存放应用、文件与个人设置'
          )
        }
      }
      .width('100%')
      .columnsTemplate(this.compact ? '1fr' : '1fr 1fr')
      .columnsGap(12).rowsGap(12)
      .height(this.compact ? 420 : 210)
    }.width('100%')
  }

  build() {
    Row() {
      this.sidebar()

      Stack({ alignContent: Alignment.Top }) {
        Scroll(this.scroller) {
          Column({ space: 14 }) {
            if (this.notice.length > 0) {
              Row({ space: 10 }) {
                Text(this.notice).fontSize(12.5).layoutWeight(1).maxLines(3)
                  .fontColor(this.noticeError ? $r('app.color.mac_danger') : $r('app.color.mac_accent'))
                Button('×', { type: ButtonType.Circle }).width(26).height(26).fontSize(15).padding(0)
                  .backgroundColor(Color.Transparent).fontColor($r('app.color.mac_muted'))
                  .onClick(() => { this.notice = ''; })
              }
              .width('100%').padding(12).borderRadius(14)
              .backgroundColor(this.noticeError ? $r('app.color.mac_danger_bg') : $r('app.color.mac_selected'))
            }

            if (this.page === 0) {
              this.workspacePage()
            } else if (this.page === 1) {
              ImageVolumeManager({
                importState: this.importState,
                onImportStarted: () => { this.pollImport(); },
                env: this.env,
                onRefresh: () => { this.refreshEnvironment(); },
                onLaunch: (compatibility: boolean) => { this.launchDesktop(compatibility); },
                onNotice: (text: string, isError: boolean) => { this.showNotice(text, isError); }
              })
            } else if (this.page === 2) {
              SharedFolderPanel({
                onNotice: (text: string, isError: boolean) => { this.showNotice(text, isError); }
              })
            } else if (this.page === 3) {
              StorageCleanupPanel({
                onNotice: (text: string, isError: boolean) => { this.showNotice(text, isError); }
              })
            } else if (this.page === 4) {
              RunningProcessesPanel({
                onNotice: (text: string, isError: boolean) => { this.showNotice(text, isError); }
              })
            } else {
              RuntimeConfigPanel({
                env: this.env,
                prefs: this.prefs,
                onPrefsChange: (next: LaunchPreferences) => { this.prefs = next; },
                onRefresh: () => { this.refreshEnvironment(); },
                onNotice: (text: string, isError: boolean) => { this.showNotice(text, isError); }
              })
            }
          }
          .width('100%').constraintSize({ maxWidth: 1120 })
          .padding({ left: this.compact ? 14 : 24, right: this.compact ? 14 : 24, top: 84, bottom: 28 })
          .alignItems(HorizontalAlign.Start)
        }
        .width('100%').height('100%').scrollBar(BarState.Off)
        .edgeEffect(EdgeEffect.Spring, { alwaysEnabled: true })
        .align(Alignment.Top)
        .onDidScroll(() => {
          const offset = this.scroller.currentOffset();
          const scrolled = !!offset && offset.yOffset > 8;
          if (this.headerBlurred !== scrolled) { this.headerBlurred = scrolled; }
        })

        this.topHeader()
      }.layoutWeight(1).height('100%')
    }
    .width('100%').height('100%').backgroundColor($r('app.color.mac_background'))
    .onAreaChange((_old: Area, area: Area) => {
      const w = Number(area.width);
      const h = Number(area.height);
      if (Number.isFinite(w) && Number.isFinite(h) && w > 0 && h > 0) {
        this.compact = w < 760 || h < 480;
      }
    })
  }
}
