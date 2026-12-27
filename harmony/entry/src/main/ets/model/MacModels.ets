// SPDX-License-Identifier: GPL-3.0-or-later
import { TECH_PREVIEW } from '../runtime/MacStorage';

export interface EnvironmentStatus {
  fullImportReady: boolean;
  minimalRootReady: boolean;
  nativeCacheReady: boolean;
  nativeImagesReady: boolean;
  localRestoreReady: boolean;
  activeVolume: string; // 'finder' | 'setup' | 'single' | 'missing'
  originalInode: number;
  testInode: number;
  testProfileReady: boolean;
  noWirelessHardware: boolean;
  setupRamdisk: boolean;
  applePush: boolean;
  appServices: boolean;
  idlePageout: boolean;
  panelSmall: boolean;
  desktopBalanceAvailable: boolean;
  desktopBalance: boolean;
  desktopLocal: boolean;
  panelReadback: boolean;
  gpuState: string; // 'idle' | 'starting' | 'ready' | 'failed'
  sessionRunning: boolean;
  sessionPid: number;
  sessionMode: string;
  elapsedSec: number;
}

export function emptyEnvironmentStatus(): EnvironmentStatus {
  return {
    fullImportReady: false,
    minimalRootReady: false,
    nativeCacheReady: false,
    nativeImagesReady: false,
    localRestoreReady: false,
    activeVolume: 'missing',
    originalInode: 0,
    testInode: 0,
    testProfileReady: false,
    noWirelessHardware: false,
    setupRamdisk: false,
    applePush: false,
    appServices: false,
    idlePageout: false,
    panelSmall: false,
    desktopBalanceAvailable: false,
    desktopBalance: false,
    desktopLocal: false,
    panelReadback: false,
    gpuState: 'idle',
    sessionRunning: false,
    sessionPid: -1,
    sessionMode: '',
    elapsedSec: 0
  };
}

export interface SessionStatus {
  running: boolean;
  pid: number;
  lastExitCode: number;
  mode: string;
  gpuState: string;
  elapsedSec: number;
  stageIndex: number;
  stageDetail: string;
  bootUuid: string;
  rssKiB: number;
  panelPresents: number;
  gpuName: string;
  recentLogs: string[];
}

export function emptySessionStatus(): SessionStatus {
  return {
    running: false,
    pid: -1,
    lastExitCode: 0,
    mode: '',
    gpuState: 'idle',
    elapsedSec: 0,
    stageIndex: 0,
    stageDetail: '等待启动',
    bootUuid: '',
    rssKiB: 0,
    panelPresents: 0,
    gpuName: '',
    recentLogs: []
  };
}

export interface StorageCategory {
  id: string;
  bytes: number;
  files: number;
}

export interface StorageReport {
  complete: boolean;
  totalBytes: number;
  categories: StorageCategory[];
}

export interface CleanupResult {
  ok: boolean;
  removedFiles: number;
  freedBytes: number;
  message: string;
}

export interface ImportStatus {
  active: boolean;
  done: boolean;
  failed: boolean;
  fileName: string;
  detectedKind: string;
  stage: string;
  savedPath: string;
  error: string;
  bytesCopied: number;
  bytesTotal: number;
}

export function emptyImportStatus(): ImportStatus {
  return {
    active: false,
    done: false,
    failed: false,
    fileName: '',
    detectedKind: '',
    stage: '空闲',
    savedPath: '',
    error: '',
    bytesCopied: 0,
    bytesTotal: 0
  };
}

export interface LaunchPreferences {
  nativePac: boolean;
  uiTestProfile: boolean;
  hudMode: number; // 0=off, 1=compact, 2=detailed
  hudTransparency: number; // 0..90
  hudX: number;
  hudY: number;
}

export function defaultLaunchPreferences(): LaunchPreferences {
  return {
    nativePac: true,
    uiTestProfile: true,
    hudMode: TECH_PREVIEW ? 0 : 1,
    hudTransparency: 20,
    hudX: 14,
    hudY: 56
  };
}

export interface SessionControlState {
  barOpacity: number;
  x: number; // 0..1 normalized
  y: number; // 0..1 normalized
  expanded: boolean;
  controlsVisible: boolean;
  touchpadMode: boolean;
  windowSwipe: number; // 0 off, 1 Spaces, 2 applications, 3 windows in this application
}

export function defaultSessionControlState(): SessionControlState {
  return {
    barOpacity: 100,
    x: 0.5,
    y: 0.0,
    expanded: false,
    controlsVisible: false,
    touchpadMode: !TECH_PREVIEW,
    windowSwipe: 1
  };
}

export interface SharedFolderEntry {
  name: string;
  uri: string;
}

export enum ControlElementKind {
  KEY = 0,
  COMBO = 1,
  MOUSE = 2,
  DPAD = 3
}

export interface ControlElement {
  id: string;
  label: string;
  subLabel: string;
  kind: ControlElementKind;
  x: number; // normalized center X (0..1)
  y: number; // normalized center Y (0..1)
  width: number; // base vp width
  height: number; // base vp height
  scale: number;
  usages: number[]; // USB HID Keyboard usages (page 7)
  mouseButton: number; // 1=LMB, 2=RMB, 4=MMB
  lockable: boolean; // short tap = tap, long press >= 400ms = toggle lock
  round: boolean;
}

export interface InputProfile {
  id: string;
  name: string;
  overlayOpacity: number; // 20..100
  elements: ControlElement[];
  accessory?: number[];
}

export function cloneControlElement(src: ControlElement): ControlElement {
  return {
    id: src.id,
    label: src.label,
    subLabel: src.subLabel,
    kind: src.kind,
    x: src.x,
    y: src.y,
    width: src.width,
    height: src.height,
    scale: src.scale,
    usages: src.usages.slice(),
    mouseButton: src.mouseButton,
    lockable: src.lockable,
    round: src.round
  };
}

export function cloneInputProfile(src: InputProfile): InputProfile {
  return {
    id: src.id,
    name: src.name,
    overlayOpacity: src.overlayOpacity,
    accessory: src.accessory?.slice(),
    elements: src.elements.map((item: ControlElement) => cloneControlElement(item))
  };
}

export function formatByteSize(bytes: number): string {
  if (!Number.isFinite(bytes) || bytes <= 0) { return '0 B'; }
  const units: string[] = ['B', 'KB', 'MB', 'GB', 'TB'];
  let value: number = bytes;
  let unit: number = 0;
  while (value >= 1024 && unit < units.length - 1) {
    value /= 1024;
    unit += 1;
  }
  return (unit === 0 ? value.toFixed(0) : value.toFixed(2)) + ' ' + units[unit];
}
