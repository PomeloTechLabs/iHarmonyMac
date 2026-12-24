// SPDX-License-Identifier: GPL-3.0-or-later

const BOOT_STAGES: string[] = [
  '准备运行环境',
  '加载 Native PAC 与缓存',
  '启动 launchd 服务',
  '初始化 Metal GPU 与窗口服务',
  '进入图形桌面'
];

@Component
export struct MacBootScreen {
  @StorageLink('macBootStage') private stage: number = 0;
  @StorageLink('macBootDetail') private detail: string = '正在启动 macOS…';
  @StorageLink('macBootSeconds') private seconds: number = 0;
  @StorageLink('macHasFirstFrame') private hasFirstFrame: boolean = false;
  @StorageLink('macGpuState') private gpuState: string = 'idle';
  @StorageLink('macSessionRunning') private running: boolean = false;
  @StorageLink('macLastExitCode') private lastExitCode: number = 0;
  @StorageLink('macSessionMode') private mode: string = '';
  @StorageLink('macBootUuid') private bootUuid: string = '';
  @StorageLink('macRecentLogsJson') private logsJson: string = '[]';
  @State private showLogs: boolean = false;
  @State private viewportHeight: number = 640;

  onReturnToLauncher: () => void = () => {};
  onShowCanvas: () => void = () => {};
  onCancelBoot: () => void = () => {};

  private compact(): boolean {
    return this.viewportHeight < 580;
  }

  private parsedLogs(): string {
    try {
      const lines = JSON.parse(this.logsJson) as string[];
      if (Array.isArray(lines) && lines.length > 0) {
        return lines.slice(-40).join('\n');
      }
    } catch (_) {
      // Fall through.
    }
    return '等待子进程日志输出…';
  }

  private modeLabel(): string {
    if (this.mode === 'macos-native-ui-test') { return 'Finder 独立卷 · 桌面优化模式'; }
    if (this.mode === 'macos-native-test-desktop') { return 'Finder 独立卷 · 完整服务模式'; }
    if (this.mode === 'macos-full-desktop') { return '原版首次设置卷'; }
    if (this.mode === 'macos-native-full-desktop') { return '本地镜像 · 中文桌面'; }
    if (this.mode === 'macos-test-desktop') { return 'Finder 独立卷 · 预处理兼容'; }
    return this.mode || 'macOS 桌面会话';
  }

  build() {
    Stack({ alignContent: Alignment.Center }) {
      Scroll() {
        Column() {
          Blank().layoutWeight(1)

          Column({ space: this.compact() ? 14 : 20 }) {
            // Brand emblem
            Image($r('app.media.app_icon')).objectFit(ImageFit.Contain)
              .width(this.compact() ? 86 : 104).height(this.compact() ? 86 : 104)
              .borderRadius(this.compact() ? 24 : 28)
              .shadow({ radius: 28, color: '#550071E3', offsetY: 10 })

            Column({ space: 6 }) {
              Text('旧柚果易通')
                .fontSize(this.compact() ? 32 : 42).fontWeight(FontWeight.Medium)
                .fontColor('#F2F6FC').letterSpacing(2)
              Text(this.modeLabel())
                .fontSize(14).fontColor('#9BAFC2')
              if (this.bootUuid) {
                Text('会话 ' + this.bootUuid.slice(0, 18) + '…')
                  .fontSize(11.5).fontFamily('monospace').fontColor('#6F879E')
              }
            }

            // Stage text & 5-segment progress bar (HSL SessionBootScreen style)
            Column({ space: 14 }) {
              Text(this.running ? (this.detail || '正在启动 macOS…') :
                (this.lastExitCode !== 0 ? this.detail : 'macOS 会话已结束'))
                .fontSize(this.compact() ? 17 : 21).fontWeight(FontWeight.Medium)
                .fontColor('#F0F5FA').textAlign(TextAlign.Center).maxLines(2).width('100%')

              if (this.running) {
                Row({ space: 6 }) {
                  ForEach(BOOT_STAGES, (_label: string, idx: number) => {
                    Rect().height(4).radius(2).layoutWeight(1)
                      .fill(idx <= this.stage ? '#5FD6AA' : '#233344')
                  }, (label: string) => label)
                }.width(240)
                if (this.mode === 'macos-native-full-desktop' && this.stage === 3 &&
                  this.gpuState === 'ready' && !this.hasFirstFrame && this.seconds >= 90) {
                  Text('图形设备已就绪，仍在等待登录画面。若进度长时间不变，可点「取消启动」后重试，无需重新导入镜像。')
                    .fontSize(14).fontColor('#E7C58D').textAlign(TextAlign.Center).width('90%')
                } else if (this.mode === 'macos-native-full-desktop' && this.stage < 4 && this.seconds >= 210) {
                  Text('若登录长时间没有进展，可点「取消启动」后再次启动 macOS。无需重新导入镜像。')
                    .fontSize(14).fontColor('#E7C58D').textAlign(TextAlign.Center).width('90%')
                }
              }
              Text(this.running ? ('已用 ' + this.seconds + ' 秒') :
                (this.lastExitCode !== 0 ? '请返回主界面，在「运行与日志」中导出诊断日志。' : '可返回主界面重新启动'))
                .fontSize(13).fontFamily('monospace').fontColor('#8FA5BA')
                .textAlign(TextAlign.Center)
            }.width('100%').padding({ top: 8 })
          }.width('100%').constraintSize({ maxWidth: 680 }).alignItems(HorizontalAlign.Center)

          Blank().layoutWeight(1)

          // Action buttons + collapsible live log box
          Column({ space: 14 }) {
            Flex({ wrap: FlexWrap.Wrap, justifyContent: FlexAlign.Center }) {
              if (this.running) {
                Button('查看画面', { type: ButtonType.Normal })
                  .height(42).fontSize(14).fontWeight(FontWeight.Medium)
                  .fontColor('#D4F5E9').backgroundColor('#16403B').borderRadius(12)
                  .padding({ left: 20, right: 20 }).margin(6)
                  .onClick(() => { this.onShowCanvas(); })
              }
              Button('返回主界面', { type: ButtonType.Normal })
                .height(42).fontSize(14)
                .fontColor('#D0DDE9').backgroundColor('#142333').borderRadius(12)
                .border({ width: 1, color: '#314558' })
                .padding({ left: 18, right: 18 }).margin(6)
                .onClick(() => { this.onReturnToLauncher(); })
              Button(this.showLogs ? '收起日志' : '启动日志', { type: ButtonType.Normal })
                .height(42).fontSize(14)
                .fontColor('#A8BDCF').backgroundColor('#1AFFFFFF').borderRadius(12)
                .padding({ left: 16, right: 16 }).margin(6)
                .onClick(() => { this.showLogs = !this.showLogs; })
              if (this.running) {
                Button('取消启动', { type: ButtonType.Normal })
                  .height(42).fontSize(14)
                  .fontColor('#F4B8BD').backgroundColor('#2E45242A').borderRadius(12)
                  .padding({ left: 16, right: 16 }).margin(6)
                  .onClick(() => { this.onCancelBoot(); })
              }
            }.width('100%')

            if (this.showLogs) {
              Scroll() {
                Text(this.parsedLogs())
                  .fontFamily('monospace').fontSize(11.5).fontColor('#B8C9D9')
                  .width('100%').copyOption(CopyOptions.InApp)
              }
              .width('100%').height(168).padding(14).borderRadius(12)
              .backgroundColor('#0B1420').border({ width: 1, color: '#26394C' })
              .align(Alignment.TopStart)
            }
          }.width('100%').constraintSize({ maxWidth: 680 })

          Text('旧柚果易通 · POMELOTECH · IKERNEL')
            .fontSize(11).letterSpacing(2).fontColor('#6E849A').margin({ top: 20 })
        }
        .width('100%')
        .constraintSize({ minHeight: Math.max(this.viewportHeight, this.showLogs ? 660 : 520) })
        .padding({ top: 28, bottom: 22, left: 24, right: 24 })
      }.width('100%').height('100%').scrollBar(BarState.Off)
    }
    .width('100%').height('100%')
    .linearGradient({ angle: 150, colors: [['#102032', 0], ['#091321', 0.48], ['#070C15', 1]] })
    .onAreaChange((_old: Area, current: Area) => { this.viewportHeight = Number(current.height); })
    .hitTestBehavior(HitTestMode.Default)
  }
}
