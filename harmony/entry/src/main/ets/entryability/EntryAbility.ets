import { UIAbility, Want } from '@kit.AbilityKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { window } from '@kit.ArkUI';
import { start } from 'libiharmony.so';

export default class EntryAbility extends UIAbility {
  private bootRequested: boolean = false;

  onCreate(want: Want): void {
    this.run(want);
  }

  onNewWant(want: Want): void {
    this.run(want);
  }

  onWindowStageCreate(stage: window.WindowStage): void {
    stage.loadContent('pages/Index');
  }

  private run(want: Want): void {
    const requested = want.parameters?.['mode'];
    const mode = typeof requested === 'string' ? requested : 'launchd-gpu';
    const showPanel = mode === 'launchd-gpu' || mode === 'macos-desktop' ||
      mode === 'macos-desktop-trace' || mode === 'macos-display-probe' ||
      mode === 'macos-full-desktop' || mode === 'macos-full-desktop-trace' || mode === 'macos-test-desktop' ||
      mode === 'macos-native-test-desktop' || mode === 'macos-native-ui-test';
    if (showPanel && this.bootRequested) { return; }
    AppStorage.setOrCreate('iHarmonyPanel', showPanel);
    AppStorage.setOrCreate('iHarmonyMacOS', mode.startsWith('macos-'));
    const status: number = start(this.context.filesDir, mode, this.context.resourceDir);
    if (showPanel && status === 0) { this.bootRequested = true; }
    hilog.info(0x1200, 'IHarmony', 'request mode=%{public}s status=%{public}d', mode, status);
  }
}
