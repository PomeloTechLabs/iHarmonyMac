// Replay the production canvas, session gates and HID queue without a device.
import { readFileSync } from 'node:fs'
import { stripTypeScriptTypes } from 'node:module'
import assert from 'node:assert/strict'

const read = path => readFileSync(new URL('../../harmony/entry/src/main/ets/' + path + '.ets', import.meta.url), 'utf8')
const slice = (s, a, b) => {
  const i = s.indexOf(a), j = s.indexOf(b, i)
  assert(i >= 0 && j > i, a)
  return s.slice(i, j)
}
const layer = read('components/VirtualInputOverlay')
const view = read('components/MacSessionView')
const src = stripTypeScriptTypes(read('pages/PanelConnection').replace(/^import .*@kit.NetworkKit.*$/m, ''))
const { PanelConnection } = await import('data:text/javascript;base64,' + Buffer.from(src).toString('base64'))
const touch = { Down: 0, Move: 1, Up: 2, Cancel: 3 }
const axes = { BEGIN: 1, UPDATE: 2, END: 3, CANCEL: 4 }
const code = stripTypeScriptTypes([
  read('input/MacWindowSwipe').replace('export class', 'class'),
  slice(layer, 'const LONG_PRESS_LOCK_MS', '@Component'),
  'class Overlay { windowSwipe = new MacWindowSwipe();',
  slice(layer, '  private touchpadButtons:', '  private isPressed('),
  slice(layer, '  private resetTouchpad(', '  // Leave the whole guest'),
  slice(layer, '  private toGuestNormX(', '  // ---- Virtual Key'),
  '}',
  'class View {',
  slice(view, '  private releaseAllInputs(', '  // Keep the exact alternating'),
  'controlsChanged = ' + slice(view, 'onControlsVisibleChange: (visible:', 'onTouchpadModeChange: (enabled:')
    .replace('onControlsVisibleChange: ', '').trim().replace(/,$/, ';'),
  slice(view, '  private canSwitchWindow(', '  private seenKeyboard:'),
  slice(view, '  private shouldShowBootOverlay(', '  build()'),
  '}',
  'class Preferences {',
  slice(read('runtime/MacPreferences'), '  static loadSessionControl(', '  static saveSessionControl('),
  '}',
  slice(read('model/MacModels'), 'export function defaultSessionControlState', 'export interface SharedFolderEntry')
    .replace('export function', 'function'),
  'const MacPreferences = Preferences; const KEY_CONTROLS = "settings", TECH_PREVIEW = true;'
].join('\n'))
const { Overlay, View, Preferences } = Function('TouchType', 'SourceType', 'SourceTool', 'AxisAction', 'MouseAction',
  code + '\nreturn { Overlay, View, Preferences }')(touch, { Mouse: 2 }, { TOUCHPAD: 7 }, axes,
    { Press: 1, Release: 2, CANCEL: 13 })
for (const [raw, mode] of [['{}', 1], ['oops', 1], ['{"windowSwipe":3}', 3], ['{"windowSwipe":0}', 0],
  ['{"windowSwipe":1.5}', 1], ['{"windowSwipe":4}', 1]]) {
  Preferences.store = () => ({ getSync: () => raw })
  assert.equal(Preferences.loadSessionControl({}).windowSwipe, mode)
}

const packets = [], pointer = []
let focused = true
const panel = new PanelConnection(() => {}, () => {})
panel.ready = true
panel.connection = { async send({ data }) { packets.push([...new Uint32Array(data)]) } }
const session = Object.assign(new View(), {
  panel, visible: true, active: true, hostForeground: true, sessionRunning: true, hasFirstFrame: true,
  on: true, macos: true, nativePanel: true, lastPointerButtons: 0, controlState: { windowSwipe: 1 },
  context: () => ({ windowStage: { getMainWindowSync: () => ({ isFocused: () => focused }) } }),
  flushDrag() {}
})
const input = Object.assign(new Overlay(), {
  touchpadMode: true, swipeEnabled: true, cursorNormX: .5, cursorNormY: .5, panelOffsetX: 0, panelOffsetY: 0,
  panelWidth: 800, panelHeight: 600, onGuestInteract() {},
  onPointer(buttons) { pointer.push(buttons); session.lastPointerButtons = buttons },
  onWheel() { assert.fail('swipe leaked to scroll') },
  onWindowSwitch(next) { session.switchWindow(next) }
})
const sample = (x = 0, y = 0) => [2, 5, 9].map(id => ({ id, x: 200 + 30 * id + x, y: 90 + y }))
const send = (type, touches, changedTouches = touches) => input.routeTouch({
  type: touch[type], touches, changedTouches, source: 1, stopPropagation() {}
})
const start = () => {
  const t = sample()
  for (let i = 0; i < 3; i++) send('Down', t.slice(0, i + 1), [t[i]])
}
const finish = t => {
  send('Up', t.slice(1), [t[0]])
  send('Move', t.slice(1))
  send('Up', [], t.slice(1))
  assert(!input.windowSwipe.active())
}
const swipe = (x, y = 0) => {
  start()
  send('Move', sample(x / 3, y))
  send('Move', sample(x, y).reverse())
  finish(sample(x, y))
}
async function expectKeys(keys) {
  await panel.sends
  const events = [...keys.map(k => [k, 1]), ...[...keys].reverse().map(k => [k, 0])]
  assert.deepEqual(packets.splice(0), events.map(([k, down]) => [0x594b4449, 7, k, down, 0]))
}
swipe(-60)
await expectKeys([224, 79])
swipe(72)
await expectKeys([224, 80])
assert.deepEqual(pointer, [])
input.touchpadMode = false
swipe(-120, 8)
assert.deepEqual(pointer.splice(0), [0, 1, 0]) // position, press, third-finger release
await expectKeys([224, 79])
send('Down', [sample()[0]])
send('Cancel', [])
assert.deepEqual(pointer.splice(0), [0, 1, 0])
// End-of-stream reports can omit changed touches or the last Up.
for (const emptyUp of [true, false]) {
  start()
  send('Move', sample(85))
  if (emptyUp) {
    send('Up', [], [])
    assert(!input.windowSwipe.active())
  }
  send('Down', [sample()[0]])
  assert(!input.windowSwipe.active())
  send('Up', [], [sample()[0]])
  assert.deepEqual(pointer.splice(0), [0, 1, 0, 0, 1, 0])
  await expectKeys([])
}
const releases = []
const visibility = Object.assign(new View(), {
  lastPointerX: .3, lastPointerY: .4, lastPointerButtons: 1, lockedAccessoryUsages: [225],
  controlState: {}, persistControls() {}, flushDrag() { releases.push('drag') },
  panel: { releaseAll(x, y) { releases.push([x, y]) } }
})
visibility.controlsChanged(false)
visibility.controlsChanged(true)
assert.deepEqual(releases, ['drag', [.3, .4]])
assert.deepEqual(visibility.lockedAccessoryUsages, [])
assert.equal(visibility.lastPointerButtons, 0)
input.physicalButtons = 1
input.handleCanvasMouse({ action: 13 })
assert.deepEqual(pointer.splice(0), [0])
input.touchpadMode = true
for (const [mode, left, right] of [[2, [227, 43], [227, 225, 43]], [3, [227, 53], [227, 225, 53]]]) {
  session.controlState.windowSwipe = mode
  swipe(-80)
  await expectKeys(left)
  swipe(80)
  await expectKeys(right)
}
session.controlState.windowSwipe = 1
swipe(45)
swipe(90, 90)
swipe(4, 160)
start()
send('Move', sample(-120))
send('Cancel', [])
start()
send('Move', sample(96))
const extra = { id: 22, x: 230, y: 111 }
send('Down', [...sample(96), extra], [extra])
send('Up', sample(96), [extra])
finish(sample(96))
for (const key of ['x', 'id']) {
  start()
  const t = sample(90)
  t[0][key] = -17
  send('Move', t)
  finish(sample(90))
}
focused = false
swipe(-80)
focused = true
for (const key of ['settingsOpen', 'videoOpen', 'editMode', 'keyboardBarOpen', 'hostForeground', 'active', 'on',
  'visible', 'sessionRunning', 'hasFirstFrame', 'nativePanel']) {
  const prior = session[key]
  session[key] = !prior
  swipe(-80)
  session[key] = prior
}
panel.pressed.add(225)
swipe(96)
assert(panel.pressed.has(225))
panel.pressed.clear()
session.controlState.windowSwipe = 0
swipe(-96)
session.controlState.windowSwipe = 1
await expectKeys([])

const axis = (action, x, y, sourceTool = 7) => input.toolbarScroll({
  action: axes[action], getHorizontalAxisValue: () => x, getVerticalAxisValue: () => y, sourceTool
})
for (const tool of [1, 7]) {
  axis('BEGIN', 0, 0, tool)
  axis('UPDATE', 60, 0, tool)
  axis(tool === 7 ? 'CANCEL' : 'END', 0, 0, tool)
}
axis('BEGIN', 0, 0)
axis('UPDATE', 40, 90)
axis('END', 0, 0)
await expectKeys([])
axis('BEGIN', 4, 2)
axis('UPDATE', 20, 0)
axis('UPDATE', 16, 2)
axis('END', 0, 0)
axis('UPDATE', 70, 0)
axis('END', 0, 0)
await expectKeys([224, 79])
console.log('Three-finger Spaces and window switching, focus, cancellation, toolbar and HID packets passed')
