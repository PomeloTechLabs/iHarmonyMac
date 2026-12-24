// SPDX-License-Identifier: GPL-3.0-or-later
import { cloneControlElement, ControlElement, ControlElementKind, InputProfile } from '../model/MacModels';
import { HidKeyOption, keyName, QUICK_ACCESSORY_KEYS, QuickAccessoryKey, REMAP_KEY_OPTIONS } from '../input/MacInputPresets';

@Component
export struct InputLayoutEditor {
  @Prop profile: InputProfile;
  @Prop @Watch('selectionChanged') selectedId: string = '';
  @State private expanded: boolean = false;
  @State private dpadIndex: number = 0;
  @State private adding: boolean = false;
  @State private editingBar: boolean = false;
  onAccessory: (codes: number[]) => void = () => {};
  onScale: (id: string, delta: number) => void = () => {};
  onChangeKey: (element: ControlElement) => void = () => {};
  onAdd: (kind: ControlElementKind) => void = () => {};
  onDelete: (id: string) => void = () => {};
  onSave: () => void = () => {};
  onCancel: () => void = () => {};

  private selectionChanged(): void {
    this.editingBar = false;
    this.dpadIndex = 0;
    this.adding = false;
  }

  private codes(): number[] {
    return this.profile.accessory ?? QUICK_ACCESSORY_KEYS.map((item: QuickAccessoryKey) => item.usage);
  }

  private toggleCode(code: number): void {
    const codes = this.codes();
    if (codes.includes(code)) { this.onAccessory(codes.filter((item: number) => item !== code)); }
    else { this.onAccessory(codes.concat([code])); }
  }

  @Builder
  private barEditor() {
    Row({ space: 8 }) {
      Text('按选择顺序排列，再点一次移除').fontSize(12).fontColor($r('app.color.mac_text')).layoutWeight(1)
      this.chip('还原', false, () => {
        this.onAccessory(QUICK_ACCESSORY_KEYS.map((item: QuickAccessoryKey) => item.usage));
      })
    }.width('100%')
    Text(this.codes().map((code: number) => keyName(code)).join('   ') || '未选择快捷键')
      .fontSize(12).fontColor($r('app.color.mac_accent')).maxLines(2).width('100%')
    Scroll() {
      Flex({ wrap: FlexWrap.Wrap }) {
        ForEach(REMAP_KEY_OPTIONS, (opt: HidKeyOption) => {
          Button(opt.label, { type: ButtonType.Normal }).height(30).constraintSize({ minWidth: 38 })
            .fontSize(12).borderRadius(8).padding({ left: 9, right: 9 }).margin({ right: 5, bottom: 6 })
            .backgroundColor(this.codes().includes(opt.usage) ? $r('app.color.mac_selected') : $r('app.color.mac_surface_alt'))
            .fontColor($r('app.color.mac_text')).onClick(() => { this.toggleCode(opt.usage); })
        }, (opt: HidKeyOption) => opt.usage + '-' + this.codes().includes(opt.usage))
      }.width('100%')
    }.height(150).width('100%')
  }

  private selected(): ControlElement | undefined {
    return this.profile.elements.find((item: ControlElement) => item.id === this.selectedId);
  }

  private assign(option: HidKeyOption): void {
    const original = this.selected();
    if (!original) { return; }
    const el = cloneControlElement(original);
    if (el.kind === ControlElementKind.DPAD) {
      el.usages[this.dpadIndex] = option.usage;
      el.label = el.usages.map((code: number) => keyName(code)).join('');
    } else if (el.kind === ControlElementKind.COMBO) {
      const i = el.usages.indexOf(option.usage);
      if (i >= 0) { el.usages.splice(i, 1); }
      else if (el.usages.length < 6) {
        if (option.usage >= 224) { el.usages.unshift(option.usage); }
        else { el.usages.push(option.usage); }
      }
      el.label = el.usages.map((code: number) => keyName(code)).join('') || '组合键';
    } else {
      el.usages = [option.usage];
      el.label = option.label;
      el.subLabel = option.subLabel;
    }
    this.onChangeKey(el);
  }

  @Builder
  private chip(label: string, active: boolean, hit: () => void) {
    Button(label, { type: ButtonType.Capsule }).height(32).fontSize(12)
      .padding({ left: 11, right: 11 })
      .backgroundColor(active ? $r('app.color.mac_accent_fill') : $r('app.color.mac_surface_alt'))
      .fontColor(active ? $r('app.color.mac_on_accent') : $r('app.color.mac_text'))
      .onClick(hit)
  }

  @Builder
  private configure(el: ControlElement) {
    Column({ space: 8 }) {
      Row({ space: 6 }) {
        TextInput({ text: el.label, placeholder: '名称' }).height(32).fontSize(12).maxLength(16).layoutWeight(1)
          .onChange((value: string) => {
            const copy = cloneControlElement(el);
            copy.label = value;
            this.onChangeKey(copy);
          })
        if (el.kind === ControlElementKind.KEY) {
          this.chip('长按锁定', el.lockable, () => {
            const copy = cloneControlElement(el);
            copy.lockable = !el.lockable;
            this.onChangeKey(copy);
          })
        }
        if (el.kind !== ControlElementKind.DPAD) {
          this.chip('圆形', el.round, () => {
            const copy = cloneControlElement(el);
            copy.round = !el.round;
            this.onChangeKey(copy);
          })
        }
        this.chip('删除', false, () => { this.onDelete(el.id); this.expanded = false; })
      }.width('100%')
      if (el.kind === ControlElementKind.MOUSE) {
        Row({ space: 8 }) {
          ForEach(['左键', '右键', '中键'], (name: string, index: number) => {
            this.chip(name, el.mouseButton === (1 << index), () => {
              const copy = cloneControlElement(el);
              copy.label = name;
              copy.mouseButton = 1 << index;
              this.onChangeKey(copy);
            })
          })
        }.width('100%')
      } else {
        if (el.kind === ControlElementKind.DPAD) {
          Row({ space: 6 }) {
            ForEach(['上', '下', '左', '右'], (name: string, index: number) => {
              this.chip(name + ' · ' + keyName(el.usages[index]), this.dpadIndex === index,
                () => { this.dpadIndex = index; })
            }, (name: string, index: number) => name + el.usages[index] + '-' + this.dpadIndex)
          }.width('100%')
        } else if (el.kind === ControlElementKind.COMBO) {
          Text('组合键   ' + el.usages.map((code: number) => keyName(code)).join(' + ') + '   ·   选择 2 至 6 个键，再点一次取消')
            .fontSize(12).fontColor($r('app.color.mac_text')).width('100%')
        }
        Scroll() {
          Flex({ wrap: FlexWrap.Wrap }) {
            ForEach(REMAP_KEY_OPTIONS, (opt: HidKeyOption) => {
              Button(opt.label, { type: ButtonType.Normal }).height(30).constraintSize({ minWidth: 38 })
                .fontSize(12).borderRadius(8).padding({ left: 9, right: 9 }).margin({ right: 5, bottom: 6 })
                .backgroundColor((el.kind === ControlElementKind.DPAD ? el.usages[this.dpadIndex] === opt.usage :
                  el.usages.includes(opt.usage)) ? $r('app.color.mac_selected') : $r('app.color.mac_surface_alt'))
                .fontColor($r('app.color.mac_text')).onClick(() => { this.assign(opt); })
            }, (opt: HidKeyOption) => opt.usage + '-' + el.usages.join('.') + '-' + this.dpadIndex)
          }.width('100%')
        }.height(150).width('100%')
      }
    }.width('100%')
  }

  build() {
    Column({ space: 8 }) {
      Row({ space: 6 }) {
        this.chip('＋ 添加', this.adding, () => { this.editingBar = false; this.adding = !this.adding; this.expanded = false; })
        if (this.selected()) {
          this.chip('−', false, () => { this.onScale(this.selectedId, -0.1); })
          this.chip('＋', false, () => { this.onScale(this.selectedId, 0.1); })
          this.chip(this.expanded ? '收起' : '编辑', this.expanded,
            () => { this.editingBar = false; this.expanded = !this.expanded; this.adding = false; })
        }
        this.chip('快捷栏', this.editingBar, () => {
          this.editingBar = !this.editingBar;
          this.expanded = false;
          this.adding = false;
        })
        Blank()
        this.chip('取消', false, () => { this.onCancel(); })
        this.chip('保存', true, () => { this.onSave(); })
      }.width('100%')
      if (this.editingBar) {
        this.barEditor()
      } else if (this.adding) {
        Row({ space: 6 }) {
          ForEach(['单键', '组合键', '鼠标键', '方向盘'], (name: string, kind: number) => {
            this.chip(name, false, () => { this.onAdd(kind); this.adding = false; this.expanded = true; })
          })
        }.width('100%')
      } else if (this.expanded && this.selected()) {
        this.configure(this.selected()!)
      } else {
        Text(this.selected() ? '已选 ' + this.selected()!.label + '   ·   拖动调整位置，点编辑修改按键' : '添加按键，或选中屏幕上的按键进行编辑')
          .fontSize(12).fontColor($r('app.color.mac_muted')).width('100%')
      }
    }.width('96%').constraintSize({ maxWidth: 600 }).padding(12).borderRadius(18)
      .backgroundColor($r('app.color.mac_overlay')).backgroundBlurStyle(BlurStyle.COMPONENT_REGULAR)
      .border({ width: 0.6, color: $r('app.color.mac_glass_border') })
      .shadow({ radius: 22, color: '#40000000', offsetY: 6 })
  }
}
