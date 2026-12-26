// Exercise the actual ArkTS journal and ZIP publisher with an in-memory file service.
import assert from 'node:assert/strict'
import { stripTypeScriptTypes } from 'node:module'
import { readFileSync } from 'node:fs'

const entries = new Map()
let native = '', failRename = '', partial = false
const stat = path => {
  if (!entries.has(path)) throw new Error('missing ' + path)
  return { isFile: () => entries.get(path) !== null, isDirectory: () => entries.get(path) === null,
    isSymbolicLink: () => false, size: entries.get(path)?.length ?? 0 }
}
const fileIo = {
  OpenMode: { CREATE: 1, TRUNC: 2, APPEND: 4, WRITE_ONLY: 8, NOFOLLOW: 16 },
  access: async path => entries.has(path), mkdir: async path => entries.set(path, null),
  lstat: stat, stat,
  open: async (path, flags) => {
    if (!entries.has(path) || flags & 2) entries.set(path, '')
    return {fd: path}
  },
  close: async () => {}, fsync: async () => {}, unlink: async path => entries.delete(path),
  write: async (path, bytes) => {
    entries.set(path, entries.get(path) + (typeof bytes === 'string' ? bytes : Buffer.from(bytes).toString()))
    return typeof bytes === 'string' ? bytes.length : bytes.byteLength
  },
  copyFile: async (from, to) => {
    const value = entries.get(from)
    entries.set(to, partial && to.endsWith('.part') ? value.slice(1) : value)
  },
  rename: async (from, to) => {
    if (from.endsWith(failRename) && failRename) throw new Error('rename')
    assert(entries.has(from))
    entries.set(to, entries.get(from))
    entries.delete(from)
  }
}
const source = ['MacJournal', 'MacDiagnosticExport'].map(name =>
  readFileSync(new URL('../../harmony/entry/src/main/ets/runtime/' + name + '.ets', import.meta.url), 'utf8')
    .replace(/^import .*$/gm, '').replace(/^export class/gm, 'class')).join('\n')
const ability = readFileSync(new URL('../../harmony/entry/src/main/ets/entryability/EntryAbility.ets', import.meta.url), 'utf8')
const category = new Function(stripTypeScriptTypes(ability.slice(ability.indexOf('function eventCategory'),
  ability.indexOf('function numericField'))) + '\nreturn eventCategory')()
assert.equal(category('reason=OOM_KILLER, pid=1'), 'OomKiller')
assert.equal(category('OomKiller'), 'OomKiller')
assert.equal(category('MEMORY_PRESSURE'), 'Memory Pressure')
assert.equal(category('APP_KILLED'), 'other')
assert.equal(category('notOomKiller'), 'other')
const crashEvents = []
const crash = new Function('MacJournal', stripTypeScriptTypes(ability.slice(
  ability.indexOf('function numericField'), ability.indexOf('export default class'))) + '\nreturn journalCrashFrames')(
  { event: (name, values) => crashEvents.push([name, values]) })
crash({ pid: 44844, time: 1797857086652, exception: { tid: 46456, signal: { signo: 11 }, frames: [
  { file: '/bundle/private/libreims_vgpu.so', pc: '0x120' },
  { file: '/vendor/lib64/hw/vulkan.sample.so', pc: '00080' },
  { file: '/data/users/test.so', pc: '8ff' },
  { file: '/data/users/test.so', pc: '4<script>' },
  { file: '/bundle/libreims_vgpu.so', pc: 'ffffffffffffffff' }
] } })
crash({ pid: 44844, time: 1797857086652, exception: { tid: 46456, signal: { signo: 0 }, frames: [
  { file: '/bundle/libreims_vgpu.so', pc: '30' }
] } })
assert.deepEqual(crashEvents, [
  ['native crash frame libreims_vgpu.so', [1797857086652, 44844, 46456, 0, 288]],
  ['native crash frame vendor-gpu', [1797857086652, 44844, 46456, 1, 128]],
  ['native crash frame other', [1797857086652, 44844, 46456, 2, -1]]
])
const api = new Function('fileIo', 'takeDiagnosticLog', 'AppStorage', 'hidebug',
  stripTypeScriptTypes(source) + '\nreturn { MacJournal, publish, ARCHIVE, PREVIOUS, PART }')
let memAvailable = true
const deferred = []
const { MacJournal: journal, publish, ARCHIVE, PREVIOUS, PART } = api(fileIo, () => {
  const result = native
  native = ''
  return result
}, {get: key => key === 'macBootReadbacks' ? 17 : false,
    setOrCreate: (key,value) => deferred.push([key,value])}, {getSystemMemInfo() {
  if (!memAvailable) throw new Error('private')
  return {totalMem: 12000000n, availableMem: 4000000n, freeMem: 12345n}
}})

journal.start('/host')
const status = {running: true, pid: 42, lastExitCode: 0, stageIndex: 3, gpuState: 'ready',
  elapsedSec: 5, rssKiB: 100, panelPresents: 4, recentLogs: ['private'], stageDetail: 'private',
  bootUuid: 'private', mode: 'private'}
journal.event('invalid /Users/private')
journal.event('host limits rssKiB vssKiB jsHeapKiB', [Number(18014398509481983n), 8000000, 458752])
native = 'prior session\n'
journal.sample(status)
let snapshot = journal.snapshot('/copy')
await assert.rejects(journal.snapshot('/copy'))
const [current] = await snapshot
assert(entries.get(current).includes('prior session'))
assert(entries.get(current).includes('boot readbacks 17\n'))
assert(entries.get(current).includes('system memory totalKiB availableKiB freeKiB 12000000 4000000 12345'))
assert(entries.get(current).includes('host limits rssKiB vssKiB jsHeapKiB -1 8000000 458752'))
assert(!entries.get(current).includes('private'))
for (const [running,stageIndex] of [[true,3],[false,4],[true,4]]) {
  native = '123 mono=10 guest launch deferred page=1 live=188 measured=188 KiB=5801300 pendingKiB=0 spareMiB=433\n'
  journal.sample({...status,running,stageIndex})
}
assert.equal(deferred.length,1)
assert.equal(deferred[0][0],'macLaunchDeferredAt')
assert(deferred[0][1]>0)
native = '124 mono=11 guest ram tier totalMiB=31250 ceilingMiB=8704 extraSlots=64\n' +
         '125 mono=12 guest overflow pid=70 slot=214 fork=0\n'
journal.sample({...status,running:true,stageIndex:4})
assert.equal(deferred.length,1)
native = '126 mono=13 guest launch deferred page=1 live=278 measured=278 KiB=8800000 pendingKiB=0 spareMiB=0\n'
journal.sample({...status,running:true,stageIndex:4})
assert.equal(deferred.length,2)
await journal.snapshot('/copy')
assert(entries.get(current).includes('guest overflow pid=70 slot=214 fork=0\n'))
assert(entries.get(current).includes('guest launch deferred page=1 live=278 measured=278'))
native = '127 mono=14 guest window queued pid=30\n128 mono=15 guest window resumed pid=30 waited_ms=500\n'
journal.sample({...status,running:true,stageIndex:4})
assert.equal(deferred.length,2)
native = '129 mono=16 guest window expired pid=31\n'
journal.sample({...status,running:true,stageIndex:4})
assert.equal(deferred.length,3)
journal.start('/host')
memAvailable = false
journal.sample(status)
await journal.snapshot('/copy')
assert(entries.get(current).includes('system memory unavailable'))
assert(!entries.get(current).includes('private'))
assert(entries.get(current).includes('prior session'))
for (let i = 0; i < 16; i++) {
  native = 'batch ' + i + ' ' + 'x'.repeat(31000) + '\n'
  journal.sample(status)
  snapshot = await journal.snapshot('/copy')
}
assert.equal(snapshot.length, 2)
assert(snapshot.every(path => stat(path).size <= 128 * 1024))
assert(entries.get(current).includes('batch 15 '))
assert(!entries.get(current).includes('prior session'))
assert.equal(journal.lost, 0)
const publishNext = async data => {
  entries.set('/staging', data)
  await publish('/staging', '/logs/')
}
for (const data of ['one', 'two', 'three']) await publishNext(data)
assert.equal(entries.get('/logs/' + ARCHIVE), 'three')
assert.equal(entries.get('/logs/' + PREVIOUS), 'two')
partial = true
await assert.rejects(publishNext('short'))
partial = false
assert.equal(entries.get('/logs/' + ARCHIVE), 'three')
assert.equal(entries.get('/logs/' + PREVIOUS), 'two')
failRename = PART
await assert.rejects(publishNext('four'))
assert.equal(entries.get('/logs/' + ARCHIVE), 'three')
assert(!entries.has('/logs/' + PART))
console.log('Diagnostic filtering, restart, bounded rotation, competing snapshots, short copy and rollback passed')
