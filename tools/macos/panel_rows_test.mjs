// Exercise the integrated ArkTS decoder using Node 24+.
import { readFileSync } from 'node:fs'
import { stripTypeScriptTypes } from 'node:module'
import assert from 'node:assert/strict'

const ui = new URL('../../harmony/entry/src/main/', import.meta.url)
const staged = ui
const path = new URL('ets/pages/PanelConnection.ets', ui)
assert.match(readFileSync(new URL('ets/runtime/MacStorage.ets', ui), 'utf8'), /TECH_PREVIEW: boolean = true/)
{
  const launcher = readFileSync(new URL('ets/components/MacLauncher.ets', ui), 'utf8')
  const source = launcher.slice(launcher.indexOf('function launcherSubtitle('), launcher.indexOf('@Component'))
  const subtitle = new Function('TECH_PREVIEW', 'bundleManager', stripTypeScriptTypes(source) + 'return launcherSubtitle()')
  const manager = { BundleFlag: { GET_BUNDLE_INFO_DEFAULT: 0 }, getBundleInfoForSelfSync: () => ({ versionName: '2.3.4' }) }
  assert.equal(subtitle(true, manager), '鸿蒙桌面 · 2.3.4')
  assert.equal(subtitle(false, manager), '桌面兼容环境')
  manager.getBundleInfoForSelfSync = () => { throw new Error('bundle unavailable') }
  assert.equal(subtitle(true, manager), '鸿蒙桌面')
}
// Import progress must outlive the image page. Exercise the launcher's real
// timer and completion logic with a fake native status and no window calls.
{
  const launcher = readFileSync(new URL('ets/components/MacLauncher.ets', staged), 'utf8')
  const methods = launcher.slice(launcher.indexOf('  private startImportPolling('),
    launcher.indexOf('  private onSessionChanged('))
  const progress = []
  let tick, refreshes = 0, status = { active: true, stage: 'verify' }
  const factory = new Function('MacRuntimeManager', 'setInterval', 'clearInterval',
    'return new ' + stripTypeScriptTypes('class ImportProgress {\n' + methods + '\n}'))
  const app = factory({ importStatus: () => status }, fn => {
    assert.equal(tick, undefined)
    tick = fn
    return 0
  }, id => { assert.equal(id, 0); tick = undefined })
  Object.assign(app, { importTimer: -1, keepAwake: active => progress.push(active),
    refreshEnvironment: () => ++refreshes })
  app.pollImport()
  app.page = 0
  status = { active: true, stage: 'system' }
  tick()
  assert.equal(app.importState.stage, 'system')
  status = { active: false, done: true }
  tick()
  assert.equal(tick, undefined)
  assert.equal(refreshes, 1)
  status = { active: true }
  app.pollImport()
  status = { active: false, failed: true }
  tick()
  assert.equal(tick, undefined)
  assert.equal(refreshes, 1)
  assert.deepEqual(progress, [true, false, true, false])
  console.log('Import progress, completion and failed import timer cleanup passed')
}
{
  const page = readFileSync(new URL('ets/components/ImageVolumeManager.ets', staged), 'utf8')
  const method = page.slice(page.indexOf('  private async pickAndImportArchive('),
    page.indexOf('  private switchVolume('))
  const calls = []
  const picker = {
    DocumentSelectOptions: class {},
    DocumentViewPicker: class {
      async select(options) {
        calls.push(options.fileSuffixFilters[0].split('|')[1])
        return ['file:///test']
      }
    }
  }
  const io = { OpenMode: { READ_ONLY: 1 }, openSync: () => ({ fd: 23 }), closeSync: f => calls.push(f.fd) }
  const api = {
    installApplication(...args) { calls.push(args); return 0 },
    startImport(...args) { calls.push(args); return -16 }
  }
  const create = new Function('picker', 'fileIo', 'MacRuntimeManager',
    'return new ' + stripTypeScriptTypes('class Pick {\n' + method + '\n}'))
  const view = Object.assign(create(picker, io, api), {
    env: {}, context: () => 11, readyToImport: () => true, importState: {}, password: 'example',
    automatic: true, onNotice: (_, error) => calls.push(error), onImportStarted: () => calls.push('started')
  })
  await view.pickAndImportArchive(true)
  assert.deepEqual(calls, [])
  await view.pickAndImportArchive()
  assert.deepEqual(calls.splice(0), ['.ipsw', [11, 23, 'test', 'example', true], true, 23])
  view.env.fullImportReady = true
  await view.pickAndImportArchive()
  view.env.sessionRunning = true
  await view.pickAndImportArchive(true)
  view.env.sessionRunning = false
  view.importState.active = true
  await view.pickAndImportArchive(true)
  assert.deepEqual(calls, [])
  view.importState.active = false
  await view.pickAndImportArchive(true)
  assert.deepEqual(calls, ['.dmg', [11, 23], false, 'started', 23])
  assert.equal(view.choosing, false)
  console.log('IPSW and DMG picker routing, session exclusion and descriptor lifetime passed')
}
const source = readFileSync(path, 'utf8').replace(/^import .*@kit.NetworkKit.*$/m, '')
const js = stripTypeScriptTypes(source)
const { PanelConnection } = await import('data:text/javascript;base64,' + Buffer.from(js).toString('base64'))
const header = (tag, a, b, c) => {
  const data = Buffer.alloc(16)
  data.write(tag)
  data.writeUInt32LE(a, 4)
  data.writeUInt32LE(b, 8)
  data.writeUInt32LE(c, 12)
  return data
}
const stream = Buffer.concat([
  header('IDFB', 3, 4, 1), Buffer.alloc(48, 1),
  header('IDRW', 1, 2, 5), Buffer.alloc(24, 2),
  header('IDPW', 0, 60, 0),
  header('IDPW', 1, 60, 0),
  header('IDRW', 3, 1, 6), Buffer.alloc(12, 3),
  header('IDFB', 1, 1, 9), Buffer.alloc(4, 4)
])
for (let size = 1; size <= stream.length; ++size) {
  const frames = []
  const power = []
  const decoder = new PanelConnection(f => frames.push(f), on => power.push(on))
  for (let offset = 0; offset < stream.length; offset += size) {
    assert(decoder.receive(Uint8Array.from(stream.subarray(offset, offset + size)).buffer))
  }
  assert.deepEqual(power, [false, true])
  assert.deepEqual(frames.map(f => f.sequence), [1, 5, 6, 9])
  assert.deepEqual(frames.map(f => [f.top, f.bottom]), [[0, 4], [1, 3], [3, 4], [0, 1]])
  frames[2].include(frames[1])
  assert.deepEqual([frames[2].top, frames[2].bottom], [1, 4])
  frames[3].include(frames[2])
  assert.deepEqual([frames[3].top, frames[3].bottom], [0, 1])
  const rows = [[1, 1, 1, 1], [1, 2, 2, 1], [1, 2, 2, 3], [4]]
  frames.forEach((f, i) => {
    assert.equal(f.height, rows[i].length)
    assert.deepEqual(Buffer.from(f.pixels), Buffer.concat(rows[i].map(n => Buffer.alloc(f.width * 4, n))))
  })
  assert.equal(decoder.receive(header('IDRW', 0, 2, 10).buffer), false)
}
const empty = new PanelConnection(() => assert.fail(), () => assert.fail())
assert.equal(empty.receive(header('IDRW', 0, 1, 1).buffer), false)
console.log('Panel frames passed for all', stream.length, 'chunk sizes, including resize and invalid updates')

// A native presentation invalidates the previous CPU baseline, including
// when its asynchronous PixelMap write finishes after the switch.
const native = header('IDHW', 0, 0, 0)
assert.equal(empty.receive(native.buffer), false)
const toNative = Buffer.concat([header('IDBG', 1, 2, 1), Buffer.alloc(8, 1), native])
const restore = Buffer.concat([header('IDBG', 1, 2, 3), Buffer.alloc(8, 3),
  header('IDRW', 1, 1, 4), Buffer.alloc(4, 4)])
const mixed = Buffer.concat([toNative, restore])
for (let size = 1; size <= mixed.length; ++size) {
  const frames = []
  const order = []
  const panel = new PanelConnection(f => { frames.push(f); order.push(f.sequence) },
    () => assert.fail(), () => { order.push('native'); panel.releaseFrame(frames[0]) })
  for (let pos = 0; pos < mixed.length; pos += size) {
    assert(panel.receive(Uint8Array.from(mixed.subarray(pos, pos + size)).buffer))
  }
  assert.deepEqual(order, [1, 'native', 3, 4])
  assert.deepEqual([...new Uint8Array(frames[2].pixels)], [3, 3, 3, 3, 4, 4, 4, 4])
}
const stale = new PanelConnection(() => {}, () => assert.fail(), () => {})
assert(stale.receive(Uint8Array.from(toNative).buffer))
assert.equal(stale.receive(header('IDRW', 0, 1, 2).buffer), false)
console.log('Vulkan handoff, baseline reset and full-frame recovery passed')

const packets = []
const input = new PanelConnection(() => assert.fail(), () => assert.fail())
assert.equal(input.key(2017, true), false)
assert.equal(input.wakeDisplay(), false)
input.connection = { async send({ data }) { packets.push([...new Uint32Array(data)]) } }
input.ready = true
assert.equal(input.wakeDisplay(), true)
await input.sends
assert.deepEqual(packets.splice(0), [[0x594b4449, 7, 80, 1, 0], [0x594b4449, 7, 80, 0, 0]])
assert.equal(input.key(-1, true), false)
assert.equal(input.key(2076, true), true) // Command
input.key(2017, true) // A
input.key(2017, true) // auto-repeat belongs to the guest
input.key(2017, false)
input.releaseKeys()
input.key(2076, false)
input.key(2014, true) // left arrow
input.releaseKeys()
await input.sends
assert.deepEqual(packets, [[227, 1], [4, 1], [4, 0], [227, 0], [80, 1], [80, 0]]
  .map(([usage, down]) => [0x594b4449, 7, usage, down, 0]))
packets.length = 0
assert.equal(input.tapCombo([227, 44]), true) // Cmd+Space
assert.equal(input.keyUsage(225, true), true) // Shift lock
input.releaseAll(0.25, 0.75)
await input.sends
assert.deepEqual(packets.slice(0, 5), [[227, 1], [44, 1], [44, 0], [227, 0], [225, 1]]
  .map(([usage, down]) => [0x594b4449, 7, usage, down, 0]))
assert.deepEqual(packets[5], [0x594b4449, 7, 225, 0, 0])
assert.equal(packets[6][0], 0x504d4449) // IDMP release pointer
assert.equal(packets[6][1], 0)
console.log('Panel keyboard passed modifier, repeat, combo, releaseAll, focus loss and arrow cases')
packets.length = 0
input.wheel(0, 0.5, 0.25, 30, -45)
input.wheel(1, 0.5, 0.25, -7.5, 0)
input.wheel(0, 0.5, 0.25, NaN, 1)
input.wheel(0, 0.5, 0.25, 0, 0)
input.wheel(0, 0.5, 0.25, -1e6, 1e6)
await input.sends
assert.deepEqual(packets, [
  [0x504d4449, 0, 0xfd000200, 0x3f000000, 0x3e800000],
  [0x504d4449, 1, 0x0000ff80, 0x3f000000, 0x3e800000],
  [0x504d4449, 0, 0x0800f800, 0x3f000000, 0x3e800000]
])
console.log('Panel wheel passed signed axes, fractional deltas, clamping and invalid samples')
const textPackets = []
input.connection = { async send({data}) { textPackets.push(Buffer.from(data)) } }
assert.equal(input.commitText(''), false)
assert.equal(input.commitText('字'.repeat(4097)), false)
assert.equal(input.commitText('外接键盘 A🙂'), true)
input.key(2119, true)
input.key(2119, false)
await input.sends
assert.equal(textPackets[0].toString('ascii', 0, 4), 'IDXT')
assert.equal(textPackets[0].readUInt32LE(4), textPackets[0].length - 20)
assert.equal(textPackets[0].toString('utf16le', 20), '外接键盘 A🙂')
assert.equal(textPackets[1].readUInt32LE(8), 88)
assert.equal(textPackets[2].readUInt32LE(12), 0)

// Exercise the real two-buffer update, including a skipped intermediate frame.
const view = readFileSync(new URL('../components/MacSessionView.ets', path), 'utf8')
assert.match(view, /!this\.nativePanel && !this\.pixels/, 'direct Vulkan input must work without a PixelMap')
// The boot counter must only see a PixelMap accepted by the current view.
const present = view.slice(view.indexOf('  private async present('), view.indexOf('\n  }', view.indexOf('  private async present(')) + 4)
const samples = new Map()
const Presenter = new Function('AppStorage', 'hilog',
  'return ' + stripTypeScriptTypes('class Presenter {\n' + present + '\n}'))(
  { get: key => samples.get(key), setOrCreate: (key, value) => samples.set(key, value) },
  { info() {}, warn() {} })
const surface = Object.assign(new Presenter(), {
  visible: true, active: true, bootStage: 3, panelGeneration: 1, panel: { releaseFrame() {} }
})
for (const [action, count] of [['fail', 0], ['stale', 0], ['ready', 1], ['desktop', 1]]) {
  surface.pending = { width: 3, height: 2 }
  if (action === 'desktop') surface.bootStage = 4
  surface.decode = async () => {
    if (action === 'fail') throw Error('decode failed')
    if (action === 'stale') ++surface.panelGeneration
    return { release() {} }
  }
  await surface.present()
  assert.equal(samples.get('macBootReadbacks') ?? 0, count, action)
}
const method = view.slice(view.indexOf('  private async decode('), view.indexOf('  private async present('))
const mockImage = {
  PixelMapFormat: { RGBA_8888: 0, BGRA_8888: 4 },
  async createPixelMap(buffer, options) {
    const rgba = (bytes, bgra) => {
      const out = Buffer.from(bytes)
      if (bgra) for (let i = 0; i < out.length; i += 4) {
        const r = out[i + 2]
        out[i + 2] = out[i]
        out[i] = r
      }
      return out
    }
    return {
      data: rgba(new Uint8Array(buffer), options.srcPixelFormat === 4),
      async writePixels({ pixels, offset, stride, region }) {
        assert.equal(offset, region.y * stride)
        const bytes = stride * region.size.height
        this.data.set(rgba(new Uint8Array(pixels, offset, bytes), true), offset)
      },
      release() {}
    }
  }
}
const Decoder = new Function('image', 'return ' + stripTypeScriptTypes('class Decoder {\n' + method + '\n}'))(mockImage)
const screen = new Decoder()
screen.macos = true
screen.partial = 0
let displayed
const frames = []
const panel = new PanelConnection(frame => frames.push(frame), () => assert.fail())
for (const [seq, row] of [-1, 1, 3, 2, 4, 6, 18, 17, 16].entries()) {
  const full = row < 0
  const data = Buffer.concat([header(full ? 'IDBG' : 'IDRW', full ? 3 : row, full ? 20 : 1, seq),
    Buffer.alloc(full ? 240 : 12, Buffer.from([202, 88, seq + 1, 255]))])
  assert(panel.receive(Uint8Array.from(data).buffer))
  if (seq === 3) continue
  const frame = frames[seq]
  if (seq === 4) frame.include(frames[3])
  const next = await screen.decode(frame)
  assert.notEqual(next, displayed)
  assert(frame.bgra)
  const expected = Buffer.from(new Uint8Array(frame.pixels))
  for (let i = 0; i < expected.length; i += 4) {
    expected[i] = expected[i + 2]
    expected[i + 2] = 202
  }
  assert.deepEqual(next.data, expected)
  screen.spare = displayed
  displayed = next
  screen.frontWidth = frame.width
  screen.frontHeight = frame.height
  screen.lastTop = frame.top
  screen.lastBottom = frame.bottom
}
assert.equal(screen.partial, 5)
const legacy = Buffer.concat([header('IDFB', 3, 20, 10), Buffer.alloc(240, Buffer.from([7, 88, 202, 255]))])
assert(panel.receive(Uint8Array.from(legacy).buffer))
const oldFrame = frames.at(-1)
assert.equal(oldFrame.bgra, false)
assert.deepEqual((await screen.decode(oldFrame)).data, legacy.subarray(16))
console.log('Alternating PixelMaps matched every full reference frame, including gaps and full fallback')

// Keep the first image leased while a delta arrives, then return buffers
// out of order. Only the most recently completed frame may be reused.
const held = []
const pool = new PanelConnection(frame => held.push(frame), () => assert.fail())
const push = packet => assert(pool.receive(Uint8Array.from(packet).buffer))
push(Buffer.concat([header('IDBG', 1, 2, 1), Buffer.alloc(8, 1)]))
push(Buffer.concat([header('IDRW', 1, 1, 2), Buffer.alloc(4, 2)]))
pool.releaseFrame(held[0])
push(Buffer.concat([header('IDRW', 0, 1, 3), Buffer.alloc(4, 3)]))
assert.notEqual(held[1].pixels, held[2].pixels)
pool.releaseFrame(held[2])
push(header('IDRW', 1, 1, 4))
push(Buffer.alloc(4, 4))
assert.equal(held[3].pixels, held[2].pixels)
assert.deepEqual([...new Uint8Array(held[3].pixels)], [3,3,3,3,4,4,4,4])
assert.deepEqual([...new Uint8Array(held[1].pixels)], [1,1,1,1,2,2,2,2])
console.log('Released baseline reused, pending frames unchanged')

// Run the direct-touch path independently of the ArkUI view builder.
const overlay = readFileSync(new URL('ets/components/VirtualInputOverlay.ets', ui), 'utf8')
const methods = (a, b) => overlay.slice(overlay.indexOf('  private ' + a + '('), overlay.indexOf('  private ' + b + '('))
const touchJS = stripTypeScriptTypes(`class Direct {
  ${methods('combinedButtons', 'isPressed')}
  ${methods('toGuestNormX', 'handleCanvasMouse')}
}`)
const Direct = Function('SourceType', 'TouchType', touchJS + '\nreturn Direct')({ Mouse: 2 }, { Down: 0, Move: 1, Up: 2 })
const pointers = []
const directInput = Object.assign(new Direct(), {
  panelWidth: 100, panelHeight: 100, panelOffsetX: 0, panelOffsetY: 0, directTouchId: -1,
  onGuestInteract() {}, onPointer(...data) { pointers.push(data) }
})
const touch = (type, id, x, y) => directInput.handleCanvasTouch({ source: 1, type, changedTouches: [{ id, x, y }] })
touch(0, 1, 70, 40)
touch(0, 2, 30, 10)
touch(2, 2, 30, 10)
touch(1, 1, 50, 20)
touch(2, 1, 50, 20)
assert.deepEqual(pointers, [[0, .7, .4], [1, .7, .4], [1, .5, .2], [0, .5, .2]])
console.log('Direct touch positioned before press, secondary finger ignored, drag released')
const wheel = []
const axis = { action: 2, x: 40, y: 50, getHorizontalAxisValue: () => 2, getVerticalAxisValue: () => -3 }
directInput.onWheel = (...data) => wheel.push(data)
globalThis.AxisAction = { BEGIN: 1, UPDATE: 2 }
directInput.handleCanvasAxis(axis)
for (const action of [0, 3, 4]) directInput.handleCanvasAxis({ ...axis, action })
directInput.handleCanvasAxis({ ...axis, x: -1 })
directInput.editMode = true
directInput.handleCanvasAxis(axis)
delete globalThis.AxisAction
assert.deepEqual(wheel, [[0, .4, .5, 2, -3]])
