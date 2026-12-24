// Run with node. Exercise the ArkTS methods with a deterministic fake clock.
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { runInNewContext } from 'node:vm';

const source = readFileSync(new URL('../../harmony/entry/src/main/ets/components/MacSessionView.ets', import.meta.url), 'utf8');
const methods = ['flushDrag', 'forwardPointer', 'releaseAllInputs', 'panelWidth', 'panelHeight',
  'panelOffsetX', 'panelOffsetY', 'presentationScale'].map(name => {
  const start = source.indexOf('  private ' + name + '(');
  assert.ok(start > 0);
  return source.slice(start, source.indexOf('\n  }', start) + 4)
    .replace('private ', '').replaceAll(': number', '').replace(': void', '');
});
let now = 1000, timerId = 0;
const timers = new Map();
const packets = [];
const input = runInNewContext('new class { ' + methods.join('\n') + ' }', {
  Date: { now: () => now },
  setTimeout(fn, ms) {
    const id = timerId++;
    timers.set(id, { fn, at: now + ms });
    return id;
  },
  clearTimeout(id) { timers.delete(id); }
});
Object.assign(input, {
  macos: true, lastPointerButtons: 0, lastDragTime: -1, dragTimer: -1,
  panel: {
    pointer: (mask, x, y) => packets.push([mask, x, y]),
    releaseAll: (x, y) => packets.push(['release', x, y])
  }
});
function advance(ms) {
  now += ms;
  for (const [id, callback] of timers) {
    if (callback.at > now) continue;
    timers.delete(id);
    callback.fn();
  }
}
for (const pixels of [1536, 1920]) {
  for (const [w, h, density] of [[3120,2080,2], [1280,720,1.5], [1080,1920,3], [2048,1536,2.5]]) {
    Object.assign(input, { surfacePixels: pixels, aspect: 1.5, viewWidth: w/density,
      viewHeight: h/density, getUIContext: () => ({vp2px: x => x*density}) });
    const displayed = input.presentationScale()*pixels;
    assert.ok(Math.abs(displayed - Math.min(w, h*1.5)) < 1e-6);
    assert.ok(Math.abs(displayed + 2*input.panelOffsetX()*density - w) < 1e-6);
    assert.ok(Math.abs(displayed/1.5 + 2*input.panelOffsetY()*density - h) < 1e-6);
  }
}
input.viewWidth = 0;
assert.equal(input.presentationScale(), 1);
function move(x, mask = 1) { input.forwardPointer(mask, x, 0.5); }
move(0);
move(0.1);
for (const x of [0.2, 0.3, 0.4]) { advance(4); move(x); }
assert.equal(timers.size, 1);
assert.deepEqual(packets.splice(0), [[1, 0, 0.5], [1, 0.1, 0.5]]);
advance(4);
assert.deepEqual(packets.splice(0), [[1, 0.4, 0.5]]);
move(0.5);
move(0.6, 3);
move(0.7, 0);
advance(20);
assert.deepEqual(packets.splice(0), [[1, 0.5, 0.5], [3, 0.6, 0.5], [0, 0.7, 0.5]]);
move(0.1);
move(0.2);
move(0.3);
input.releaseAllInputs();
advance(40);
assert.deepEqual(packets.splice(0), [[1, 0.1, 0.5], [1, 0.2, 0.5], [1, 0.3, 0.5], ['release', 0.3, 0.5]]);
assert.equal(input.lastPointerButtons, 0);
move(0.1);
for (let i = 1; i <= 120; ++i) { advance(8); move(i / 120); }
move(1, 0);
assert.equal(packets.length, 63);
assert.deepEqual(packets.slice(-2), [[1, 1, 0.5], [0, 1, 0.5]]);
assert.equal(timers.size, 0);
console.log('Drag timer, transitions, final position and focus loss passed');
