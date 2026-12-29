// SPDX-License-Identifier: GPL-3.0-or-later
import { TECH_PREVIEW,desktopFiles } from '../runtime/MacStorage';
import { common } from '@kit.AbilityKit';
import { preferences } from '@kit.ArkData';
import { fileIo, fileShare, fileUri } from '@kit.CoreFileKit';
import { util } from '@kit.ArkTS';
import {
  defaultLaunchPreferences,
  defaultSessionControlState,
  InputProfile,
  LaunchPreferences,
  SessionControlState,
  SharedFolderEntry
} from '../model/MacModels';

const STORE_NAME: string = TECH_PREVIEW ? 'iharmonymac_preview' : 'iharmonymac_ui_prefs';
const KEY_LAUNCH: string = 'launch_preferences_v1';
const KEY_CONTROLS: string = 'session_controls_v1';
const KEY_INPUT_PROFILE: string = 'input_profile_v1';
const KEY_SHARED_FOLDERS: string = 'shared_folders_v1';
const KEY_HOST_START: string = 'last_host_start_v1';
const KEY_WIFI_SHARING: string = 'wifi_sharing_v1';

export class MacPreferences {
  private static store(context: common.UIAbilityContext): preferences.Preferences | null {
    try {
      return preferences.getPreferencesSync(context, { name: STORE_NAME });
    } catch (_) {
      return null;
    }
  }

  // One local PID and start time, overwritten on each cold start. A delayed
  // system event alone cannot identify the immediately preceding host.
  static replaceHostStart(context: common.UIAbilityContext, pid: number, now: number): string {
    try {
      const pref = MacPreferences.store(context);
      if (!pref) { return ''; }
      const previous = pref.getSync(KEY_HOST_START, '');
      pref.putSync(KEY_HOST_START, String(pid) + '/' + String(now));
      pref.flush().catch(() => {});
      return typeof previous === 'string' ? previous : '';
    } catch (_) {
      return '';
    }
  }

  static loadLaunch(context: common.UIAbilityContext): LaunchPreferences {
    const defaults = defaultLaunchPreferences();
    try {
      const pref = MacPreferences.store(context);
      if (!pref) { return defaults; }
      const raw = pref.getSync(KEY_LAUNCH, '') as string;
      if (!raw) { return defaults; }
      const parsed = JSON.parse(raw) as Partial<LaunchPreferences>;
      return {
        nativePac: typeof parsed.nativePac === 'boolean' ? parsed.nativePac : defaults.nativePac,
        uiTestProfile: typeof parsed.uiTestProfile === 'boolean' ? parsed.uiTestProfile : defaults.uiTestProfile,
        hudMode: typeof parsed.hudMode === 'number' ? Math.max(0, Math.min(2, parsed.hudMode)) : defaults.hudMode,
        hudTransparency: typeof parsed.hudTransparency === 'number' ?
          Math.max(0, Math.min(90, parsed.hudTransparency)) : defaults.hudTransparency,
        hudX: typeof parsed.hudX === 'number' ? parsed.hudX : defaults.hudX,
        hudY: typeof parsed.hudY === 'number' ? parsed.hudY : defaults.hudY
      };
    } catch (_) {
      return defaults;
    }
  }

  static saveLaunch(context: common.UIAbilityContext, value: LaunchPreferences): void {
    try {
      const pref = MacPreferences.store(context);
      if (!pref) { return; }
      pref.putSync(KEY_LAUNCH, JSON.stringify(value));
      void pref.flush();
    } catch (_) {
      // Non-fatal preference persistence failure.
    }
  }

  static loadSessionControl(context: common.UIAbilityContext): SessionControlState {
    const defaults = defaultSessionControlState();
    try {
      const pref = MacPreferences.store(context);
      if (!pref) { return defaults; }
      const raw = pref.getSync(KEY_CONTROLS, '') as string;
      if (!raw) { return defaults; }
      const parsed = JSON.parse(raw) as Partial<SessionControlState>;
      return {
        barOpacity: typeof parsed.barOpacity === 'number' ?
          Math.max(20, Math.min(100, Math.round(parsed.barOpacity))) : defaults.barOpacity,
        x: typeof parsed.x === 'number' ? Math.max(0, Math.min(1, parsed.x)) : defaults.x,
        y: typeof parsed.y === 'number' ? Math.max(0, Math.min(1, parsed.y)) : defaults.y,
        expanded: typeof parsed.expanded === 'boolean' ? parsed.expanded : defaults.expanded,
        controlsVisible: typeof parsed.controlsVisible === 'boolean' ?
          parsed.controlsVisible : defaults.controlsVisible,
        windowSwipe: typeof parsed.windowSwipe === 'number' && Number.isInteger(parsed.windowSwipe) &&
          parsed.windowSwipe >= 0 && parsed.windowSwipe <= 3 ? parsed.windowSwipe : defaults.windowSwipe,
        touchpadMode: typeof parsed.touchpadMode === 'boolean' ? parsed.touchpadMode : defaults.touchpadMode
      };
    } catch (_) {
      return defaults;
    }
  }

  static saveSessionControl(context: common.UIAbilityContext, value: SessionControlState): void {
    try {
      const pref = MacPreferences.store(context);
      if (!pref) { return; }
      pref.putSync(KEY_CONTROLS, JSON.stringify(value));
      void pref.flush();
    } catch (_) {
      // Non-fatal.
    }
  }

  static loadInputProfile(context: common.UIAbilityContext, fallback: InputProfile): InputProfile {
    try {
      const pref = MacPreferences.store(context);
      if (!pref) { return fallback; }
      const raw = pref.getSync(KEY_INPUT_PROFILE, '') as string;
      if (!raw) { return fallback; }
      const parsed = JSON.parse(raw) as InputProfile;
      if (parsed && typeof parsed.id === 'string' && Array.isArray(parsed.elements)) {
        return parsed;
      }
      return fallback;
    } catch (_) {
      return fallback;
    }
  }

  static saveInputProfile(context: common.UIAbilityContext, profile: InputProfile): boolean {
    try {
      const pref = MacPreferences.store(context);
      if (!pref) { return false; }
      pref.putSync(KEY_INPUT_PROFILE, JSON.stringify(profile));
      void pref.flush();
      return true;
    } catch (_) {
      return false;
    }
  }

  static sharePolicy(uri: string): fileShare.PolicyInfo[] {
    return [{ uri: uri, operationMode: fileShare.OperationMode.READ_MODE | fileShare.OperationMode.WRITE_MODE }];
  }

  static sharePath(uri: string): string {
    const file = new fileUri.FileUri(uri);
    const path = file.path.replace(/\/+$/, '');
    if (!uri.startsWith('file://') || file.isRemoteUri() || !path.startsWith('/storage/Users/currentUser/') ||
        /[\x00-\x1f]/.test(path) || /\/(\.\.?)(\/|$)/.test(path)) {
      throw new Error('请选择鸿蒙文件管理中的本地目录');
    }
    return path;
  }

  static async prepareShares(context: common.UIAbilityContext): Promise<void> {
    const manifest = desktopFiles(context) + '/macos-shares';
    const rows: string[] = [];
    for (const item of MacPreferences.loadSharedFolders(context)) {
      try {
        if (!item.name || /^[.]/.test(item.name) || /[\/\\\x00-\x1f]/.test(item.name)) { continue; }
        const path = MacPreferences.sharePath(item.uri);
        const policy = MacPreferences.sharePolicy(item.uri);
        if (!(await fileShare.checkPersistentPermission(policy))[0]) { continue; }
        await fileShare.activatePermission(policy);
        if (!fileIo.statSync(path).isDirectory()) { continue; }
        rows.push(item.name + '\t' + path + '\n');
      } catch (_) {
        // Missing grants remain in preferences for explicit re-selection.
      }
    }
    const file = fileIo.openSync(manifest + '.new', fileIo.OpenMode.CREATE |
      fileIo.OpenMode.WRITE_ONLY | fileIo.OpenMode.TRUNC);
    try {
      if (rows.length > 0) {
        const bytes = new util.TextEncoder().encodeInto(rows.join(''));
        if (fileIo.writeSync(file.fd, bytes.buffer) !== bytes.byteLength) {
          throw new Error('共享目录配置未写完整');
        }
      }
    } finally { fileIo.closeSync(file); }
    fileIo.renameSync(manifest + '.new', manifest);
  }

  static loadSharedFolders(context: common.UIAbilityContext): SharedFolderEntry[] {
    try {
      const pref = MacPreferences.store(context);
      if (!pref) { return []; }
      const raw = pref.getSync(KEY_SHARED_FOLDERS, '') as string;
      if (!raw) { return []; }
      const parsed = JSON.parse(raw) as SharedFolderEntry[];
      return Array.isArray(parsed) ? parsed : [];
    } catch (_) {
      return [];
    }
  }

  static saveSharedFolders(context: common.UIAbilityContext, folders: SharedFolderEntry[]): void {
    try {
      const pref = MacPreferences.store(context);
      if (!pref) { return; }
      pref.putSync(KEY_SHARED_FOLDERS, JSON.stringify(folders));
      void pref.flush();
    } catch (_) {
      // Non-fatal.
    }
  }

  static loadWifiSharing(context: common.UIAbilityContext): boolean {
    try {
      const pref = MacPreferences.store(context);
      if (!pref) { return true; }
      const raw = pref.getSync(KEY_WIFI_SHARING, true);
      return typeof raw === 'boolean' ? raw : true;
    } catch (_) {
      return true;
    }
  }

  static saveWifiSharing(context: common.UIAbilityContext, enabled: boolean): void {
    try {
      const pref = MacPreferences.store(context);
      if (!pref) { return; }
      pref.putSync(KEY_WIFI_SHARING, enabled);
      void pref.flush();
    } catch (_) {
      // Non-fatal.
    }
  }
}
