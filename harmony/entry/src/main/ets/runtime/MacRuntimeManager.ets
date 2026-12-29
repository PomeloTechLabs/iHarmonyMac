// SPDX-License-Identifier: GPL-3.0-or-later
import { TECH_PREVIEW,desktopFiles } from '../runtime/MacStorage';
import { appManager, common } from '@kit.AbilityKit';
import { deviceInfo } from '@kit.BasicServicesKit';
import { taskpool } from '@kit.ArkTS';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { connection } from '@kit.NetworkKit';
import { wifiManager } from '@kit.ConnectivityKit';
import { fileIo } from '@kit.CoreFileKit';
import { MacPreferences } from './MacPreferences';
import { MacJournal } from './MacJournal';
import { MacHostDevices } from './MacHostDevices';
import {
  cancelImport,
  checkGraphics,
  cleanStorage,
  prepareRestoreFd,
  installApplicationFd,
  inspectEnvironment,
  readImportStatus,
  readSessionStatus,
  readStorageUsage,
  selectDataVolume,
  setConfigFlag,
  start,
  stopSession
} from 'libiharmony.so';
import {
  CleanupResult,
  emptyEnvironmentStatus,
  emptyImportStatus,
  emptySessionStatus,
  EnvironmentStatus,
  ImportStatus,
  LaunchPreferences,
  SessionStatus,
  StorageReport
} from '../model/MacModels';

@Concurrent
function queryGraphics(): string {
  return checkGraphics();
}

@Concurrent
function scanStorageTree(filesDir: string): string {
  return readStorageUsage(filesDir);
}

export function isPanelMode(mode: string): boolean {
  return mode === 'macos-desktop' ||
    mode === 'macos-desktop-trace' || mode === 'macos-display-probe' ||
    mode === 'macos-full-desktop' || mode === 'macos-native-full-desktop' || mode === 'macos-full-desktop-trace' ||
    mode === 'macos-test-desktop' || mode === 'macos-native-test-desktop' ||
    mode === 'macos-native-ui-test';
}

export class MacRuntimeManager {
  static async graphicsCheck(): Promise<string> {
    try {
      const result = await taskpool.execute(queryGraphics) as string;
      MacRuntimeManager.pollNow();
      return result;
    } catch (_) {
      return '未能读取 Vulkan 信息，可在「运行与日志」中导出诊断日志。';
    }
  }

  private static pollTimer: number = -1;
  private static sampleTime: number = 0;
  private static lastPresents: number = 0;
  private static filesDir: string = '';
  private static lastStatus: SessionStatus = emptySessionStatus();
  private static nextNetworkCheck: number = 0;
  private static networkEpoch: number = 0;
  private static networkTimeout: number = -1;
  private static networkTimer: number = -1;
  private static networkObserver: connection.NetConnection | undefined = undefined;
  private static wifiStateHandler: ((state: number) => void) | undefined = undefined;
  private static wifiConnHandler: ((state: number) => void) | undefined = undefined;
  private static linkSnapshot: string = '';
  private static wifiNetId: number = 0;

  // Only publish the selected interface and its current resolver data. A
  // separate guest process verifies the address before updating configd.
  private static publishLink(props?: connection.ConnectionProperties, validated: boolean = false,
    wifi: boolean = false): void {
    if (!MacRuntimeManager.filesDir) { return; }
    let snapshot = '{}';
    if (props) {
      const ip = props.linkAddresses.find((item: connection.LinkAddress) =>
        item.address.address.includes('.') && !item.address.address.includes(':'));
      // Older NetworkKit providers return an IPv4 default destination without
      // populating the derived isDefaultRoute and hasGateway flags.
      const route = props.routes.find((r: connection.RouteInfo) =>
        (!r.interface || r.interface === props.interfaceName) && !r.isExcludedRoute &&
        (r.isDefaultRoute || (r.destination.prefixLength === 0 && r.destination.address.address === '0.0.0.0')) &&
        r.gateway.address.includes('.') && !r.gateway.address.includes(':') && r.gateway.address !== '0.0.0.0');
      if (ip) {
        snapshot = JSON.stringify({ name: props.interfaceName, address: ip.address.address, validated: validated, wifi: wifi,
          router: route?.gateway.address ?? '', dns: props.dnses.slice(0, 6).map((n: connection.NetAddress) => n.address) });
      }
      if (snapshot !== MacRuntimeManager.linkSnapshot) {
        MacJournal.event('link ipv4 routes gateway dns', [ip ? 1 : 0, props.routes.length, route ? 1 : 0, props.dnses.length]);
        hilog.info(0x1200, 'IHarmony', 'macOS host network IPv4=%{public}d routes=%{public}d gateway=%{public}d dns=%{public}d',
          ip ? 1 : 0, props.routes.length, route ? 1 : 0, props.dnses.length);
      }
    }
    if (snapshot === MacRuntimeManager.linkSnapshot) { return; }
    const path = MacRuntimeManager.filesDir + '/macos-network.json';
    try {
      const file = fileIo.openSync(path + '.new', fileIo.OpenMode.CREATE |
        fileIo.OpenMode.WRITE_ONLY | fileIo.OpenMode.TRUNC);
      try {
        if (fileIo.writeSync(file.fd, snapshot) !== snapshot.length) { return; }
      } finally {
        fileIo.closeSync(file);
      }
      fileIo.renameSync(path + '.new', path);
      MacRuntimeManager.linkSnapshot = snapshot;
    } catch (_) {
      hilog.warn(0x1200, 'IHarmony', 'macOS network snapshot unavailable');
    }
  }

  // macHostBearer describes the selected default only. A powered radio or
  // an unrelated secondary network cannot establish Wi-Fi association.
  private static defaultBearer(types: connection.NetBearType[]): number {
    if (types.includes(connection.NetBearType.BEARER_VPN)) { return 4; }
    if (types.length === 0) { return 0; }
    if (types.length !== 1) { return 6; }
    switch (types[0]) {
      case connection.NetBearType.BEARER_WIFI: return 1;
      case connection.NetBearType.BEARER_ETHERNET: return 2;
      case connection.NetBearType.BEARER_CELLULAR: return 3;
      case connection.NetBearType.BEARER_BLUETOOTH: return 5;
      default: return 6;
    }
  }

  private static stationUnit(name: string): number {
    // Only expose an exact, canonical station interface. Zero means that
    // the default network cannot identify a local Wi-Fi adapter.
    if (/^(?:wlan|wifi)(?:0|[1-9][0-9]{0,2})$/.test(name)) {
      const index = Number(name.slice(4));
      if (index <= 255) { return index + (name.startsWith('wlan') ? 1 : 257); }
    }
    return 0;
  }

  private static setNetwork(label: string, bearer: number, props?: connection.ConnectionProperties,
    validated: boolean = false, netId: number = 0): void {
    const unit = bearer === 1 ? MacRuntimeManager.stationUnit(props?.interfaceName ?? '') : 0;
    const station = unit > 0 && Number.isSafeInteger(netId) && netId > 0 ? netId : 0;
    const prevUnit = AppStorage.get<number>('macHostWifiUnit') ?? 0;
    const prevBearer = AppStorage.get<number>('macHostBearer') ?? 0;
    const prevLabel = AppStorage.get<string>('macHostNetwork') ?? '';
    const linkChanged = station !== MacRuntimeManager.wifiNetId || unit !== prevUnit || bearer !== prevBearer;
    if (station !== MacRuntimeManager.wifiNetId || unit !== prevUnit) {
      MacHostDevices.clearLinkDetails();
    }
    MacRuntimeManager.wifiNetId = station;
    if (AppStorage.get<number>('macHostWifiNetId') !== station) {
      AppStorage.setOrCreate('macHostWifiNetId', station);
    }
    MacRuntimeManager.publishLink(props, validated, unit > 0);
    if (prevUnit !== unit) {
      AppStorage.setOrCreate('macHostWifiUnit', unit);
    }
    if (prevBearer !== bearer) {
      AppStorage.setOrCreate('macHostBearer', bearer);
    }
    if (prevLabel !== label) {
      AppStorage.setOrCreate('macHostNetwork', label);
      hilog.info(0x1200, 'IHarmony', 'macOS host network %{public}s', label);
    }
    if (linkChanged || prevLabel !== label) {
      if (typeof MacHostDevices.refresh === 'function') {
        void MacHostDevices.refresh(true);
      }
    }
  }

  private static invalidateNetworkRequest(): void {
    ++MacRuntimeManager.networkEpoch;
    if (MacRuntimeManager.networkTimeout >= 0) {
      clearTimeout(MacRuntimeManager.networkTimeout);
      MacRuntimeManager.networkTimeout = -1;
    }
  }

  // NetworkKit can deliver lost, available, capabilities and addresses in
  // one handover. Invalidate the previous request immediately, then read
  // the current default once for this burst. An event can revoke consent
  // immediately but cannot establish which network is the current default.
  private static networkChanged(lost: boolean = false): void {
    // Suspend stale link details while resolving an event, without discarding
    // the user's sync preference so reconnects and handovers sync automatically.
    AppStorage.setOrCreate('macHostWifiNetId', 0);
    if (lost) {
      MacRuntimeManager.wifiNetId = 0;
    }
    AppStorage.setOrCreate('macHostLinkEpoch', (AppStorage.get<number>('macHostLinkEpoch') ?? 0) + 1);
    MacHostDevices.clearLinkDetails(!lost);
    MacRuntimeManager.invalidateNetworkRequest();
    if (MacRuntimeManager.networkTimer >= 0) { return; }
    MacRuntimeManager.networkTimer = setTimeout(() => {
      MacRuntimeManager.networkTimer = -1;
      MacRuntimeManager.nextNetworkCheck = 0;
      void MacRuntimeManager.refreshNetwork();
    }, 100);
  }

  private static unregisterNetwork(observer: connection.NetConnection): void {
    try { observer.unregister(() => {}); } catch (_) {}
  }

  private static watchNetwork(): void {
    try {
      const observer = connection.createNetConnection();
      const changed = (): void => {
        if (MacRuntimeManager.networkObserver === observer) { MacRuntimeManager.networkChanged(); }
      };
      const lost = (): void => {
        if (MacRuntimeManager.networkObserver === observer) { MacRuntimeManager.networkChanged(true); }
      };
      observer.on('netAvailable', (net: connection.NetHandle) => {
        if (MacRuntimeManager.wifiNetId && net && net.netId !== MacRuntimeManager.wifiNetId) { lost(); }
        else { changed(); }
      });
      observer.on('netLost', lost);
      observer.on('netUnavailable', lost);
      observer.on('netCapabilitiesChange', (event: connection.NetCapabilityInfo) => {
        if (MacRuntimeManager.wifiNetId && event && (event.netHandle?.netId !== MacRuntimeManager.wifiNetId ||
          MacRuntimeManager.defaultBearer(event.netCap?.bearerTypes ?? []) !== 1)) { lost(); } else { changed(); }
      });
      observer.on('netConnectionPropertiesChange', (event: connection.NetConnectionPropertyInfo) => {
        if (MacRuntimeManager.wifiNetId && event && (event.netHandle?.netId !== MacRuntimeManager.wifiNetId ||
          MacRuntimeManager.stationUnit(event.connectionProperties?.interfaceName ?? '') !==
          AppStorage.get<number>('macHostWifiUnit'))) { lost(); } else { changed(); }
      });
      MacRuntimeManager.networkObserver = observer;
      observer.register((error) => {
        if (MacRuntimeManager.networkObserver !== observer) {
          if (!error) { MacRuntimeManager.unregisterNetwork(observer); }
        } else if (error) {
          MacRuntimeManager.networkObserver = undefined;
        }
      });
    } catch (_) {
      // Keep polling when the provider cannot register an observer.
      MacRuntimeManager.networkObserver = undefined;
    }
  }

  private static async refreshNetwork(): Promise<void> {
    const now = Date.now();
    if (MacRuntimeManager.pollTimer < 0 || MacRuntimeManager.networkTimer >= 0 ||
      (now < MacRuntimeManager.nextNetworkCheck && MacRuntimeManager.nextNetworkCheck - now <= 4000)) { return; }
    MacRuntimeManager.invalidateNetworkRequest();
    const epoch = MacRuntimeManager.networkEpoch;
    MacRuntimeManager.nextNetworkCheck = now + 4000;
    // A stalled provider cannot pin the last network or block the next poll.
    MacRuntimeManager.networkTimeout = setTimeout(() => {
      if (epoch !== MacRuntimeManager.networkEpoch) { return; }
      MacRuntimeManager.invalidateNetworkRequest();
      MacRuntimeManager.setNetwork('状态未知', 0);
    }, 3500);
    try {
      // A rejected property read used to publish {} even while the same
      // network was still validated. Sample the entire default once more,
      // under the original deadline. Never reuse addresses or validation.
      for (let attempt = 0; attempt < 2; attempt++) {
        try {
          if (await MacRuntimeManager.readDefaultNetwork(epoch, attempt === 1)) { return; }
        } catch (_) {
          if (epoch !== MacRuntimeManager.networkEpoch) { return; }
          if (attempt === 1) {
            MacRuntimeManager.setNetwork('状态未知', 0);
            return;
          }
        }
        if (epoch !== MacRuntimeManager.networkEpoch) { return; }
        AppStorage.setOrCreate('macHostWifiNetId', 0);
        MacHostDevices.clearLinkDetails();
      }
    } finally {
      if (epoch === MacRuntimeManager.networkEpoch) { MacRuntimeManager.invalidateNetworkRequest(); }
    }
  }

  private static async readDefaultNetwork(epoch: number, lastAttempt: boolean): Promise<boolean> {
    const net = await connection.getDefaultNet();
    if (epoch !== MacRuntimeManager.networkEpoch) { return true; }
    if (net.netId <= 0) {
      MacRuntimeManager.setNetwork('未连接', 0);
      return true;
    }
    const info = await connection.getNetCapabilities(net);
    if (epoch !== MacRuntimeManager.networkEpoch) { return true; }
    const bearer = MacRuntimeManager.defaultBearer(info.bearerTypes);
    const names = ['网络', 'Wi-Fi', '以太网', '移动网络', 'VPN', '蓝牙网络', '其他网络'];
    const portal = info.networkCap?.includes(connection.NetCap.NET_CAPABILITY_PORTAL) ?? false;
    const checking = info.networkCap?.includes(connection.NetCap.NET_CAPABILITY_CHECKING_CONNECTIVITY) ?? false;
    const validated = !checking && !portal &&
      (info.networkCap?.includes(connection.NetCap.NET_CAPABILITY_VALIDATED) ?? false);
    const status = portal ? '需登录' : (checking ? '验证中' : (validated ? '已联网' : '未验证'));
    let props: connection.ConnectionProperties | undefined = undefined;
    try { props = await connection.getConnectionProperties(net); } catch (_) {}
    if (epoch !== MacRuntimeManager.networkEpoch) { return true; }
    if (!props && !lastAttempt) { return false; }
    // Also catch a switch while running in poll-only mode.
    const current = await connection.getDefaultNet();
    if (epoch !== MacRuntimeManager.networkEpoch) { return true; }
    if (current.netId !== net.netId) {
      MacRuntimeManager.networkChanged(true);
      return true;
    }
    MacRuntimeManager.setNetwork(names[bearer] + ' · ' + status, bearer, props, validated, net.netId);
    return true;
  }

  static refreshAfterResume(): void {
    if (MacRuntimeManager.pollTimer < 0) { return; }
    // Cancel suspended queries and the debounce timer before sampling.
    if (MacRuntimeManager.networkTimer >= 0) {
      clearTimeout(MacRuntimeManager.networkTimer);
      MacRuntimeManager.networkTimer = -1;
    }
    MacRuntimeManager.nextNetworkCheck = 0;
    void MacRuntimeManager.refreshNetwork();
  }

  static initAppStorage(): void {
    AppStorage.setOrCreate('iHarmonyPanel', false);
    AppStorage.setOrCreate('iHarmonyMacOS', true);
    AppStorage.setOrCreate('macSessionOpen', false);
    AppStorage.setOrCreate('macSessionRunning', false);
    AppStorage.setOrCreate('macLastExitCode', 0);
    AppStorage.setOrCreate('macSessionMode', '');
    AppStorage.setOrCreate('macBootDismissed', false);
    AppStorage.setOrCreate('macBootStage', 0);
    AppStorage.setOrCreate('macBootDetail', '等待启动');
    AppStorage.setOrCreate('macBootSeconds', 0);
    AppStorage.setOrCreate('macBootUuid', '');
    AppStorage.setOrCreate('macGpuState', 'idle');
    AppStorage.setOrCreate('macGpuName', '');
    AppStorage.setOrCreate('macRssKiB', 0);
    AppStorage.setOrCreate('macRecentLogsJson', '[]');
    AppStorage.setOrCreate('macPanelFps', '—');
    AppStorage.setOrCreate('macNativePanel', false);
    AppStorage.setOrCreate('macPresentRate', '—');
    AppStorage.setOrCreate('macPanelFrameMs', '—');
    AppStorage.setOrCreate('macPanelRegionWrites', 0);
    AppStorage.setOrCreate('macHasFirstFrame', false);
    AppStorage.setOrCreate('macHudMode', 1);
    AppStorage.setOrCreate('macHudTransparency', 20);
  }

  static attachContext(context: common.UIAbilityContext): void {
    MacRuntimeManager.filesDir = desktopFiles(context);
    AppStorage.setOrCreate('macShareWifiName', MacPreferences.loadWifiSharing(context));
    MacRuntimeManager.watchWifi();
    MacRuntimeManager.ensurePolling();
  }

  private static watchWifi(): void {
    if (MacRuntimeManager.wifiStateHandler) { return; }
    try {
      const onState = (_state: number): void => {
        MacRuntimeManager.networkChanged(true);
        void MacHostDevices.refresh(true);
      };
      const onConn = (_state: number): void => {
        MacRuntimeManager.networkChanged(true);
        void MacHostDevices.refresh(true);
      };
      wifiManager.on('wifiStateChange', onState);
      wifiManager.on('wifiConnectionChange', onConn);
      MacRuntimeManager.wifiStateHandler = onState;
      MacRuntimeManager.wifiConnHandler = onConn;
    } catch (_) {
      // Devices without ConnectivityKit Wi-Fi events still sync via NetworkKit + polling.
    }
  }

  static ensurePolling(): void {
    if (MacRuntimeManager.pollTimer >= 0) { return; }
    MacRuntimeManager.pollTimer = setInterval(() => {
      MacRuntimeManager.pollNow();
    }, 1000);
    MacRuntimeManager.nextNetworkCheck = 0;
    AppStorage.setOrCreate('macHostBearer', 0);
    AppStorage.setOrCreate('macHostWifiUnit', 0);
    AppStorage.setOrCreate('macHostWifiNetId', 0);
    if (AppStorage.get<boolean>('macShareWifiName') === undefined) {
      AppStorage.setOrCreate('macShareWifiName', true);
    }
    MacRuntimeManager.watchNetwork();
    MacRuntimeManager.pollNow();
  }

  static stopPolling(): void {
    MacRuntimeManager.wifiNetId = 0;
    AppStorage.setOrCreate('macHostWifiNetId', 0);
    MacHostDevices.clearLinkDetails();
    if (MacRuntimeManager.wifiStateHandler) {
      try { wifiManager.off('wifiStateChange', MacRuntimeManager.wifiStateHandler); } catch (_) {}
      MacRuntimeManager.wifiStateHandler = undefined;
    }
    if (MacRuntimeManager.wifiConnHandler) {
      try { wifiManager.off('wifiConnectionChange', MacRuntimeManager.wifiConnHandler); } catch (_) {}
      MacRuntimeManager.wifiConnHandler = undefined;
    }
    if (MacRuntimeManager.pollTimer >= 0) {
      clearInterval(MacRuntimeManager.pollTimer);
      MacRuntimeManager.pollTimer = -1;
    }
    MacRuntimeManager.invalidateNetworkRequest();
    if (MacRuntimeManager.networkTimer >= 0) {
      clearTimeout(MacRuntimeManager.networkTimer);
      MacRuntimeManager.networkTimer = -1;
    }
    const observer = MacRuntimeManager.networkObserver;
    MacRuntimeManager.networkObserver = undefined;
    if (observer) { MacRuntimeManager.unregisterNetwork(observer); }
  }

  static pollNow(): SessionStatus {
    void MacRuntimeManager.refreshNetwork();
    void MacHostDevices.refresh();
    const status = MacRuntimeManager.readStatus();
    MacRuntimeManager.lastStatus = status;
    MacJournal.sample(status);
    AppStorage.setOrCreate('macSessionRunning', status.running);
    AppStorage.setOrCreate('macLastExitCode', status.lastExitCode);
    AppStorage.setOrCreate('macSessionMode', status.mode);
    AppStorage.setOrCreate('macBootStage', status.stageIndex);
    AppStorage.setOrCreate('macBootDetail', status.stageDetail);
    AppStorage.setOrCreate('macBootSeconds', status.elapsedSec);
    AppStorage.setOrCreate('macBootUuid', status.bootUuid);
    AppStorage.setOrCreate('macGpuState', status.gpuState);
    AppStorage.setOrCreate('macGpuName', status.gpuName);
    AppStorage.setOrCreate('macRssKiB', status.rssKiB);
    const now = Date.now();
    const elapsed = now - MacRuntimeManager.sampleTime;
    if (!status.running || !AppStorage.get<boolean>('macNativePanel') ||
      status.panelPresents < MacRuntimeManager.lastPresents || elapsed < 0) {
      MacRuntimeManager.sampleTime = 0;
      AppStorage.setOrCreate('macPresentRate', '—');
    } else if (MacRuntimeManager.sampleTime === 0 || elapsed >= 500) {
      if (MacRuntimeManager.sampleTime > 0) {
        const delta = status.panelPresents - MacRuntimeManager.lastPresents;
        AppStorage.setOrCreate('macPresentRate', (delta * 1000 / elapsed).toFixed(1));
      }
      MacRuntimeManager.sampleTime = now;
      MacRuntimeManager.lastPresents = status.panelPresents;
    }
    AppStorage.setOrCreate('macRecentLogsJson', JSON.stringify(status.recentLogs));
    return status;
  }

  static inspect(context: common.UIAbilityContext): EnvironmentStatus {
    try {
      const raw: string = inspectEnvironment(desktopFiles(context));
      const parsed = JSON.parse(raw) as Partial<EnvironmentStatus>;
      const fallback = emptyEnvironmentStatus();
      return {
        fullImportReady: parsed.fullImportReady ?? fallback.fullImportReady,
        minimalRootReady: parsed.minimalRootReady ?? fallback.minimalRootReady,
        nativeCacheReady: parsed.nativeCacheReady ?? fallback.nativeCacheReady,
        nativeImagesReady: parsed.nativeImagesReady ?? fallback.nativeImagesReady,
        localRestoreReady: parsed.localRestoreReady ?? fallback.localRestoreReady,
        activeVolume: parsed.activeVolume ?? fallback.activeVolume,
        originalInode: parsed.originalInode ?? fallback.originalInode,
        testInode: parsed.testInode ?? fallback.testInode,
        testProfileReady: parsed.testProfileReady ?? fallback.testProfileReady,
        noWirelessHardware: parsed.noWirelessHardware ?? fallback.noWirelessHardware,
        setupRamdisk: parsed.setupRamdisk ?? fallback.setupRamdisk,
        applePush: parsed.applePush ?? fallback.applePush,
        appServices: parsed.appServices ?? fallback.appServices,
        idlePageout: parsed.idlePageout ?? fallback.idlePageout,
        panelSmall: parsed.panelSmall ?? fallback.panelSmall,
        desktopBalanceAvailable: parsed.desktopBalanceAvailable ?? fallback.desktopBalanceAvailable,
        desktopBalance: parsed.desktopBalance ?? fallback.desktopBalance,
        desktopLocal: parsed.desktopLocal ?? fallback.desktopLocal,
        panelReadback: parsed.panelReadback ?? fallback.panelReadback,
        gpuState: parsed.gpuState ?? fallback.gpuState,
        sessionRunning: parsed.sessionRunning ?? fallback.sessionRunning,
        sessionPid: parsed.sessionPid ?? fallback.sessionPid,
        sessionMode: parsed.sessionMode ?? fallback.sessionMode,
        elapsedSec: parsed.elapsedSec ?? fallback.elapsedSec
      };
    } catch (_) {
      return emptyEnvironmentStatus();
    }
  }

  static readStatus(): SessionStatus {
    try {
      const raw: string = readSessionStatus(AppStorage.get<boolean>('macNativePanel') ?? false,
        AppStorage.get<number>('macBootReadbacks') ?? 0);
      const parsed = JSON.parse(raw) as Partial<SessionStatus>;
      if (typeof parsed.running !== 'boolean') { return MacRuntimeManager.lastStatus; }
      const fallback = emptySessionStatus();
      return {
        running: parsed.running ?? fallback.running,
        pid: parsed.pid ?? fallback.pid,
        lastExitCode: parsed.lastExitCode ?? fallback.lastExitCode,
        mode: parsed.mode ?? fallback.mode,
        gpuState: parsed.gpuState ?? fallback.gpuState,
        elapsedSec: parsed.elapsedSec ?? fallback.elapsedSec,
        stageIndex: parsed.stageIndex ?? fallback.stageIndex,
        stageDetail: parsed.stageDetail ?? fallback.stageDetail,
        bootUuid: parsed.bootUuid ?? fallback.bootUuid,
        rssKiB: parsed.rssKiB ?? fallback.rssKiB,
        panelPresents: parsed.panelPresents ?? fallback.panelPresents,
        gpuName: parsed.gpuName ?? fallback.gpuName,
        recentLogs: Array.isArray(parsed.recentLogs) ? parsed.recentLogs : []
      };
    } catch (_) {
      return MacRuntimeManager.lastStatus;
    }
  }

  static resolveDesktopMode(env: EnvironmentStatus, prefs: LaunchPreferences, volumeTarget: string): string {
    if (!env.fullImportReady) {
      return 'macos-desktop';
    }
    if (env.localRestoreReady) {
      return 'macos-native-full-desktop';
    }
    if (volumeTarget === 'setup' || !env.testProfileReady) {
      return 'macos-full-desktop';
    }
    if (prefs.nativePac && env.nativeCacheReady) {
      return prefs.uiTestProfile ? 'macos-native-ui-test' : 'macos-native-test-desktop';
    }
    return 'macos-test-desktop';
  }

  static async launchMode(context: common.UIAbilityContext, mode: string, openSessionView: boolean,
    compatibility: boolean = false): Promise<number> {
    if (TECH_PREVIEW && mode !== 'macos-native-full-desktop') { return -22; }
    MacJournal.event('launch requested');
    MacJournal.event('launch compatibility', [Number(compatibility)]);
    MacJournal.memory();
    // This is the framework's allocation hint in MB. It is independent
    // of hidebug's process limits and does not guarantee a package PSS.
    try {
      appManager.getAppMemorySize().then((mb: number) => {
        MacJournal.event('app manager memory MB', [mb]);
        MacJournal.flush();
      }).catch(() => {});
    } catch (_) {
      // Optional diagnostic on older runtimes.
    }
    MacJournal.flush();
    const showPanel = isPanelMode(mode);
    if (showPanel && mode.startsWith('macos-')) {
      void MacHostDevices.refresh(true);
      try { await MacPreferences.prepareShares(context); }
      catch (_) {
        hilog.error(0x1200, 'IHarmony', 'Failed to update shared folder grants');
        MacJournal.event('share grants failed');
        return -1;
      }
    }
    if (showPanel && mode.startsWith('macos-')) {
      // Snapshot before mounting the surface. Changing a next-boot preference
      // must not resize the active swapchain underneath the renderer.
      const small = compatibility || ((mode === 'macos-native-ui-test' || mode === 'macos-native-full-desktop') &&
        MacRuntimeManager.inspect(context).panelSmall);
      AppStorage.setOrCreate('macSurfacePixels', small ? 1536 : 1920);
    }
    AppStorage.setOrCreate('iHarmonyPanel', showPanel);
    AppStorage.setOrCreate('iHarmonyMacOS', mode.startsWith('macos-'));
    if (showPanel) {
      AppStorage.setOrCreate('macBootDismissed', false);
      AppStorage.setOrCreate('macHasFirstFrame', false);
      AppStorage.setOrCreate('macBootReadbacks', 0);
      AppStorage.setOrCreate('macBootStage', 0);
      AppStorage.setOrCreate('macBootDetail', '正在启动 macOS…');
      AppStorage.setOrCreate('macBootSeconds', 0);
    }
    let chip: string = '';
    try { chip = deviceInfo.chipType ?? ''; } catch (_) {}
    const status: number = start(desktopFiles(context), mode, context.resourceDir, chip, compatibility);
    if (status === 0 && showPanel) {
      // A late APP_KILLED notification must not reappear after this session.
      AppStorage.setOrCreate('macPreviousOom', 'consumed');
    }
    MacJournal.event('launch status', [status]);
    hilog.info(0x1200, 'IHarmony', 'MacRuntimeManager launch mode=%{public}s status=%{public}d', mode, status);
    if (status === 0 && showPanel && openSessionView) {
      // Refresh before mounting so a retry cannot flash the previous exit status.
      MacRuntimeManager.pollNow();
      AppStorage.setOrCreate('macSessionOpen', true);
    }
    MacRuntimeManager.ensurePolling();
    return status;
  }

  static openExistingSession(): void {
    AppStorage.setOrCreate('iHarmonyPanel', true);
    AppStorage.setOrCreate('macSessionOpen', true);
  }

  static returnToLauncher(): void {
    AppStorage.setOrCreate('macSessionOpen', false);
  }

  static stop(): number {
    const code: number = stopSession();
    MacJournal.event('stop status', [code]);
    AppStorage.setOrCreate('macHasFirstFrame', false);
    MacRuntimeManager.pollNow();
    return code;
  }

  static switchDataVolume(context: common.UIAbilityContext, target: string): number {
    return selectDataVolume(desktopFiles(context), target);
  }

  static toggleFlag(context: common.UIAbilityContext, name: string, enabled: boolean): number {
    return setConfigFlag(desktopFiles(context), name, enabled);
  }

  static async scanStorage(context: common.UIAbilityContext): Promise<StorageReport> {
    const raw = await taskpool.execute(scanStorageTree, desktopFiles(context)) as string;
    const report = JSON.parse(raw) as StorageReport;
    if (!report || !Array.isArray(report.categories) || report.categories.length === 0) {
      throw new Error('无法读取存储统计');
    }
    return report;
  }

  static cleanup(context: common.UIAbilityContext): CleanupResult {
    try {
      const raw: string = cleanStorage(desktopFiles(context));
      return JSON.parse(raw) as CleanupResult;
    } catch (_) {
      return { ok: false, removedFiles: 0, freedBytes: 0, message: '清理接口调用失败' };
    }
  }

  static startImport(context: common.UIAbilityContext, fd: number, fileName: string,
    password: string, automatic: boolean): number {
    const code = prepareRestoreFd(desktopFiles(context), fd, fileName, context.resourceDir, password, automatic);
    MacJournal.event('import status', [code]);
    return code;
  }

  static installApplication(context: common.UIAbilityContext, fd: number): number {
    return installApplicationFd(desktopFiles(context), fd, context.resourceDir);
  }

  static importStatus(): ImportStatus {
    try {
      const raw: string = readImportStatus();
      const parsed = JSON.parse(raw) as Partial<ImportStatus>;
      const fallback = emptyImportStatus();
      return {
        active: parsed.active ?? fallback.active,
        done: parsed.done ?? fallback.done,
        failed: parsed.failed ?? fallback.failed,
        fileName: parsed.fileName ?? fallback.fileName,
        detectedKind: parsed.detectedKind ?? fallback.detectedKind,
        stage: parsed.stage ?? fallback.stage,
        savedPath: parsed.savedPath ?? fallback.savedPath,
        error: parsed.error ?? fallback.error,
        bytesCopied: parsed.bytesCopied ?? fallback.bytesCopied,
        bytesTotal: parsed.bytesTotal ?? fallback.bytesTotal
      };
    } catch (_) {
      return emptyImportStatus();
    }
  }

  static abortImport(): void {
    cancelImport();
  }
}
