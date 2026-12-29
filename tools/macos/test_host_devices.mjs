// Run the production ArkTS methods against in-memory HarmonyOS providers.
import assert from 'node:assert/strict'
import { readFileSync } from 'node:fs'
import { stripTypeScriptTypes } from 'node:module'

const source = name => readFileSync(new URL('../../harmony/entry/src/main/ets/runtime/' + name + '.ets',
  import.meta.url), 'utf8')
const values = new Map(), reports = []
const AppStorage = { get: k => values.get(k), setOrCreate: (k, v) => values.set(k, v) }
const testCode = source('MacHostDevices')
const create = new Function('batteryInfo', 'wifiManager', 'access', 'audio', 'canIUse', 'taskpool',
  'AppStorage', 'Date', 'reportHostDevices', 'connection',
  stripTypeScriptTypes(testCode.slice(testCode.indexOf('function sampleDevices(')).replace('export class', 'class')) +
  '\nreturn MacHostDevices')
let now = 100, supported = true, route = 3, bluetooth = 5
const battery = {
  isBatteryPresent: true, batterySOC: 0, pluggedType: 1, chargingStatus: 1,
  BatteryPluggedType: { NONE: 0, WIRELESS: 3 }, BatteryChargeState: { NONE: 0, ENABLE: 1, DISABLE: 2, FULL: 3 },
  BatteryHealthState: { UNKNOWN: 0, GOOD: 1, OVERHEAT: 2, OVERVOLTAGE: 3, COLD: 4, DEAD: 5 }
}
const wifi = { isWifiActive() { return true } }
const access = {
  BluetoothState: { STATE_OFF: 0, STATE_ON: 2, STATE_BLE_ON: 5, STATE_TURNING_ON: 1 },
  getState: () => bluetooth
}
const audio = {
  StreamUsage: { STREAM_USAGE_MOVIE: 10 },
  DeviceType: { SPEAKER: 1, WIRED_HEADSET: 2, BLUETOOTH_A2DP: 3, USB_DEVICE: 4, HDMI: 5, EARPIECE: 6, INVALID: 0,
    NEARLINK: 8, HEARING_AID: 9, REMOTE_CAST: 10, LINE_DIGITAL: 11 },
  getAudioManager: () => ({ getRoutingManager: () => ({
    getPreferredOutputDeviceForRendererInfoSync(info) {
      assert.deepEqual(info, { usage: 10, rendererFlags: 0 })
      return route === -1 ? [] : [{ deviceType: route }]
    }
  }) })
}
const taskpool = { execute: async (fn, ...args) => fn(...args) }
let netId = 11, iface = 'wlan0', bearers = [1], detailReads = 0
const network = {
  NetBearType: { BEARER_WIFI: 1 },
  getDefaultNetSync: () => ({ netId }),
  getNetCapabilitiesSync: () => ({ bearerTypes: bearers }),
  getConnectionPropertiesSync: () => ({ interfaceName: iface })
}
const manager = create(battery, wifi, access, audio, () => supported, taskpool, AppStorage,
  { now: () => now }, (...args) => reports.push(args), network)
values.set('macHostBearer', 1)
values.set('macHostWifiUnit', 1)
await manager.refresh()
assert.deepEqual(reports.at(-1), [0, 3, 1, 2, 1, 3, 1])
assert.equal(values.get('macHostPower'), '0% · 充电中')
assert.equal(values.get('macHostAudio'), '蓝牙音频')
assert.equal(values.get('macHostBluetooth'), '仅低功耗蓝牙')
now += 4900
await manager.refresh()
assert.equal(reports.length, 1)
now += 100
battery.batterySOC = 100
battery.chargingStatus = 3
bluetooth = 1
route = 4
await manager.refresh()
assert.deepEqual(reports.at(-1), [100, 5, 1, 3, 1, 4, 1])
assert.equal(values.get('macHostPower'), '100% · 已充满')
const health = battery.BatteryHealthState
for (const [state, flags, label] of [
  [health.GOOD, 8, '状态正常'], [health.DEAD, 16, '电池失效'],
  [health.OVERHEAT, 40, '温度过高'], [health.COLD, 40, '温度过低'],
  [health.OVERVOLTAGE, 40, '电压过高'], [health.UNKNOWN, 0, ''], [42, 0, '']
]) {
  battery.healthStatus = state
  await manager.refresh(true)
  assert.deepEqual(reports.at(-1), [100, 5 | flags, 1, 3, 1, 4, 1])
  assert.equal(values.get('macHostPower'), '100% · 已充满' + (label ? ' · ' + label : ''))
}
battery.batterySOC = 48
for (const [state, flags] of [[health.OVERHEAT, 24], [health.COLD, 32], [health.OVERVOLTAGE, 40]]) {
  battery.healthStatus = state
  for (const [charge, power] of [[0, 1 | 40], [1, 3 | 40], [2, 1 | flags]]) {
    battery.chargingStatus = charge
    await manager.refresh(true)
    assert.equal(reports.at(-1)[1], power)
  }
  battery.pluggedType = 0
  await manager.refresh(true)
  assert.equal(reports.at(-1)[1], 40)
  battery.pluggedType = 1
}
Object.defineProperty(battery, 'healthStatus', { configurable: true, get() { throw Error('no sensor') } })
await manager.refresh(true)
assert.deepEqual(reports.at(-1), [48, 1, 1, 3, 1, 4, 1])
assert.equal(values.get('macHostPower'), '48% · 已接电源')
delete battery.healthStatus
battery.healthStatus = health.GOOD
battery.isBatteryPresent = false
wifi.isWifiActive = () => false
bluetooth = 0
supported = false
await manager.refresh(true)
assert.deepEqual(reports.at(-1), [-1, 0, 0, 0, 1, 0, 1])
assert.equal(values.get('macHostWifi'), '已关闭')
assert.equal(values.get('macHostPower'), '未获取')
assert.equal(values.get('macHostAudio'), '未获取')
supported = true
battery.isBatteryPresent = true
battery.batterySOC = 101
wifi.isWifiActive = () => { throw Error('no permission') }
bluetooth = 20
for (route of [0, 1, 2, 3, 4, 5, 6, 8, 9, 10, 11, 99, -1]) {
  await manager.refresh(true)
  if (route === 8) assert.equal(values.get('macHostAudio'), '星闪音频')
  if (route === 9) assert.equal(values.get('macHostAudio'), '助听器')
  assert.deepEqual(reports.at(-1), [-1, 0, -1, -1, 1, Math.max(0, Math.min(route, 7)), 1])
}
assert.equal(values.get('macHostWifi'), '未获取')
const blocked = []
wifi.isWifiActive = () => true
wifi.ConnState = { CONNECTED: 4 }
const connection = {
  connState: 4, rssi: -54, frequency: 5180, linkSpeed: 866,
  bssid: '02:11:22:33:44:55', ssid: '测试 & Work'
}
const linked = () => { ++detailReads; return connection }
wifi.getLinkedInfoSync = linked
wifi.getScanInfoList = () => [{ bssid: '02:11:22:33:44:55', ssid: '测试 & Work', securityType: 5 }]
// Before macHostWifiNetId is confirmed, details must not be read even when sharing is enabled.
manager.setWifiSharing(true)
await new Promise(resolve => setImmediate(resolve))
assert.equal(values.get('macShareWifiName'), true)
assert.equal(detailReads, 0)
assert.equal(reports.at(-1).length, 7)
// Disabling sharing prevents reading details even after macHostWifiNetId is set.
manager.setWifiSharing(false)
await new Promise(resolve => setImmediate(resolve))
assert.equal(values.get('macShareWifiName'), false)
values.set('macHostWifiNetId', netId)
await manager.refresh(true)
assert.equal(detailReads, 0)
assert.equal(reports.at(-1).length, 7)
const enable = async () => {
  manager.setWifiSharing(true)
  await new Promise(resolve => setImmediate(resolve))
}
await enable()
assert.deepEqual(reports.at(-1).slice(7), [-54, 5180, '测试 & Work', 866, 4, '02:11:22:33:44:55'])
assert(!Array.from(values.values()).some(v => String(v).includes(connection.ssid)))
for (const name of ['<unknown ssid>', '***', 'a\nb', ' ', 'x'.repeat(33), '中'.repeat(11),
  ' <private> ', '<REDACTED>', '<hidden ssid>', '* * *', '\u2067x', '\ud800', '0x']) {
  connection.ssid = name
  await manager.refresh(true)
  assert.deepEqual(reports.at(-1).slice(7), [-54, 5180, '', 866, 4, '02:11:22:33:44:55'])
}
connection.ssid = '中'.repeat(10) + 'OK'
await manager.refresh(true)
assert.equal(reports.at(-1)[9], connection.ssid)
// Multicast/all-zero BSSIDs must be cleared.
connection.bssid = '01:11:22:33:44:55'
await manager.refresh(true)
assert.equal(reports.at(-1)[12], '')
connection.bssid = '02:11:22:33:44:55'
const short = (expectShare = true) => {
  assert.equal(values.get('macShareWifiName'), expectShare)
  assert.equal(reports.at(-1).length, 7)
}
connection.connState = 1
await manager.refresh(true)
short(true)
connection.connState = 4
// A changed default must fail closed before reading the name, while retaining user preference.
const oldReads = detailReads
netId++
await enable()
short(true)
assert.equal(detailReads, oldReads)
netId--
for (const change of [() => { ++netId }, () => { iface = 'wlan1' }, () => { bearers = [1, 4] }]) {
  wifi.getLinkedInfoSync = () => { change(); return connection }
  await enable()
  short(true)
  netId = 11
  iface = 'wlan0'
  bearers = [1]
}
wifi.getLinkedInfoSync = () => { throw Error('unavailable') }
await enable()
short(true)
wifi.getLinkedInfoSync = linked
await enable()
assert.equal(values.get('macShareWifiName'), true)
assert.equal(reports.at(-1).length, 13)
// Closing the switch must immediately retract all details and reject
// a delayed worker carrying the previously authorized name and signal.
const pendingResult = Promise.withResolvers()
const execute = taskpool.execute
taskpool.execute = () => pendingResult.promise
const old = manager.refresh(true)
taskpool.execute = execute
manager.setWifiSharing(false)
short(false)
assert.equal(reports.at(-1)[6], 1)
pendingResult.resolve([55, 1, 1, 1, 1, 0, -54, 5180, 866, 4, 2, 17, 34, 51, 68, 85, 65])
await old
short(false)
assert(!reports.some(r => r[9] === 'A'))
manager.clearLinkDetails()
assert.equal(reports.at(-1)[6], 0)
taskpool.execute = () => new Promise(resolve => blocked.push(resolve))
const count = reports.length
const pending = manager.refresh(true)
values.set('macHostBearer', 4)
values.set('macHostWifiUnit', 0)
blocked.shift()([70, 1, 1, 1, 1])
await pending
assert.equal(reports.length, count)
const first = manager.refresh()
now += 10001
const second = manager.refresh()
now += 10001
await manager.refresh()
assert.equal(blocked.length, 2)
assert.deepEqual(reports.at(-1), [-1, 0, -1, -1, 0, 0, 0])
blocked.shift()([70, 1, 1, 1, 1])
await first
taskpool.execute = async () => [60, 0, 1, 1, 1]
await manager.refresh()
blocked.shift()([50, 1, 1, 1, 1])
await second
assert.deepEqual(reports.at(-1), [60, 0, 1, 1, 4, 1, 0])
taskpool.execute = async () => { throw Error('pool unavailable') }
await manager.refresh(true)
assert.deepEqual(reports.at(-1), [-1, 0, -1, -1, 4, 0, 0])

const windowCode = source('SessionBrightness')
const control = new Function('AppStorage', stripTypeScriptTypes(windowCode.slice(windowCode.indexOf('export class'))
  .replaceAll('export ', '')) + '\nreturn sessionBrightness')(AppStorage)
const calls = []
let level = -1, write, fail = false, delay = false
const stage = { getMainWindowSync: () => ({
  getWindowProperties: () => ({ brightness: level }),
  async setWindowBrightness(value) {
    calls.push(value)
    if (fail) throw Error('window not available')
    if (delay) { delay = false; await new Promise(resolve => { write = resolve }) }
    level = value
  }
}) }
control.bind(stage)
control.setForeground(true)
await control.release()
assert.deepEqual(calls, [])
await Promise.all([control.set(75), control.set(0), control.set(80)])
assert.deepEqual(calls, [.8])
assert.equal(values.get('macWindowBrightness'), 80)
await control.set(0)
assert.equal(level, .05)
await control.set(-1)
assert.equal(level, -1)
await control.release()
level = .37
delay = true
const late = control.set(65)
await new Promise(resolve => setImmediate(resolve))
const leave = control.release()
write()
await Promise.all([late, leave])
assert.deepEqual(calls.slice(-2), [.65, .37])
await control.set(60)
control.setForeground(false)
await control.release()
assert.equal(level, .60)
control.setForeground(true)
await new Promise(resolve => setImmediate(resolve))
assert.equal(level, .37)
fail = true
await control.set(90)
assert.equal(values.get('macBrightnessError'), true)
assert.equal(level, .37)
fail = false
await control.set(120)
assert.equal(values.get('macBrightnessError'), false)
assert.equal(level, 1)
await control.release()
assert.equal(level, .37)
control.bind()
await control.set(90)
assert.equal(level, .37)
console.log('Host status, handoff, timeout, brightness and session restore passed')
