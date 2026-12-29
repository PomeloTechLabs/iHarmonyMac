// SPDX-License-Identifier: GPL-3.0-or-later
import { TECH_PREVIEW } from '../runtime/MacStorage';
import { common } from '@kit.AbilityKit';
import { HostWifiInfo } from './HostWifiInfo';
import { EnvironmentStatus, LaunchPreferences } from '../model/MacModels';
import { MacPreferences } from '../runtime/MacPreferences';
import { MacRuntimeManager } from '../runtime/MacRuntimeManager';
import { MacHostDevices } from '../runtime/MacHostDevices';
import { HostInputStatus } from './HostInputStatus';

interface ProbeEntry {
  label: string;
  mode: string;
  openPanel: boolean;
}

const DIAGNOSTIC_PROBES: ProbeEntry[] = [
  { label: 'Native PAC 自检', mode: 'macos-native-abi', openPanel: false },
  { label: 'Metal 清屏探针', mode: 'macos-native-metal', openPanel: false },
  { label: '完整卷 sw_vers', mode: 'macos-full-cli', openPanel: false },
  { label: 'Cryptex 卷挂载', mode: 'macos-full-volumes', openPanel: false },
  { label: '宿主内存拷贝', mode: 'memory', openPanel: false },
  { label: '宿主能力自检', mode: 'host', openPanel: false },
  { label: '全量追踪启动', mode: 'macos-full-desktop-trace', openPanel: true },
  { label: '精简桌面探针', mode: 'macos-display-probe', openPanel: true },
  { label: '经典 Metal 测试', mode: 'macos-metal', openPanel: false }
];

@Component
export struct RuntimeConfigPanel {
  @Prop env: EnvironmentStatus;
  @Prop prefs: LaunchPreferences;
  onPrefsChange: (next: LaunchPreferences) => void = () => {};
  onRefresh: () => void = () => {};
  onNotice: (text: string, isError: boolean) => void = () => {};

  @State private diagnosticsExpanded: boolean = false;
  @StorageLink('macHostNetwork') private network: string = '检测中';
  @StorageLink('macHostBluetooth') private bluetooth: string = '检测中';
  @StorageLink('macHostPower') private power: string = '检测中';
  @StorageLink('macShareWifiName') private shareWifiName: boolean = true;
  @StorageLink('macHostWifiNetId') private wifiNetId: number = 0;
  @StorageLink('macHostAudio') private audioOutput: string = '检测中';

  private context(): common.UIAbilityContext {
    return this.getUIContext().getHostContext() as common.UIAbilityContext;
  }

  private updatePrefs(next: LaunchPreferences): void {
    MacPreferences.saveLaunch(this.context(), next);
    AppStorage.setOrCreate('macHudMode', next.hudMode);
    AppStorage.setOrCreate('macHudTransparency', next.hudTransparency);
    this.onPrefsChange(next);
  }

  private toggleNativeFlag(flag: string, enabled: boolean, label: string): void {
    const code = MacRuntimeManager.toggleFlag(this.context(), flag, enabled);
    if (code === 0) {
      this.onNotice(label + (enabled ? '已开启（下次启动生效）' : '已关闭（下次启动生效）'), false);
      this.onRefresh();
    } else {
      this.onNotice('更新配置标记失败（错误码 ' + code + '）', true);
    }
  }

  private async runProbe(probe: ProbeEntry): Promise<void> {
    if (this.env.sessionRunning) {
      this.onNotice('当前有活跃会话运行中，请先停止会话再运行独立探针。', true);
      return;
    }
    const status = await MacRuntimeManager.launchMode(this.context(), probe.mode, probe.openPanel);
    if (status === 0) {
      this.onNotice('已启动诊断任务：' + probe.label + '（请在「运行与日志」查看实时输出）', false);
      this.onRefresh();
    } else {
      this.onNotice('启动探针失败（状态 ' + status + '）', true);
    }
  }

  @Builder
  private toggleRow(title: string, subtitle: string, checked: boolean, onChange: (val: boolean) => void) {
    Row({ space: 12 }) {
      Column({ space: 3 }) {
        Text(title).fontSize(14).fontWeight(FontWeight.Medium).fontColor($r('app.color.mac_text'))
        Text(subtitle).fontSize(11.5).fontColor($r('app.color.mac_muted')).lineHeight(16)
      }.alignItems(HorizontalAlign.Start).layoutWeight(1)

      Toggle({ type: ToggleType.Switch, isOn: checked })
        .selectedColor($r('app.color.mac_accent_fill'))
        .onChange((isOn: boolean) => { onChange(isOn); })
    }.width('100%').padding({ top: 4, bottom: 4 })
  }

  // Read state during Text rendering. A string passed by value to an
  // ArkUI builder can leave the initial label on screen after hotplug.
  @Builder
  private deviceRow(title: string, readValue: () => string) {
    Row({ space: 12 }) {
      Text(title).fontSize(14).fontColor($r('app.color.mac_text')).layoutWeight(1)
      Text(readValue()).fontSize(13).fontColor($r('app.color.mac_muted'))
    }.width('100%')
  }

  build() {
    Column({ space: 16 }) {
      // Kernel & Compatibility Settings
      Column({ space: 12 }) {
        Text('内核与启动配置').fontSize(16).fontWeight(FontWeight.Bold).fontColor($r('app.color.mac_text'))

        if (!TECH_PREVIEW) {
        this.toggleRow(
          '原生 ARM64e PAC 模式',
          '使用原版未改写 dyld 共享缓存与原生切片，保持代码签名完整并消除硬编码修补。',
          this.prefs.nativePac,
          (val: boolean) => {
            this.updatePrefs({
              nativePac: val, uiTestProfile: this.prefs.uiTestProfile,
              hudMode: this.prefs.hudMode, hudTransparency: this.prefs.hudTransparency,
              hudX: this.prefs.hudX, hudY: this.prefs.hudY
            });
          }
        )
        Divider().strokeWidth(0.5).color($r('app.color.mac_border'))
        this.toggleRow(
          'Finder 桌面优化模式 (macos-native-ui-test)',
          '默认推荐：自动注册 CoreTypes / Finder / Dock 与系统应用类型声明，精简无关后台任务，冷启动稳定进入可交互 Finder 桌面。',
          this.prefs.uiTestProfile,
          (val: boolean) => {
            this.updatePrefs({
              nativePac: this.prefs.nativePac, uiTestProfile: val,
              hudMode: this.prefs.hudMode, hudTransparency: this.prefs.hudTransparency,
              hudX: this.prefs.hudX, hudY: this.prefs.hudY
            });
          }
        )
        Divider().strokeWidth(0.5).color($r('app.color.mac_border'))
        }
        this.toggleRow(
          'Vulkan 直显',
          '直接输出到鸿蒙窗口。关闭后使用兼容回读。完全退出应用再启动生效。',
          !this.env.panelReadback,
          (val: boolean) => { this.toggleNativeFlag('panel-readback', !val, '兼容回读'); }
        )
        Divider().strokeWidth(0.5).color($r('app.color.mac_border'))
        this.toggleRow(
          '性能分辨率 1536 × 1024',
          '保持全屏，减少 36% 的来宾像素。关闭后恢复 1920 × 1280。完全退出应用再启动生效。',
          this.env.panelSmall,
          (val: boolean) => { this.toggleNativeFlag('panel-small', val, '性能分辨率'); }
        )
        Divider().strokeWidth(0.5).color($r('app.color.mac_border'))
        this.toggleRow(
          'Apple 推送服务（实验性）',
          '允许 macOS 连接 Apple 推送服务，并启用“信息”的身份服务。若 Apple 账户页卡住，请关闭此项并重启桌面。',
          this.env.applePush,
          (val: boolean) => { this.toggleNativeFlag('apple-push', val, 'Apple 推送服务'); }
        )
        Divider().strokeWidth(0.5).color($r('app.color.mac_border'))
        this.toggleRow(
          '扩展应用服务（实验性）',
          '允许 macOS 启动后台任务调度、文稿版本、媒体控制和通知中心。可能增加内存占用或延长启动时间。下次启动桌面时生效。',
          this.env.appServices,
          (val: boolean) => { this.toggleNativeFlag('app-services', val, '扩展应用服务'); }
        )
        if (TECH_PREVIEW) {
          Divider().strokeWidth(0.5).color($r('app.color.mac_border'))
          this.toggleRow(
            '空闲服务换页（实验性）',
            '内存紧张时，尝试换出部分空闲后台服务的内存。服务唤醒可能稍慢。下次启动桌面时生效。',
            this.env.idlePageout,
            (val: boolean) => { this.toggleNativeFlag('idle-pageout', val, '空闲服务换页'); }
          )
        }
        if (!TECH_PREVIEW) {
        if (this.env.desktopBalanceAvailable) {
          Divider().strokeWidth(0.5).color($r('app.color.mac_border'))
          this.toggleRow(
            '优先保障前台应用（实验性）',
            '内存紧张时会提醒应用释放网页缓存，并推迟部分后台服务启动。完全退出应用再启动生效。',
            this.env.desktopBalance,
            (val: boolean) => { this.toggleNativeFlag('desktop-balance', val, '优先保障前台应用'); }
          )
          if (this.env.desktopBalance) {
            Divider().strokeWidth(0.5).color($r('app.color.mac_border'))
            this.toggleRow(
              '精简后台服务（实验性）',
              '为多窗口操作预留内存。暂停容器内的局域网内容缓存、网络共享发现与自动挂载、查找配件、部分电源提示和统计服务。完全退出应用再启动生效。',
              this.env.desktopLocal,
              (val: boolean) => { this.toggleNativeFlag('desktop-local', val, '精简后台服务'); }
            )
          }
        }
        Divider().strokeWidth(0.5).color($r('app.color.mac_border'))
        this.toggleRow(
          '无无线硬件配置（屏蔽 airportd / 蓝牙音频 HAL）',
          '复用来宾宿主网络，将缺失的 Wi-Fi/蓝牙驱动移出加载列表，减少空转报错。',
          this.env.noWirelessHardware,
          (val: boolean) => { this.toggleNativeFlag('no-wireless', val, '无无线硬件配置'); }
        )
        Divider().strokeWidth(0.5).color($r('app.color.mac_border'))
        this.toggleRow(
          '实验性 512 MiB 首次设置临时盘',
          '调试选项：仅用于验证原 Data 首次设置向导的 ram:// 块设备，日常 Finder 卷无需开启。',
          this.env.setupRamdisk,
          (val: boolean) => { this.toggleNativeFlag('setup-ramdisk', val, '首次设置临时盘'); }
        )
        }
      }
      .width('100%').padding(20).borderRadius(18)
      .backgroundColor($r('app.color.mac_surface'))
      .border({ width: 0.6, color: $r('app.color.mac_border') })
      .alignItems(HorizontalAlign.Start)

      Column({ space: 12 }) {
        Text('鸿蒙宿主硬件').fontSize(16).fontWeight(FontWeight.Bold).fontColor($r('app.color.mac_text'))
        this.deviceRow('默认网络', () => this.network)
        HostWifiInfo()
        Row({ space: 12 }) {
          Column({ space: 3 }) {
            Text('向 macOS 同步当前 Wi-Fi 名称和信号')
              .fontSize(14).fontWeight(FontWeight.Medium).fontColor($r('app.color.mac_text'))
            Text('默认开启。将鸿蒙当前 Wi-Fi 状态、名称、信号强度和频段实时同步到 macOS 状态栏与系统设置。')
              .fontSize(11.5).fontColor($r('app.color.mac_muted')).lineHeight(17)
          }.alignItems(HorizontalAlign.Start).layoutWeight(1)
          Toggle({ type: ToggleType.Switch, isOn: this.shareWifiName })
            .selectedColor($r('app.color.mac_accent_fill'))
            .onChange((enabled: boolean) => {
              MacPreferences.saveWifiSharing(this.context(), enabled);
              MacHostDevices.setWifiSharing(enabled);
            })
        }.width('100%').padding({ top: 4, bottom: 4 })
        this.deviceRow('蓝牙', () => this.bluetooth)
        this.deviceRow('首选媒体输出', () => this.audioOutput)
        this.deviceRow('电池', () => this.power)
        HostInputStatus()
        Divider().strokeWidth(0.5).color($r('app.color.mac_border'))
        Text('macOS 共享鸿蒙的音频输出。请在鸿蒙控制中心配对蓝牙设备或选择耳机。')
          .fontSize(12).fontColor($r('app.color.mac_muted')).lineHeight(18)
      }
      .width('100%').padding(20).borderRadius(18)
      .backgroundColor($r('app.color.mac_surface'))
      .border({ width: 0.6, color: $r('app.color.mac_border') })
      .alignItems(HorizontalAlign.Start)

      // Performance HUD defaults
      Column({ space: 12 }) {
        Text('性能监控浮层（HUD）默认设置').fontSize(16).fontWeight(FontWeight.Bold).fontColor($r('app.color.mac_text'))
        Row({ space: 8 }) {
          Text('默认显示级别').fontSize(13.5).fontColor($r('app.color.mac_text')).layoutWeight(1)
          ForEach(['关闭', '精简', '详细'], (label: string, idx: number) => {
            Button(label, { type: ButtonType.Normal })
              .height(32).fontSize(12).borderRadius(8).padding({ left: 12, right: 12 })
              .backgroundColor(this.prefs.hudMode === idx ? $r('app.color.mac_accent_fill') : $r('app.color.mac_surface_alt'))
              .fontColor(this.prefs.hudMode === idx ? $r('app.color.mac_on_accent') : $r('app.color.mac_text'))
              .onClick(() => {
                this.updatePrefs({
                  nativePac: this.prefs.nativePac, uiTestProfile: this.prefs.uiTestProfile,
                  hudMode: idx, hudTransparency: this.prefs.hudTransparency,
                  hudX: this.prefs.hudX, hudY: this.prefs.hudY
                });
              })
          }, (label: string) => label)
        }.width('100%')
      }
      .width('100%').padding(20).borderRadius(18)
      .backgroundColor($r('app.color.mac_surface'))
      .border({ width: 0.6, color: $r('app.color.mac_border') })
      .alignItems(HorizontalAlign.Start)

      if (!TECH_PREVIEW) {
      Column({ space: 12 }) {
        Row() {
          Column({ space: 3 }) {
            Text('开发者诊断与短探针').fontSize(16).fontWeight(FontWeight.Bold).fontColor($r('app.color.mac_text'))
            Text('独立验证 Native PAC、Metal GPU、完整卷与宿主内存能力，不污染日常配置。')
              .fontSize(12).fontColor($r('app.color.mac_muted'))
          }.alignItems(HorizontalAlign.Start).layoutWeight(1)
          Button(this.diagnosticsExpanded ? '收起' : '展开', { type: ButtonType.Capsule })
            .height(32).fontSize(12).padding({ left: 14, right: 14 })
            .backgroundColor($r('app.color.mac_surface_alt')).fontColor($r('app.color.mac_text'))
            .onClick(() => { this.diagnosticsExpanded = !this.diagnosticsExpanded; })
        }.width('100%')

        if (this.diagnosticsExpanded) {
          Flex({ wrap: FlexWrap.Wrap }) {
            ForEach(DIAGNOSTIC_PROBES, (probe: ProbeEntry) => {
              Button(probe.label, { type: ButtonType.Normal })
                .height(38).fontSize(12).borderRadius(10).padding({ left: 12, right: 12 })
                .margin({ right: 8, bottom: 8 })
                .backgroundColor($r('app.color.mac_surface_alt')).fontColor($r('app.color.mac_text'))
                .enabled(!this.env.sessionRunning)
                .onClick(() => { this.runProbe(probe); })
            }, (probe: ProbeEntry) => probe.mode)
          }.width('100%').padding({ top: 4 })
        }
      }
      .width('100%').padding(20).borderRadius(18)
      .backgroundColor($r('app.color.mac_surface'))
      .border({ width: 0.6, color: $r('app.color.mac_border') })
      .alignItems(HorizontalAlign.Start)
      }
    }.width('100%')
  }
}
