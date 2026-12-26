import { socket } from '@kit.NetworkKit';

const FRAME = 0x42464449;
const BGRA_FRAME = 0x47424449; // IDBG. IDRW packets inherit the baseline format.
const POWER = 0x57504449;
const TOUCH = 0x43544449;
const HEADER = 16;
const ROWS = 0x57524449;
const NATIVE = 0x57484449;
const MAX_SIDE = 4096;

// Harmony InputKit key codes -> USB HID Keyboard/Keypad usages.
// Forward physical keys, leaving the keyboard layout and repeat to macOS.
export function keyboardUsage(code: number): number {
  if (code >= 2017 && code <= 2042) { return 4 + code - 2017; } // A-Z
  if (code >= 2001 && code <= 2009) { return 30 + code - 2001; } // 1-9
  if (code >= 2090 && code <= 2101) { return 58 + code - 2090; } // F1-F12
  if (code >= 2104 && code <= 2112) { return 89 + code - 2104; }
  switch (code) {
    case 2102: return 83;
    case 2118: return 133;
    case 2103: return 98; // numpad 0
    case 2113: return 84;
    case 2114: return 85;
    case 2115: return 86;
    case 2116: return 87;
    case 2117: return 99;
    case 2119: return 88;
    case 2120: return 103;
    case 2000: return 39;
    case 2012: return 82;
    case 2013: return 81;
    case 2014: return 80;
    case 2015: return 79;
    case 2043: return 54;
    case 2044: return 55;
    case 2045: return 226;
    case 2046: return 230;
    case 2047: return 225;
    case 2048: return 229;
    case 2049: return 43;
    case 2050: return 44;
    case 2054: return 40;
    case 2055: return 42;
    case 2056: return 53;
    case 2057: return 45;
    case 2058: return 46;
    case 2059: return 47;
    case 2060: return 48;
    case 2061: return 49;
    case 2062: return 51;
    case 2063: return 52;
    case 2064: return 56;
    case 2068: return 75;
    case 2069: return 78;
    case 2070: return 41;
    case 2071: return 76;
    case 2072: return 224;
    case 2073: return 228;
    case 2074: return 57;
    case 2076: return 227;
    case 2077: return 231;
    case 2081: return 74;
    case 2082: return 77;
    case 2083: return 73;
    default: return 0;
  }
}

export class PanelFrame {
  readonly width: number;
  readonly height: number;
  readonly sequence: number;
  readonly pixels: ArrayBuffer;
  top: number;
  bottom: number;

  readonly bgra: boolean;

  constructor(width: number, height: number, sequence: number, pixels: ArrayBuffer, top: number, count: number,
    bgra: boolean = false) {
    this.bgra = bgra;
    this.top = top;
    this.bottom = top + count;
    this.width = width;
    this.height = height;
    this.sequence = sequence;
    this.pixels = pixels;
  }

  // A dropped frame and the last front buffer both have rows that may
  // still be missing from the next back buffer.
  include(older: PanelFrame): void {
    if (this.width !== older.width || this.height !== older.height || this.bgra !== older.bgra) {
      this.top = 0;
      this.bottom = this.height;
    } else {
      this.top = Math.min(this.top, older.top);
      this.bottom = Math.max(this.bottom, older.bottom);
    }
  }
}

export class PanelConnection {
  private connection?: socket.TCPSocket;
  private retry: number = -1;
  private active: boolean = false;
  private ready: boolean = false;
  private pressed: Set<number> = new Set<number>();
  private header: Uint8Array = new Uint8Array(HEADER);
  private offset: number = 0;
  private pixels?: ArrayBuffer;
  private baseline?: ArrayBuffer;
  private released: boolean = false;
  private bgra: boolean = false;
  private rowStart: number = 0;
  private rowBytes: number = 0;
  private width: number = 0;
  private height: number = 0;
  private sequence: number = 0;
  private sends: Promise<void> = Promise.resolve();

  private readonly onFrame: (frame: PanelFrame) => void;
  private readonly onPower: (on: boolean, refreshHz?: number) => void;

  private readonly onNative?: () => void;

  constructor(onFrame: (frame: PanelFrame) => void, onPower: (on: boolean, refreshHz?: number) => void,
    onNative?: () => void) {
    this.onNative = onNative;
    this.onFrame = onFrame;
    this.onPower = onPower;
  }

  start(): void {
    if (this.active) { return; }
    this.active = true;
    void this.connect();
  }

  stop(): void {
    this.active = false;
    clearTimeout(this.retry);
    if (this.connection) { this.disconnect(this.connection); }
  }

  private async connect(): Promise<void> {
    if (!this.active) { return; }
    const connection = socket.constructTCPSocketInstance();
    this.connection = connection;
    connection.on('message', (event: socket.SocketMessageInfo) => {
      if (this.connection === connection && !this.receive(event.message)) {
        this.disconnect(connection);
      }
    });
    connection.on('close', () => { this.disconnect(connection); });
    connection.on('error', () => { this.disconnect(connection); });
    try {
      await connection.bind({ address: '127.0.0.1', port: 0, family: 1 });
      if (this.connection !== connection) { return; }
      await connection.connect({ address: { address: '127.0.0.1', port: 27042, family: 1 }, timeout: 1500 });
      if (this.connection === connection) {
        this.ready = true;
        // Mode 2 requests native window notices and normal BGRA fallback.
        if (AppStorage.get<boolean>('iHarmonyMacOS')) {
          this.sendPosition(0x504e4449, this.onNative ? 2 : 0, BGRA_FRAME, 0, 0);
        }
      }
    } catch (_) {
      this.disconnect(connection);
    }
  }

  private disconnect(connection: socket.TCPSocket): void {
    if (this.connection !== connection) { return; }
    this.connection = undefined;
    this.ready = false;
    this.pressed.clear();
    this.offset = 0;
    this.pixels = undefined;
    this.baseline = undefined;
    this.released = false;
    this.rowStart = this.rowBytes = 0;
    this.sends = Promise.resolve();
    connection.off('message');
    connection.off('close');
    connection.off('error');
    void connection.close().catch(() => {});
    if (this.active) { this.retry = setTimeout(() => { void this.connect(); }, 750); }
  }

  // A baseline is reusable only once its PixelMap write has completed.
  // This also covers concurrent reads while a newer packet is fragmented.
  releaseFrame(frame: PanelFrame): void {
    if (this.baseline === frame.pixels) { this.released = true; }
  }

  // The panel protocol has 16-byte headers followed by RGBA or BGRA payloads.
  private receive(message: ArrayBuffer): boolean {
    const chunk = new Uint8Array(message);
    let pos = 0;
    while (pos < chunk.length) {
      const pixels = this.pixels;
      const target = pixels ? new Uint8Array(pixels, this.rowStart, this.rowBytes) : this.header;
      const count = Math.min(chunk.length - pos, target.length - this.offset);
      target.set(chunk.subarray(pos, pos + count), this.offset);
      pos += count;
      this.offset += count;
      if (this.offset !== target.length) { continue; }
      this.offset = 0;
      if (pixels) {
        this.pixels = undefined;
        this.baseline = pixels;
        this.released = false;
        const stride = this.width * 4;
        this.onFrame(new PanelFrame(this.width, this.height, this.sequence, pixels,
          this.rowStart / stride, this.rowBytes / stride, this.bgra));
        continue;
      }
      const header = new DataView(target.buffer);
      const magic = header.getUint32(0, true);
      if (magic === NATIVE) {
        if (!this.onNative) { return false; }
        this.baseline = undefined;
        this.released = false;
        this.onNative();
        continue;
      }
      if (magic === POWER) {
        this.onPower(header.getUint32(4, true) !== 0, header.getUint32(8, true));
        continue;
      }
      if (magic === ROWS) {
        const base = this.baseline;
        const top = header.getUint32(4, true);
        const count = header.getUint32(8, true);
        if (!base || !count || top + count > this.height) { return false; }
        this.sequence = header.getUint32(12, true);
        this.rowStart = top * this.width * 4;
        this.rowBytes = count * this.width * 4;
        // Keep pending and in-flight frames immutable. Otherwise update the
        // previous image in place instead of copying 9.4 MiB per row packet.
        this.pixels = this.released ? base : base.slice(0);
        continue;
      }
      this.width = header.getUint32(4, true);
      this.height = header.getUint32(8, true);
      this.sequence = header.getUint32(12, true);
      this.bgra = magic === BGRA_FRAME;
      if ((!this.bgra && magic !== FRAME) || this.width === 0 || this.width > MAX_SIDE ||
        this.height === 0 || this.height > MAX_SIDE) { return false; }
      this.rowStart = 0;
      this.rowBytes = this.width * this.height * 4;
      this.pixels = new ArrayBuffer(this.rowBytes);
    }
    return true;
  }

  isReady(): boolean {
    return this.ready;
  }

  touch(phase: number, x: number, y: number, finger: number): void {
    this.sendPosition(TOUCH, finger, phase, x, y);
  }

  pointer(buttons: number, x: number, y: number): void {
    this.sendPosition(0x504d4449, buttons, 0, x, y);
  }

  // The second IDMP word was reserved. Two signed Q8.8 deltas keep
  // fractional wheel motion, leaving older pointer readers compatible.
  wheel(buttons: number, x: number, y: number, dx: number, dy: number): void {
    if (!Number.isFinite(dx) || !Number.isFinite(dy)) { return; }
    const h = Math.round(Math.max(-8, Math.min(8, dx / 15)) * 256);
    const v = Math.round(Math.max(-8, Math.min(8, dy / 15)) * 256);
    if (h || v) { this.sendPosition(0x504d4449, buttons, (h & 0xffff) | (v << 16), x, y); }
  }

  key(code: number, down: boolean): boolean {
    const usage = keyboardUsage(code);
    return this.keyUsage(usage, down);
  }

  keyUsage(usage: number, down: boolean): boolean {
    if (!usage || !this.ready) { return false; }
    if (this.pressed.has(usage) === down) { return true; }
    if (down) { this.pressed.add(usage); } else { this.pressed.delete(usage); }
    this.sendKey(usage, down);
    return true;
  }

  // Control + arrows moves between macOS Spaces, including full-screen
  // windows. Do not mix a swipe with a held physical key or a sticky modifier.
  switchWindow(mode: number, next: boolean): boolean {
    if (!this.ready || this.pressed.size !== 0) { return false; }
    if (mode === 1) { return this.tapCombo([224, next ? 79 : 80]); }
    if (mode !== 2 && mode !== 3) { return false; }
    const key = mode === 2 ? 43 : 53; // Tab or grave
    return this.tapCombo(next ? [227, key] : [227, 225, key]);
  }

  tapCombo(usages: number[]): boolean {
    if (!this.ready || usages.length === 0) { return false; }
    const newlyPressed: number[] = [];
    for (let i = 0; i < usages.length; ++i) {
      const usage = usages[i];
      if (usage && !this.pressed.has(usage)) {
        this.pressed.add(usage);
        this.sendKey(usage, true);
        newlyPressed.push(usage);
      }
    }
    for (let i = newlyPressed.length - 1; i >= 0; --i) {
      const usage = newlyPressed[i];
      this.pressed.delete(usage);
      this.sendKey(usage, false);
    }
    return true;
  }

  // The sleeping guest wakes on a keyboard event. Only IDPW from the guest
  // can turn the display back on. Never reveal a cached frame here.
  wakeDisplay(): boolean {
    return this.tapCombo([0x50]); // HID left arrow
  }

  releaseKeys(): void {
    this.pressed.forEach((usage: number) => { this.sendKey(usage, false); });
    this.pressed.clear();
  }

  releaseAll(lastX: number = 0.5, lastY: number = 0.5): void {
    this.releaseKeys();
    if (this.ready) {
      this.pointer(0, lastX, lastY);
    }
  }

  commitText(value: string): boolean {
    if (!this.connection || !this.ready || !value.length || value.length > 4096) { return false; }
    const message = new ArrayBuffer(20 + value.length * 2);
    const data = new DataView(message);
    data.setUint32(0, 0x54584449, true);
    data.setUint32(4, value.length * 2, true);
    for (let i = 0; i < value.length; i++) {
      data.setUint16(20 + i * 2, value.charCodeAt(i), true);
    }
    this.sendPacket(message);
    return true;
  }

  private sendKey(usage: number, down: boolean): void {
    const message = new ArrayBuffer(20);
    const packet = new DataView(message);
    packet.setUint32(0, 0x594b4449, true); // IDKY
    packet.setUint32(4, 7, true);
    packet.setUint32(8, usage, true);
    packet.setUint32(12, down ? 1 : 0, true);
    this.sendPacket(message);
  }

  private sendPosition(magic: number, first: number, second: number, x: number, y: number): void {
    const connection = this.connection;
    if (!connection || !this.ready) { return; }
    const message = new ArrayBuffer(20);
    const packet = new DataView(message);
    packet.setUint32(0, magic, true);
    packet.setUint32(4, first, true);
    packet.setUint32(8, second, true);
    packet.setFloat32(12, Math.max(0, Math.min(x, 1)), true);
    packet.setFloat32(16, Math.max(0, Math.min(y, 1)), true);
    this.sendPacket(message);
  }

  private sendPacket(message: ArrayBuffer): void {
    const connection = this.connection;
    if (!connection || !this.ready) { return; }
    this.sends = this.sends.then(async () => {
      if (this.connection === connection) { await connection.send({ data: message }); }
    }).catch(() => { this.disconnect(connection); });
  }
}
