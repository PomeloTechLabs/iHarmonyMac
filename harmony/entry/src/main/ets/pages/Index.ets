// SPDX-License-Identifier: GPL-3.0-or-later
import { MacLauncher } from '../components/MacLauncher';
import { MacSessionView } from '../components/MacSessionView';
import { MacRuntimeManager } from '../runtime/MacRuntimeManager';

@Entry
@Component
struct Index {
  @StorageLink('macSessionOpen') private sessionOpen: boolean = false;
  @StorageLink('iHarmonyPanel') private showPanel: boolean = false;
  @StorageLink('macVideoOpen') private videoOpen: boolean = false;
  @StorageLink('macVideoBack') private videoBack: number = 0;

  onBackPress(): boolean {
    if (this.sessionOpen && this.videoOpen) {
      this.videoBack++;
      return true;
    }
    if (this.sessionOpen) {
      // Keep the running macOS guest alive in background and return to launcher.
      MacRuntimeManager.returnToLauncher();
      return true;
    }
    return false;
  }

  build() {
    Stack({ alignContent: Alignment.TopStart }) {
      MacLauncher()
        .width('100%').height('100%')
        .visibility(this.sessionOpen ? Visibility.Hidden : Visibility.Visible)

      if (this.showPanel || this.sessionOpen) {
        MacSessionView({ active: this.sessionOpen })
          .width('100%').height('100%')
          .visibility(this.sessionOpen ? Visibility.Visible : Visibility.Hidden)
      }
    }
    .width('100%').height('100%')
    .backgroundColor($r('app.color.mac_background'))
    .expandSafeArea([SafeAreaType.SYSTEM], [SafeAreaEdge.TOP, SafeAreaEdge.BOTTOM])
  }
}
