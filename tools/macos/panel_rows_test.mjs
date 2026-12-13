// Run with Node 24+. Exercise the actual ArkTS decoder.
import { readFileSync } from 'node:fs'
import { stripTypeScriptTypes } from 'node:module'
import assert from 'node:assert/strict'

const path = new URL('../../harmony/entry/src/main/ets/pages/PanelConnection.ets', import.meta.url)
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
  assert.deepEqual(power, [true])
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

const packets = []
const input = new PanelConnection(() => assert.fail(), () => assert.fail())
assert.equal(input.key(2017, true), false)
input.connection = { async send({ data }) { packets.push([...new Uint32Array(data)]) } }
input.ready = true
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
console.log('Panel keyboard passed modifier, repeat, focus loss and arrow cases')

// Exercise the real two-buffer update, including a skipped intermediate frame.
const view = readFileSync(new URL('Index.ets', path), 'utf8')
const method = view.slice(view.indexOf('  private async decode('), view.indexOf('  private async present('))
const mockImage = {
  PixelMapFormat: { RGBA_8888: 0 },
  async createPixelMap(buffer) {
    return {
      data: Buffer.from(new Uint8Array(buffer)),
      async writePixels({ pixels, offset, stride, region }) {
        assert.equal(offset, region.y * stride)
        const bytes = stride * region.size.height
        this.data.set(new Uint8Array(pixels, offset, bytes), offset)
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
  const data = Buffer.concat([header(full ? 'IDFB' : 'IDRW', full ? 3 : row, full ? 20 : 1, seq),
    Buffer.alloc(full ? 240 : 12, seq + 1)])
  assert(panel.receive(Uint8Array.from(data).buffer))
  if (seq === 3) continue
  const frame = frames[seq]
  if (seq === 4) frame.include(frames[3])
  const next = await screen.decode(frame)
  assert.notEqual(next, displayed)
  assert.deepEqual(next.data, Buffer.from(frame.pixels))
  screen.spare = displayed
  displayed = next
  screen.frontWidth = frame.width
  screen.frontHeight = frame.height
  screen.lastTop = frame.top
  screen.lastBottom = frame.bottom
}
assert.equal(screen.partial, 5)
console.log('Alternating PixelMaps matched every full reference frame, including gaps and full fallback')
