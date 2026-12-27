// Run the actual ArkTS default-network code with a fake NetworkKit, disk and clock.
import assert from 'node:assert/strict'
import { readFileSync } from 'node:fs'
import { stripTypeScriptTypes } from 'node:module'

const source = readFileSync(new URL('../../harmony/entry/src/main/ets/runtime/MacRuntimeManager.ets', import.meta.url), 'utf8')
const methods = source.slice(source.indexOf('  private static nextNetworkCheck:'), source.indexOf('  static initAppStorage(')) +
  source.slice(source.indexOf('  static ensurePolling('), source.indexOf('  static pollNow('))
const create = new Function('connection', 'AppStorage', 'fileIo', 'Date', 'setTimeout', 'clearTimeout',
  'setInterval', 'clearInterval', 'MacJournal', 'hilog',
  'const MacHostDevices = { clearLinkDetails() {} }; return ' + stripTypeScriptTypes('class MacRuntimeManager { static filesDir = "/app"; static pollTimer = -1; ' +
    'static pollNow() { return MacRuntimeManager.refreshNetwork(); }\n' + methods + '}'))

const W = 1, E = 3, B = 2, V = 4, C = 0, OK = 16, PORTAL = 17, CHECKING = 31
const properties = interfaceName => ({
  interfaceName, linkAddresses: [{ address: { address: '192.0.2.10' } }],
  routes: [{ interface: interfaceName, destination: { prefixLength: 0, address: { address: '0.0.0.0' } },
    gateway: { address: '192.0.2.1' } }],
  dnses: [{ address: '192.0.2.53' }]
})
let now = 1000, serial = 0, poll, reads = 0, events, unregisters = 0, unavailable = false
let netId = 7, types = [W], caps = [OK], props = properties('wlan0')
const timers = new Map(), storage = new Map(), writes = []
const connection = {
  NetBearType: { BEARER_WIFI: W, BEARER_ETHERNET: E, BEARER_BLUETOOTH: B, BEARER_VPN: V, BEARER_CELLULAR: C },
  NetCap: { NET_CAPABILITY_VALIDATED: OK, NET_CAPABILITY_PORTAL: PORTAL, NET_CAPABILITY_CHECKING_CONNECTIVITY: CHECKING },
  createNetConnection(...args) {
    assert.equal(args.length, 0)
    events = {}
    return {
      on(name, callback) { events[name] = callback },
      register(callback) { callback(unavailable ? new Error('no listener') : undefined) },
      unregister(callback) { ++unregisters; callback() }
    }
  },
  async getDefaultNet() { return { netId } },
  async getNetCapabilities() { ++reads; return { bearerTypes: types, networkCap: caps } },
  async getConnectionProperties() { return props }
}
let staged
const manager = create(connection, { get: key => storage.get(key), setOrCreate: (key, value) => storage.set(key, value) },
  { OpenMode: {}, openSync: path => ({ fd: path }), closeSync() {},
    writeSync(path, data) { staged = data; return data.length },
    renameSync(from, to) { assert.equal(from, to + '.new'); writes.push(JSON.parse(staged)) }
  }, { now: () => now }, (fn, ms) => { timers.set(++serial, { fn, at: now + ms }); return serial },
  id => timers.delete(id), fn => { poll = fn; return ++serial }, () => { poll = undefined },
  { event() {} }, { info() {}, warn() {} })
const flush = () => new Promise(resolve => setImmediate(resolve))
async function advance(ms) {
  now += ms
  for (const [id, timer] of timers) {
    if (timer.at > now) continue
    timers.delete(id)
    timer.fn()
  }
  await flush()
}
function check(bearer, unit, label) {
  assert.equal(storage.get('macHostBearer'), bearer)
  assert.equal(storage.get('macHostWifiUnit'), unit)
  assert.equal(storage.get('macHostWifiNetId'), unit ? netId : 0)
  if (label) assert.equal(storage.get('macHostNetwork'), label)
}
manager.ensurePolling()
manager.ensurePolling()
check(0, 0)
assert.equal(storage.get('macShareWifiName'), false)
await flush()
check(1, 1, 'Wi-Fi · 已联网')
assert.equal(reads, 1)
assert.deepEqual(writes.at(-1), { name: 'wlan0', address: '192.0.2.10', validated: true, wifi: true,
  router: '192.0.2.1', dns: ['192.0.2.53'] })

// An old query must not win even if it returns after the new default.
const delayed = Promise.withResolvers()
props = delayed.promise
events.netConnectionPropertiesChange()
await advance(100)
netId++
types = [E]
props = properties('eth0')
events.netLost()
events.netAvailable()
events.netCapabilitiesChange()
events.netConnectionPropertiesChange()
await advance(100)
check(2, 0, '以太网 · 已联网')
assert.equal(reads, 3)
delayed.resolve(properties('wlan9'))
await flush()
assert.equal(writes.at(-1).name, 'eth0')
assert.equal(writes.length, 2)
check(2, 0)

for (const [bearers, name, expected, unit] of [
  [[W], 'wifi0', 1, 257], [[W], 'wlan255', 1, 256], [[W], 'wifi255', 1, 512],
  [[W], 'wlan256', 1, 0], [[W], 'wifi01', 1, 0], [[W], 'WLAN1', 1, 0],
  [[W], 'wlan0.1', 1, 0], [[W], 'wifi9\n', 1, 0], [[W], 'eth0', 1, 0],
  [[W, V], 'wlan1', 4, 0], [[V], 'tun0', 4, 0], [[B], 'wlan1', 5, 0],
  [[C], 'rmnet0', 3, 0], [[W, E], 'wlan1', 6, 0], [[91], 'other', 6, 0], [[], 'wlan1', 0, 0]
]) {
  types = bearers
  props = properties(name)
  events.netCapabilitiesChange()
  await advance(100)
  check(expected, unit)
  assert.equal(writes.at(-1).wifi, unit > 0)
}
types = [W]
props = properties('wlan2')
for (const [flags, label] of [[[OK, PORTAL], '需登录'], [[OK, CHECKING], '验证中'], [[], '未验证'], [[OK], '已联网']]) {
  caps = flags
  events.netCapabilitiesChange()
  await advance(100)
  check(1, 3, 'Wi-Fi · ' + label)
  assert.equal(writes.at(-1).validated, label === '已联网')
}
// An omitted IPv4 gateway is independent of NetworkKit validation.
for (const routes of [[], [{ ...props.routes[0], gateway: { address: '0.0.0.0' } }]]) {
  props = { ...properties('wlan2'), routes }
  for (const flags of [[OK], [OK, PORTAL], [OK, CHECKING], []]) {
    caps = flags
    events.netCapabilitiesChange()
    await advance(100)
    const link = writes.at(-1)
    assert.equal(link.router, '')
    assert.equal(link.validated, flags.length === 1 && flags[0] === OK)
    assert.deepEqual(link.dns, ['192.0.2.53'])
  }
}
props = properties('wlan2')
caps = [OK]
events.netCapabilitiesChange()
await advance(100)
// No identity is persisted. A benign event only suspends authorization
// until the same default network and station are confirmed again.
const grant = () => storage.set('macShareWifiName', true)
const shared = () => storage.get('macShareWifiName')
grant()
events.netAvailable({ netId })
events.netCapabilitiesChange({ netHandle: { netId }, netCap: { bearerTypes: [W] } })
events.netConnectionPropertiesChange({ netHandle: { netId }, connectionProperties: props })
assert.equal(storage.get('macHostWifiNetId'), 0)
await advance(100)
check(1, 3)
assert.equal(shared(), true)
assert(!Object.hasOwn(writes.at(-1), 'netId'))
// Do not miss a brief switch that resolves within the observer debounce.
events.netCapabilitiesChange({ netHandle: { netId }, netCap: { bearerTypes: [W, V] } })
assert.equal(shared(), false)
await advance(100)
check(1, 3)
grant()
events.netConnectionPropertiesChange({ netHandle: { netId }, connectionProperties: properties('wlan8') })
assert.equal(shared(), false)
await advance(100)
check(1, 3)
grant()
// The same interface can be reused by a completely different network.
netId++
events.netAvailable({ netId })
assert.equal(shared(), false)
await advance(100)
check(1, 3)
grant()
props = properties('wifi2')
events.netConnectionPropertiesChange()
await advance(100)
check(1, 259)
assert.equal(shared(), false)
grant()
events.netLost()
events.netAvailable({ netId })
await advance(100)
check(1, 259)
assert.equal(shared(), false)
for (const next of [[W, V], [W, E], [E], []]) {
  grant()
  types = next
  events.netCapabilitiesChange()
  await advance(100)
  assert.equal(storage.get('macHostWifiNetId'), 0)
  assert.equal(shared(), false)
  types = [W]
  events.netCapabilitiesChange()
  await advance(100)
  check(1, 259)
}
grant()
props = undefined
events.netConnectionPropertiesChange()
await advance(100)
check(1, 0)
assert.equal(shared(), false)
props = properties('wlan0')
events.netConnectionPropertiesChange()
await advance(100)
grant()
netId++
await advance(4000)
poll()
await flush()
check(1, 1)
assert.equal(shared(), false)
grant()
netId = 0
events.netUnavailable()
assert.equal(shared(), false)
await advance(100)
check(0, 0, '未连接')
assert.deepEqual(writes.at(-1), {})

// Unregister even with an event queued. Ignore all late callbacks.
const stale = events
events.netLost()
manager.stopPolling()
assert.equal(unregisters, 1)
assert.equal(timers.size, 0)
unavailable = true
netId = 8
const stuck = Promise.withResolvers()
props = stuck.promise
manager.ensurePolling()
await flush()
stale.netAvailable()
await advance(3500)
check(0, 0, '状态未知')
props = properties('wifi3')
await advance(500)
poll()
await flush()
check(1, 260)
stuck.resolve(properties('wlan7'))
await flush()
check(1, 260)

// Without events, a changed default between reads triggers a fresh query.
grant()
await advance(4000)
const racing = Promise.withResolvers()
props = racing.promise
poll()
await flush()
netId++
types = [B]
props = properties('bnep0')
racing.resolve(properties('wlan7'))
await flush()
assert.equal(shared(), false)
await advance(100)
check(5, 0, '蓝牙网络 · 已联网')
assert.equal(writes.at(-1).name, 'bnep0')
assert(!writes.some(item => item.name === 'wlan7'))
manager.stopPolling()
assert.equal(timers.size, 0)
assert.equal(shared(), false)
assert.equal(storage.get('macHostWifiNetId'), 0)
console.log('Default network handover, stale replies, Wi-Fi units and portal checks passed')
