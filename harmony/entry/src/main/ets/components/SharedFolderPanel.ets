// SPDX-License-Identifier: GPL-3.0-or-later
import { desktopFiles } from '../runtime/MacStorage';
import { common } from '@kit.AbilityKit';
import { fileIo, fileShare, picker } from '@kit.CoreFileKit';
import { SharedFolderEntry } from '../model/MacModels';
import { MacPreferences } from '../runtime/MacPreferences';

@Component
export struct SharedFolderPanel {
  onNotice: (text: string, isError: boolean) => void = () => {};
  @State private folders: SharedFolderEntry[] = [];
  @State private files: string[] = [];
  @State private stale: string[] = [];

  private context(): common.UIAbilityContext {
    return this.getUIContext().getHostContext() as common.UIAbilityContext;
  }

  aboutToAppear(): void {
    this.folders = MacPreferences.loadSharedFolders(this.context());
    void this.refresh();
  }

  private async refresh(): Promise<void> {
    const root = desktopFiles(this.context()) + '/Host';
    const missing: string[] = [];
    for (const item of this.folders) {
      try {
        MacPreferences.sharePath(item.uri);
        if ((await fileShare.checkPersistentPermission(MacPreferences.sharePolicy(item.uri)))[0]) { continue; }
      } catch (_) {}
      missing.push(item.uri);
    }
    this.stale = missing;
    try {
      if (!fileIo.accessSync(root)) { fileIo.mkdirSync(root); }
      const names = await fileIo.listFile(root, { listNum: 100 });
      const files: string[] = [];
      for (const name of names) {
        if (!name.startsWith('.') && (await fileIo.lstat(root + '/' + name)).isFile()) { files.push(name); }
      }
      this.files = files.sort();
    } catch (_) { this.onNotice('无法读取 Host 文件列表，请刷新。', true); }
  }

  private async exportFile(name: string): Promise<void> {
    try {
      const opts = new picker.DocumentSaveOptions();
      opts.newFileNames = [name];
      const paths = await new picker.DocumentViewPicker(this.context()).save(opts);
      if (!paths.length) { return; }
      const source = await fileIo.open(desktopFiles(this.context()) + '/Host/' + name,
        fileIo.OpenMode.READ_ONLY | fileIo.OpenMode.NOFOLLOW | fileIo.OpenMode.NONBLOCK);
      try {
        if (!(await fileIo.stat(source.fd)).isFile()) { throw new Error('文件已变更'); }
        const dest = await fileIo.open(paths[0], fileIo.OpenMode.WRITE_ONLY | fileIo.OpenMode.TRUNC);
        try { await fileIo.copyFile(source.fd, dest.fd); }
        finally { fileIo.closeSync(dest); }
      } finally { fileIo.closeSync(source); }
      this.onNotice('已导出 ' + name, false);
    } catch (_) { this.onNotice('导出未完成，请检查文件及目标路径。', true); }
  }

  private async addSharedFolder(): Promise<void> {
    try {
      if (this.folders.length >= 32) { this.onNotice('最多可共享 32 个目录', true); return; }
      const options = new picker.DocumentSelectOptions();
      options.selectMode = picker.DocumentSelectMode.FOLDER;
      options.maxSelectNumber = 1;
      const uris = await new picker.DocumentViewPicker(this.context()).select(options);
      if (!uris || uris.length === 0) { return; }
      const uri = uris[0];
      if (this.folders.some((item: SharedFolderEntry) => item.uri === uri)) {
        this.onNotice('该共享目录已在列表中。', false);
        return;
      }
      const path = MacPreferences.sharePath(uri);
      for (const item of this.folders) {
        if (this.stale.includes(item.uri)) { continue; }
        const existing = MacPreferences.sharePath(item.uri);
        if (path === existing || path.startsWith(existing + '/') || existing.startsWith(path + '/')) {
          throw new Error('已包含此目录或其子目录');
        }
      }
      const base = path.substring(path.lastIndexOf('/') + 1).replace(/^\.+/, '').replace(/\\/g, '_').slice(0, 48) || 'Shared';
      let name = base;
      for (let i = 2; this.folders.some((item: SharedFolderEntry) => item.name === name) ||
          fileIo.accessSync(desktopFiles(this.context()) + '/Host/' + name); i++) { name = base + ' (' + i + ')'; }
      const policy = MacPreferences.sharePolicy(uri);
      await fileShare.persistPermission(policy);
      try {
        await fileShare.activatePermission(policy);
        if (!fileIo.statSync(path).isDirectory()) { throw new Error('目录不可用'); }
      }
      catch (_) { await fileShare.revokePermission(policy); throw new Error('目录读写授权未生效'); }
      const next = this.folders.concat([{ name: name, uri: uri }]);
      this.folders = next;
      MacPreferences.saveSharedFolders(this.context(), next);
      this.onNotice('下次启动后可访问 /Volumes/Host/' + name, false);
    } catch (error) {
      this.onNotice('选择共享目录未完成：' + String(error), true);
    }
  }

  private async removeFolder(uri: string): Promise<void> {
    try {
      const policy = MacPreferences.sharePolicy(uri);
      if ((await fileShare.checkPersistentPermission(policy))[0]) { await fileShare.revokePermission(policy); }
    } catch (_) { this.onNotice('无法撤销目录授权，请检查系统权限。', true); return; }
    const next = this.folders.filter((item: SharedFolderEntry) => item.uri !== uri);
    this.folders = next;
    MacPreferences.saveSharedFolders(this.context(), next);
    this.onNotice('已从列表中移除目录。', false);
  }

  build() {
    Column({ space: 14 }) {
      Column({ space: 12 }) {
        Row({ space: 12 }) {
          Column({ space: 4 }) {
            Text('鸿蒙与 macOS 目录共享').fontSize(16).fontWeight(FontWeight.Bold).fontColor($r('app.color.mac_text'))
            Text('访达中按 ⇧⌘G 前往 /Volumes/Host。添加的目录在下次启动时挂载，两端的修改和删除都会同步生效。')
              .fontSize(12).fontColor($r('app.color.mac_muted')).lineHeight(18)
          }.alignItems(HorizontalAlign.Start).layoutWeight(1)

          Button('+ 添加目录', { type: ButtonType.Capsule })
            .height(36).fontSize(12.5).fontWeight(FontWeight.Medium).padding({ left: 16, right: 16 })
            .backgroundColor($r('app.color.mac_accent_fill')).fontColor($r('app.color.mac_on_accent'))
            .onClick(() => { void this.addSharedFolder(); })
        }.width('100%')

        if (this.folders.length === 0) {
          Column({ space: 6 }) {
            Text('尚未配置共享目录').fontSize(14).fontWeight(FontWeight.Medium).fontColor($r('app.color.mac_text'))
            Text('点击右上角「+ 添加目录」选择需要与 macOS 共享的鸿蒙文件夹。')
              .fontSize(12).fontColor($r('app.color.mac_muted'))
          }
          .width('100%').padding(24).borderRadius(12).backgroundColor($r('app.color.mac_surface_alt'))
        } else {
          Column({ space: 8 }) {
            ForEach(this.folders, (item: SharedFolderEntry) => {
              Row({ space: 10 }) {
                Column({ space: 2 }) {
                  Text(item.name).fontSize(14).fontWeight(FontWeight.Medium).fontColor($r('app.color.mac_text'))
                  Text(this.stale.includes(item.uri) ? '授权已失效，请移除后重新添加' : '/Volumes/Host/' + item.name)
                    .fontSize(11).fontFamily('monospace').fontColor($r('app.color.mac_muted'))
                    .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
                }.alignItems(HorizontalAlign.Start).layoutWeight(1)

                Button('移除', { type: ButtonType.Capsule }).height(30).fontSize(11.5)
                  .padding({ left: 12, right: 12 })
                  .backgroundColor($r('app.color.mac_danger_bg')).fontColor($r('app.color.mac_danger'))
                  .onClick(() => { this.removeFolder(item.uri); })
              }
              .width('100%').padding(12).borderRadius(12).backgroundColor($r('app.color.mac_surface_alt'))
            }, (item: SharedFolderEntry) => item.uri)
          }.width('100%')
        }
        Row() {
          Text('Host 根目录文件').fontSize(14).fontWeight(FontWeight.Medium).fontColor($r('app.color.mac_text'))
          Blank()
          Button('刷新').fontSize(12).height(30).backgroundColor($r('app.color.mac_selected'))
            .fontColor($r('app.color.mac_accent')).onClick(() => { void this.refresh(); })
        }.width('100%')
        Text('放在 /Volumes/Host 顶层的文件可在此导出，最多列出 100 项。添加的目录可直接在鸿蒙文件管理中打开。')
          .fontSize(12).fontColor($r('app.color.mac_muted')).width('100%')
        ForEach(this.files, (name: string) => {
          Row({ space: 12 }) {
            Text(name).fontSize(13).fontColor($r('app.color.mac_text')).maxLines(1)
              .textOverflow({ overflow: TextOverflow.Ellipsis }).layoutWeight(1)
            Button('导出').height(30).fontSize(12).backgroundColor($r('app.color.mac_selected'))
              .fontColor($r('app.color.mac_accent')).onClick(() => { void this.exportFile(name); })
          }.width('100%')
        }, (name: string) => name)
      }
      .width('100%').padding(20).borderRadius(18)
      .backgroundColor($r('app.color.mac_surface'))
      .border({ width: 0.6, color: $r('app.color.mac_border') })
    }.width('100%')
  }
}
