// SPDX-License-Identifier: GPL-3.0-or-later
import { webview } from '@kit.ArkWeb';

const VIDEO_HOME = 'https://www.bilibili.com/';

@Component
export struct VideoBrowser {
  onClose: () => void = () => {};
  private controller: webview.WebviewController = new webview.WebviewController();
  @StorageLink('macVideoBack') @Watch('back') private backCount: number = 0;
  @State private address: string = VIDEO_HOME;
  @State private progress: number = 0;
  @State private full: boolean = false;
  @State private message: string = '';
  private editing: boolean = false;
  private exitHandler?: FullScreenExitHandler;

  private back(): void {
    if (this.full && this.exitHandler) {
      this.exitHandler.exitFullScreen();
      return;
    }
    if (this.controller.accessBackward()) { this.controller.backward(); }
    else { this.onClose(); }
  }

  private navigate(): void {
    const value = this.address.trim();
    const target = value.includes('://') ? value : 'https://' + value;
    if (!/^https:\/\/[^\s/?#@]+(?:[/?#][^\s]*)?$/i.test(target)) {
      this.message = '请输入 HTTPS 网页地址';
      return;
    }
    this.editing = false;
    this.message = '';
    try {
      this.controller.loadUrl(target);
    } catch {
      this.message = '无法打开该地址';
    }
  }

  @Builder
  private tool(label: string, action: () => void) {
    Button(label, { type: ButtonType.Capsule })
      .height(34).padding({ left: 13, right: 13 }).fontSize(13)
      .backgroundColor($r('app.color.mac_surface_alt')).fontColor($r('app.color.mac_text'))
      .onClick(action)
  }

  build() {
    Column() {
      if (!this.full) {
        Row({ space: 8 }) {
          this.tool('返回', () => this.back())
          this.tool('刷新', () => this.controller.refresh())
          TextInput({ text: this.address, placeholder: '输入网址或粘贴视频链接' })
            .layoutWeight(1).height(36).fontSize(14).type(InputType.URL)
            .enterKeyType(EnterKeyType.Go).selectAll(true)
            .onFocus(() => { this.editing = true; })
            .onBlur(() => { this.editing = false; })
            .onChange((value: string) => { this.address = value; })
            .onSubmit(() => this.navigate())
          this.tool('打开', () => this.navigate())
          this.tool('回到桌面', () => this.onClose())
        }.height(52).width('100%').padding({ left: 12, right: 12 })
        Progress({ value: this.progress, total: 100 }).width('100%').height(2)
          .color($r('app.color.mac_accent_fill')).opacity(this.progress < 100 ? 1 : 0)
        if (this.message) {
          Text(this.message).fontSize(13).padding(6).fontColor($r('app.color.mac_text'))
        }
      }
      Web({ src: VIDEO_HOME, controller: this.controller, incognitoMode: true })
        .width('100%').layoutWeight(1)
        .javaScriptAccess(true).domStorageAccess(true).fileAccess(false)
        .multiWindowAccess(false).mediaPlayGestureAccess(true)
        .onOverrideUrlLoading((request) => !request.getRequestUrl().toLowerCase().startsWith('https://'))
        .onProgressChange((event) => { if (event) { this.progress = event.newProgress; } })
        .onPageBegin((event) => {
          this.message = '';
          if (event && !this.editing) { this.address = event.url; }
        })
        .onPageEnd((event) => {
          if (event && !this.editing) { this.address = event.url; }
        })
        .onFullScreenEnter((event) => {
          if (event) { this.exitHandler = event.handler; this.full = true; }
        })
        .onFullScreenExit(() => { this.exitHandler = undefined; this.full = false; })
    }
    .width('100%').height('100%').backgroundColor($r('app.color.mac_surface'))
    .hitTestBehavior(HitTestMode.Default)
  }
}
