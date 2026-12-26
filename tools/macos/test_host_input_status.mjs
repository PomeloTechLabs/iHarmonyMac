// SPDX-License-Identifier: GPL-3.0-or-later
// Node 24+. Exercise the actual visibility lifecycle against descriptor-only APIs.
import assert from 'node:assert/strict'
import { readFileSync } from 'node:fs'
import { stripTypeScriptTypes } from 'node:module'

const ui = new URL('../../harmony/entry/src/main/ets/components/', import.meta.url)
const source = readFileSync(new URL('HostInputStatus.ets', ui), 'utf8')
assert.match(readFileSync(new URL('RuntimeConfigPanel.ets', ui), 'utf8'), /HostInputStatus\(\)/)
assert.match(source, /onVisibleAreaChange\(.+this\.observe\(visible\)/)
assert.doesNotMatch(source, /requestPermissions|createCameraInput|createSession|createAudioCapturer|setInterval|setTimeout|AppStorage|console\.|hilog/)
assert.doesNotMatch(source, /cameraId|deviceId|deviceName|networkId|address|displayName|\.id\b/)

const body = source.slice(source.indexOf('function cameraLabel'), source.indexOf('  @Builder'))
  .replace('@Component\nexport struct', 'class').replaceAll('@State ', '')
const make = new Function('camera', 'audio', 'canIUse',
  stripTypeScriptTypes(body + '\n}') + '\nreturn new HostInputStatus()')
let identityReads = 0
function descriptor(data) {
  return new Proxy(data, {
    get(target, name) {
      if (!Object.hasOwn(target, name)) { identityReads++; throw new Error('identity unavailable') }
      return target[name]
    }
  })
}
let cameras = [], inputs = [], muted = false, blocked = false
let cameraCalls = 0, inputCalls = 0, unsupported = false, broken = false, badListener = false
const handlers = new Map()
const events = {
  on(key, ...args) {
    if (badListener) throw new Error('not supported')
    if (key === 'deviceChange') assert.equal(args[0], 2)
    assert(!handlers.has(key))
    handlers.set(key, args.at(-1))
  },
  off(key, fn) {
    assert.equal(fn, handlers.get(key))
    handlers.delete(key)
  }
}
const camera = {
  ConnectionType: { CAMERA_CONNECTION_BUILT_IN: 0, CAMERA_CONNECTION_USB_PLUGIN: 1, CAMERA_CONNECTION_REMOTE: 2 },
  getCameraManager: () => ({
    ...events,
    getSupportedCameras() {
      cameraCalls++
      if (broken) throw new Error('camera service unavailable')
      return cameras.map(connectionType => descriptor({ connectionType }))
    },
    isCameraMuted: () => blocked
  })
}
const route = {
  ...events,
  getDevicesSync(flag) {
    inputCalls++
    assert.equal(flag, 2)
    return inputs.map(([deviceRole, deviceType]) => descriptor({ deviceRole, deviceType }))
  }
}
const volume = { ...events, isMicrophoneMuteSync: () => muted }
const audio = {
  DeviceFlag: { INPUT_DEVICES_FLAG: 2 }, DeviceRole: { INPUT_DEVICE: 1 },
  DeviceType: { MIC: 15, WIRED_HEADSET: 3, BLUETOOTH_SCO: 7, USB_HEADSET: 22, USB_DEVICE: 25,
    NEARLINK: 31, REMOTE_CAST: 24, REMOTE_DAUDIO: 29 },
  DEFAULT_VOLUME_GROUP_ID: 0,
  getAudioManager: () => ({
    getRoutingManager: () => route,
    getVolumeManager: () => ({ getVolumeGroupManagerSync: () => volume })
  })
}
// Capture the callbacks once, as the UI builder does on the first render.
// Descriptor events must update those same rows without reopening settings.
function rowReaders(code, row, state, count) {
  const readers = new Map()
  const calls = code.split('\n').filter(line => line.trim().startsWith('this.' + row + '('))
  assert.equal(calls.length, count)
  assert.match(code, /Text\(readValue\(\)\)/)
  state[row] = (title, read) => readers.set(title, read)
  Function(calls.join('\n')).call(state)
  for (const read of readers.values()) assert.equal(typeof read, 'function')
  return readers
}
const device = { power: '检测中' }
const config = readFileSync(new URL('RuntimeConfigPanel.ets', ui), 'utf8')
assert.match(config, /HostWifiInfo\(\)/)
const hostRows = rowReaders(config, 'deviceRow', device, 4)
device.power = '85%'
assert.equal(hostRows.get('电池')(), '85%')
const uiStatus = make(camera, audio, () => !unsupported)
const inputRows = rowReaders(source, 'inputRow', uiStatus, 2)
assert.equal(inputRows.get('摄像头')(), '检测中')
uiStatus.getUIContext = () => ({ getHostContext: () => ({}) })
assert.deepEqual([cameraCalls, inputCalls], [0, 0])
uiStatus.observe(true)
uiStatus.observe(true)
assert.equal(handlers.size, 3)
assert.deepEqual([cameraCalls, inputCalls], [1, 1])
assert.equal(uiStatus.cameras, '未检测到本地设备')
assert.equal(uiStatus.microphones, '未检测到本地设备')
const cameraChanged = handlers.get('cameraStatus')
const audioChanged = handlers.get('deviceChange')
cameras = [2]
inputs = [[2, 3], [1, 29]]
cameraChanged()
audioChanged()
assert.equal(uiStatus.cameras, '未检测到本地设备')
assert.equal(uiStatus.microphones, '未检测到本地设备')
cameras = [0, 0, 1]
inputs = [[1, 15], [1, 7]]
blocked = true
cameraChanged()
audioChanged()
assert.equal(uiStatus.cameras, '内置和 USB · 已屏蔽')
assert.equal(uiStatus.microphones, '内置和外接')
muted = true
handlers.get('micStateChange')()
assert.equal(uiStatus.microphones, '内置和外接 · 已静音')
assert.equal(inputRows.get('摄像头')(), '内置和 USB · 已屏蔽')
assert.equal(inputRows.get('麦克风')(), '内置和外接 · 已静音')
broken = true
cameraChanged()
assert.equal(uiStatus.cameras, '未获取')
assert.equal(uiStatus.microphones, '内置和外接 · 已静音')
inputs = [[1, 999]]
audioChanged()
assert.equal(uiStatus.microphones, '未获取')
uiStatus.observe(false)
assert.equal(handlers.size, 0)
const prior = [cameraCalls, inputCalls]
cameraChanged()
audioChanged()
unsupported = true
uiStatus.observe(true)
assert.equal(uiStatus.cameras, '未获取')
assert.equal(uiStatus.microphones, '未获取')
assert.deepEqual([cameraCalls, inputCalls], prior)
uiStatus.aboutToDisappear()
unsupported = broken = blocked = muted = false
badListener = true
cameras = [1]
inputs = [[1, 22]]
uiStatus.observe(true)
assert.equal(uiStatus.cameras, 'USB')
assert.equal(uiStatus.microphones, '外接')
uiStatus.aboutToDisappear()
assert.equal(handlers.size, 0)
assert.equal(identityReads, 0)
console.log('Host input enumeration, hotplug, cleanup, error handling and descriptor privacy passed')
