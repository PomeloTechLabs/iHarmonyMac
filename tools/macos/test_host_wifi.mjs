// Run the component's real provider and lifecycle code without an ArkUI window.
import assert from 'node:assert/strict'
import { readFileSync } from 'node:fs'
import { stripTypeScriptTypes } from 'node:module'
const src = readFileSync(new URL('../../harmony/entry/src/main/ets/components/HostWifiInfo.ets', import.meta.url), 'utf8')
const logic = src.slice(src.indexOf('function wifiDetails'), src.indexOf('  build()'))
  .replace('@Component', '').replace('export struct', 'class')
  .replace(/@StorageLink\([^)]+\)|@Watch\([^)]+\)|@State/g, '')
const pending = []
const wifi = { ConnState: { CONNECTED: 4 }, getLinkedInfo: () => new Promise((ok,err) => pending.push({ok,err})) }
const make = new Function('wifiManager', 'setInterval', 'clearInterval',
  stripTypeScriptTypes(logic + '}\n') + 'return { wifiDetails, HostWifiInfo }')
const { wifiDetails, HostWifiInfo } = make(wifi, () => 42, id => assert.equal(id, 42))
const live = { connState: 4, ssid: '测试 & Work', frequency: 5180, rssi: -54 }
assert.equal(wifiDetails(live), '测试 & Work · 5180 MHz · -54 dBm')
for (const ssid of ['', '<unknown ssid>', '***', 'abc\nabc', 'a\u202eb', 'x'.repeat(33)]) {
  assert.equal(wifiDetails({ ...live, ssid }), '5180 MHz · -54 dBm')
}
assert.equal(wifiDetails({ ...live, frequency: 0, rssi: -127 }), live.ssid)
assert.equal(wifiDetails({ ...live, connState: 6 }), '')
const panel = new HostWifiInfo()
panel.observeLink(true)
assert.equal(pending.length, 0)
panel.bearer = 1
panel.changed()
panel.changed()
assert.equal(pending.length, 1)
pending.shift().ok(live)
await Promise.resolve()
assert.equal(panel.details, '')
for (const how of ['ok', 'err', 'ok']) {
  const done = panel.updateLink()
  pending.shift()[how](live)
  await done
  assert.equal(panel.details, how === 'ok' ? wifiDetails(live) : '')
}
panel.bearer = 4
panel.changed()
assert.equal(panel.details, '')
assert.equal(pending.length, 0)
panel.bearer = 1
panel.changed()
panel.aboutToDisappear()
pending.shift().ok(live)
await Promise.resolve()
assert.equal(panel.details, '')
assert.equal(panel.timer, -1)
