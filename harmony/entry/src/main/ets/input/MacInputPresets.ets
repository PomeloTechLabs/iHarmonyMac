// SPDX-License-Identifier: GPL-3.0-or-later
import { ControlElement, ControlElementKind, InputProfile } from '../model/MacModels';

// USB HID Keyboard/Keypad Page (0x07) usages for macOS.
export const HID_A: number = 4;
export const HID_C: number = 6;
export const HID_D: number = 7;
export const HID_E: number = 8;
export const HID_N: number = 17;
export const HID_Q: number = 20;
export const HID_R: number = 21;
export const HID_S: number = 22;
export const HID_V: number = 25;
export const HID_W: number = 26;
export const HID_X: number = 27;
export const HID_Z: number = 29;
export const HID_ENTER: number = 40;
export const HID_ESC: number = 41;
export const HID_BACKSPACE: number = 42;
export const HID_TAB: number = 43;
export const HID_SPACE: number = 44;
export const HID_RIGHT: number = 79;
export const HID_LEFT: number = 80;
export const HID_DOWN: number = 81;
export const HID_UP: number = 82;
export const HID_LCTRL: number = 224;
export const HID_LSHIFT: number = 225;
export const HID_LOPT: number = 226;
export const HID_LCMD: number = 227;

export interface PresetDescriptor {
  id: string;
  name: string;
  description: string;
}

export const MAC_INPUT_PRESETS: PresetDescriptor[] = [
  { id: 'macos-office', name: 'macOS 办公与 Finder', description: '长按可锁定 ⌘/⌥/⌃/⇧，右侧含 Finder 快捷组合（⌘N/⌘W/⌘↑/⌘Space）与鼠标按键' },
  { id: 'macos-terminal', name: '终端与方向键', description: '适合终端与登录界面，含方向键、回车、退格与修饰键' },
  { id: 'macos-gaming', name: '游戏 / FPS', description: '左侧 WASD 十字键，右侧鼠标左右键、跳跃与冲刺' }
];

export interface HidKeyOption {
  label: string;
  subLabel: string;
  usage: number;
}

export const REMAP_KEY_OPTIONS: HidKeyOption[] = [
  { label: '⌘', subLabel: 'Cmd', usage: HID_LCMD },
  { label: '⌥', subLabel: 'Opt', usage: HID_LOPT },
  { label: '⌃', subLabel: 'Ctrl', usage: HID_LCTRL },
  { label: '⇧', subLabel: 'Shift', usage: HID_LSHIFT },
  { label: 'Esc', subLabel: '', usage: HID_ESC },
  { label: 'Tab', subLabel: '', usage: HID_TAB },
  { label: 'Space', subLabel: '空格', usage: HID_SPACE },
  { label: '↵', subLabel: 'Enter', usage: HID_ENTER },
  { label: '⌫', subLabel: 'Del', usage: HID_BACKSPACE },
  { label: '↑', subLabel: '', usage: HID_UP },
  { label: '↓', subLabel: '', usage: HID_DOWN },
  { label: '←', subLabel: '', usage: HID_LEFT },
  { label: '→', subLabel: '', usage: HID_RIGHT },
  { label: '右⌘', subLabel: '', usage: 231 },
  { label: '右⌥', subLabel: '', usage: 230 },
  { label: '右⌃', subLabel: '', usage: 228 },
  { label: '右⇧', subLabel: '', usage: 229 }
];

function addKeyRange(start: number, names: string[]): void {
  names.forEach((label: string, index: number) => {
    REMAP_KEY_OPTIONS.push({ label: label, subLabel: '', usage: start + index });
  });
}
addKeyRange(4, 'ABCDEFGHIJKLMNOPQRSTUVWXYZ1234567890'.split(''));
addKeyRange(45, ['-', '=', '[', ']', '\\', '#', ';', "'", String.fromCharCode(96), ',', '.', '/', 'Caps']);
addKeyRange(58, ['F1', 'F2', 'F3', 'F4', 'F5', 'F6', 'F7', 'F8', 'F9', 'F10', 'F11', 'F12',
  'PrtSc', 'ScrLk', 'Pause', 'Ins', 'Home', 'PgUp', 'Del', 'End', 'PgDn']);
addKeyRange(83, ['Num', '数字/', '数字*', '数字-', '数字+', '数字↵', '数字1', '数字2', '数字3', '数字4',
  '数字5', '数字6', '数字7', '数字8', '数字9', '数字0', '数字.', 'ISO', '菜单', '电源', '数字=',
  'F13', 'F14', 'F15', 'F16', 'F17', 'F18', 'F19', 'F20', 'F21', 'F22', 'F23', 'F24']);
export function keyName(code: number): string {
  return REMAP_KEY_OPTIONS.find((key: HidKeyOption) => key.usage === code)?.label ?? String(code);
}

export function newControl(kind: ControlElementKind, count: number): ControlElement {
  const id = 'control-' + Date.now().toString() + '-' + count;
  const x = 0.35 + (count % 5) * 0.075;
  const y = 0.58 + (count % 3) * 0.09;
  if (kind === ControlElementKind.DPAD) { return dpadEl(id, x, y, [26, 22, 4, 7]); }
  if (kind === ControlElementKind.COMBO) { return comboEl(id, '⌘C', x, y, [227, 6]); }
  if (kind === ControlElementKind.MOUSE) { return mouseEl(id, '左键', x, y, 1); }
  return keyEl(id, 'A', '', x, y, 4);
}

export interface QuickAccessoryKey {
  label: string;
  usage: number;
  lockable: boolean;
}

export const QUICK_ACCESSORY_KEYS: QuickAccessoryKey[] = [
  { label: '⌘', usage: HID_LCMD, lockable: true },
  { label: '⌥', usage: HID_LOPT, lockable: true },
  { label: '⌃', usage: HID_LCTRL, lockable: true },
  { label: '⇧', usage: HID_LSHIFT, lockable: true },
  { label: 'Esc', usage: HID_ESC, lockable: false },
  { label: 'Tab', usage: HID_TAB, lockable: false },
  { label: '←', usage: HID_LEFT, lockable: false },
  { label: '↑', usage: HID_UP, lockable: false },
  { label: '↓', usage: HID_DOWN, lockable: false },
  { label: '→', usage: HID_RIGHT, lockable: false },
  { label: '⌫', usage: HID_BACKSPACE, lockable: false },
  { label: '↵', usage: HID_ENTER, lockable: false }
];

function keyEl(id: string, label: string, subLabel: string, x: number, y: number, usage: number,
  lockable: boolean = false, width: number = 56, height: number = 48, round: boolean = false): ControlElement {
  return {
    id: id,
    label: label,
    subLabel: subLabel,
    kind: ControlElementKind.KEY,
    x: x,
    y: y,
    width: width,
    height: height,
    scale: 1,
    usages: [usage],
    mouseButton: 0,
    lockable: lockable,
    round: round
  };
}

function comboEl(id: string, label: string, x: number, y: number, usages: number[],
  width: number = 68, height: number = 42): ControlElement {
  return {
    id: id,
    label: label,
    subLabel: '',
    kind: ControlElementKind.COMBO,
    x: x,
    y: y,
    width: width,
    height: height,
    scale: 1,
    usages: usages,
    mouseButton: 0,
    lockable: false,
    round: false
  };
}

function mouseEl(id: string, label: string, x: number, y: number, button: number,
  width: number = 62, height: number = 48, round: boolean = false): ControlElement {
  return {
    id: id,
    label: label,
    subLabel: '',
    kind: ControlElementKind.MOUSE,
    x: x,
    y: y,
    width: width,
    height: height,
    scale: 1,
    usages: [],
    mouseButton: button,
    lockable: false,
    round: round
  };
}

function dpadEl(id: string, x: number, y: number, usages: number[]): ControlElement {
  return {
    id: id,
    label: 'WASD',
    subLabel: '',
    kind: ControlElementKind.DPAD,
    x: x,
    y: y,
    width: 146,
    height: 146,
    scale: 1,
    usages: usages, // [up, down, left, right]
    mouseButton: 0,
    lockable: false,
    round: true
  };
}

export function createPresetProfile(presetId: string, opacity: number = 82): InputProfile {
  if (presetId === 'macos-gaming') {
    return {
      id: 'macos-gaming',
      name: '游戏 / FPS',
      overlayOpacity: opacity,
      elements: [
        dpadEl('wasd', 0.14, 0.72, [HID_W, HID_S, HID_A, HID_D]),
        keyEl('esc', 'Esc', '', 0.07, 0.24, HID_ESC, false, 52, 38),
        keyEl('tab', 'Tab', '', 0.15, 0.24, HID_TAB, false, 52, 38),
        keyEl('shift', 'Shift', '锁', 0.08, 0.44, HID_LSHIFT, true, 58, 44),
        mouseEl('lmb', 'LMB', 0.84, 0.64, 1, 60, 60, true),
        mouseEl('rmb', 'RMB', 0.93, 0.56, 2, 56, 56, true),
        keyEl('space', 'Space', '', 0.88, 0.80, HID_SPACE, false, 84, 46),
        keyEl('key-e', 'E', '', 0.77, 0.50, HID_E, false, 48, 48, true),
        keyEl('key-r', 'R', '', 0.85, 0.43, HID_R, false, 48, 48, true)
      ]
    };
  }
  if (presetId === 'macos-terminal') {
    return {
      id: 'macos-terminal',
      name: '终端与方向键',
      overlayOpacity: opacity,
      elements: [
        keyEl('cmd', '⌘', 'Cmd', 0.07, 0.56, HID_LCMD, true, 54, 46),
        keyEl('ctrl', '⌃', 'Ctrl', 0.15, 0.56, HID_LCTRL, true, 54, 46),
        keyEl('esc', 'Esc', '', 0.07, 0.69, HID_ESC, false, 54, 42),
        keyEl('tab', 'Tab', '', 0.15, 0.69, HID_TAB, false, 54, 42),
        keyEl('bs', '⌫', '', 0.07, 0.81, HID_BACKSPACE, false, 54, 42),
        keyEl('ret', '↵', '', 0.15, 0.81, HID_ENTER, false, 54, 42),
        dpadEl('arrows', 0.86, 0.68, [HID_UP, HID_DOWN, HID_LEFT, HID_RIGHT]),
        comboEl('cmd-c', '⌘C', 0.78, 0.44, [HID_LCMD, HID_C], 56, 38),
        comboEl('cmd-v', '⌘V', 0.86, 0.44, [HID_LCMD, HID_V], 56, 38),
        comboEl('ctrl-c', '⌃C', 0.94, 0.44, [HID_LCTRL, HID_C], 56, 38),
        mouseEl('lmb', '左键', 0.80, 0.89, 1, 60, 42),
        mouseEl('rmb', '右键', 0.90, 0.89, 2, 60, 42)
      ]
    };
  }
  return {
    id: 'macos-office',
    name: 'macOS 办公与 Finder',
    overlayOpacity: opacity,
    elements: [
      keyEl('cmd', '⌘', 'Cmd', 0.07, 0.54, HID_LCMD, true, 56, 48),
      keyEl('opt', '⌥', 'Opt', 0.15, 0.54, HID_LOPT, true, 56, 48),
      keyEl('ctrl', '⌃', 'Ctrl', 0.07, 0.67, HID_LCTRL, true, 56, 48),
      keyEl('shift', '⇧', 'Shift', 0.15, 0.67, HID_LSHIFT, true, 56, 48),
      keyEl('esc', 'Esc', '', 0.07, 0.79, HID_ESC, false, 56, 42),
      keyEl('tab', 'Tab', '', 0.15, 0.79, HID_TAB, false, 56, 42),
      comboEl('spotlight', '⌘ Space', 0.83, 0.40, [HID_LCMD, HID_SPACE], 80, 40),
      comboEl('switch-app', '⌘ Tab', 0.93, 0.40, [HID_LCMD, HID_TAB], 72, 40),
      comboEl('finder-new', '⌘N', 0.78, 0.51, [HID_LCMD, HID_N], 56, 40),
      comboEl('finder-close', '⌘W', 0.86, 0.51, [HID_LCMD, HID_W], 56, 40),
      comboEl('finder-up', '⌘↑', 0.94, 0.51, [HID_LCMD, HID_UP], 56, 40),
      comboEl('copy', '⌘C', 0.78, 0.62, [HID_LCMD, HID_C], 56, 40),
      comboEl('paste', '⌘V', 0.86, 0.62, [HID_LCMD, HID_V], 56, 40),
      comboEl('quit', '⌘Q', 0.94, 0.62, [HID_LCMD, HID_Q], 56, 40),
      mouseEl('lmb', '左键', 0.78, 0.76, 1, 64, 48),
      mouseEl('rmb', '右键', 0.88, 0.76, 2, 64, 48),
      mouseEl('mmb', '中键', 0.96, 0.76, 4, 46, 48)
    ]
  };
}
