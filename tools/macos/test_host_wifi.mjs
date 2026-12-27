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
for (const ssid of ['', '<unknown ssid>', '<private>', '<redacted>', '***', '* *', 'abc\nabc',
                    'a\u202eb', 'a\ufffd', '\ud800', 'x'.repeat(33), '网'.repeat(11)]) {
  assert.equal(wifiDetails({ ...live, ssid }), '5180 MHz · -54 dBm')
}
const fullName = '网'.repeat(10) + 'ab'
assert.equal(wifiDetails({ ...live, ssid: fullName }), fullName + ' · 5180 MHz · -54 dBm')
assert.equal(wifiDetails({ ...live, frequency: 0, rssi: -127 }), live.ssid)
assert.equal(wifiDetails({ ...live, connState: 6 }), '')
const panel = new HostWifiInfo()
let now = 1000
const oldNow = Date.now
Date.now = () => now
panel.observeLink(true)
assert.equal(pending.length, 0)
panel.bearer = 1
panel.unit = 1
panel.changed()
assert.equal(pending.length, 0)
panel.netId = 12
panel.changed()
await panel.updateLink()
assert.equal(pending.length, 1)
// Same unit, same bearer, different default. Complete the older request last.
panel.netId = 13
panel.changed()
assert.equal(pending.length, 2)
pending.pop().ok(live)
await Promise.resolve()
assert.equal(panel.details, wifiDetails(live))
pending.shift().ok({ ...live, ssid: 'previous' })
await Promise.resolve()
assert.equal(panel.details, wifiDetails(live))
panel.netId = 0
panel.changed()
assert.equal(panel.details, '')
assert.equal(pending.length, 0)
panel.netId = 14
panel.changed()
now += 10000
pending.shift().ok(live)
await Promise.resolve()
assert.equal(panel.details, '')
for (const how of ['ok', 'err', 'ok']) {
  const done = panel.updateLink()
  pending.shift()[how](live)
  await done
  assert.equal(panel.details, how === 'ok' ? wifiDetails(live) : '')
}
const first = panel.updateLink()
now += 10000
const retry = panel.updateLink()
assert.equal(panel.details, '')
now += 10000
await panel.updateLink()
assert.equal(pending.length, 2)
pending.shift().ok(live)
await first
assert.equal(panel.details, '')
const next = panel.updateLink()
pending.pop().ok(live)
await next
pending.shift().ok({ ...live, ssid: 'stale' })
await retry
assert.equal(panel.details, wifiDetails(live))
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
Date.now = oldNow
