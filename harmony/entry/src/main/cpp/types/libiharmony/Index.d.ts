export function setPanelSurface(surfaceId: string): boolean;
export function reportMemoryLevel(level: number): boolean;
export function reportHostDevices(percent: number, power: number, wifi: number, bluetooth: number,
  bearer: number, audio: number, wifiUnit: number, rssi?: number, frequency?: number, name?: string,
  linkSpeed?: number, security?: number, bssid?: string): boolean;
export function start(filesDir: string, mode: string, resourceDir?: string, chipType?: string, compatibility?: boolean): number;
export function stopSession(): number;
export function inspectEnvironment(filesDir: string): string;
export function selectDataVolume(filesDir: string, target: string): number;
// The preview's 'idle-pageout' preference is reported as idlePageout by
// inspectEnvironment. The imported desktop evaluates it at the next start.
export function setConfigFlag(filesDir: string, name: string, enabled: boolean): number;
export function readSessionStatus(direct: boolean, readbacks: number): string;
export function takeDiagnosticLog(): string;
export function checkGraphics(): string;
export function readStorageUsage(filesDir: string): string;
export function cleanStorage(filesDir: string): string;
export function prepareRestoreFd(filesDir: string, fd: number, fileName: string, resourceDir: string,
  password: string, automatic: boolean): number;
export function readImportStatus(): string;
export function installApplicationFd(filesDir: string, fd: number, resourceDir: string): number;
export function cancelImport(): number;
