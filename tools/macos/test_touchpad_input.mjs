// SPDX-License-Identifier: GPL-3.0-or-later
// Replay ArkUI touch samples through the overlay and PanelConnection's wheel encoder.
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { stripTypeScriptTypes } from 'node:module';

const ets = new URL('../../harmony/entry/src/main/ets/', import.meta.url);
const overlay = readFileSync(new URL('components/VirtualInputOverlay.ets', ets), 'utf8');
const panel = readFileSync(new URL('pages/PanelConnection.ets', ets), 'utf8');
function part(source, from, to) {
  const start = source.indexOf(from);
  const end = source.indexOf(to, start);
  assert.ok(start >= 0 && end > start, from);
  return source.slice(start, end);
}

const types = { Down: 0, Move: 1, Up: 2, Cancel: 3 };
let now = 1000;
const js = stripTypeScriptTypes([
  part(overlay, 'const LONG_PRESS_LOCK_MS', '@Component'),
  'class Trackpad {',
  part(overlay, '  private touchpadButtons:', '  private isPressed('),
  part(overlay, '  private resetTouchpad(', '  private revealHandle('),
  part(overlay, '  private toGuestNormX(', '  private handleCanvasAxis('),
  part(panel, '  wheel(', '  key('),
  '}'
].join('\n'));
const Trackpad = Function('Date', 'TouchType', 'SourceType', js + '\nreturn Trackpad')(
  { now: () => now }, types, { Mouse: 2 });

const a = { id: 3, x: 100, y: 150 };
const b = { id: 21, x: 200, y: 150 };
const c = { id: 6, x: 300, y: 150 };
function create() {
  const pointers = [], wheel = [];
  const input = Object.assign(new Trackpad(), {
    cursorNormX: 0.5, cursorNormY: 0.5, panelWidth: 1000, panelHeight: 600,
    touchpadMode: true, onGuestInteract() {},
    onPointer(...args) { pointers.push(args); },
    onWheel(...args) { this.wheel(...args); },
    sendPosition(magic, mask, packed, x, y) {
      assert.equal(magic, 0x504d4449);
      wheel.push([mask, x, y, packed << 16 >> 16, packed >> 16]);
    },
    event(kind, changedTouches, touches = changedTouches, source = 1) {
      now += 10;
      this.handleCanvasTouch({ type: types[kind], changedTouches, touches, source });
    },
    tap() { this.event('Down', [a]); this.event('Up', [a]); },
    masks() { return pointers.splice(0).map(p => p[0]); },
    pointers, wheelPackets: wheel
  });
  return input;
}

{
  const t = create();
  t.event('Down', [a, b]);
  t.event('Move', [{ ...b, y: 152 }], [{ ...b, y: 152 }, a]);
  t.event('Up', [b]);
  t.event('Up', [a]);
  assert.deepEqual(t.masks(), [2, 0]);
  t.event('Down', [a, b]);
  now += 260;
  t.event('Up', [a, b]);
  assert.deepEqual(t.masks(), []);
  assert.deepEqual(t.wheelPackets, []);
}

{
  const t = create();
  t.tap();
  assert.deepEqual(t.masks(), [1, 0]);
  t.event('Down', [a]);
  t.event('Down', [b], [b, a]);
  const up = [{ ...b, y: 110 }, { ...a, y: 110 }];
  t.event('Move', up);
  t.event('Move', up.map(p => ({ ...p, x: p.x + 40 })));
  t.event('Up', [a]);
  t.event('Move', [{ ...b, y: 80 }]);
  t.event('Up', [b]);
  assert.deepEqual(t.wheelPackets, [[0, 0.5, 0.5, 0, 256], [0, 0.5, 0.5, -256, 0]]);
  assert.deepEqual(t.pointers, [], 'scroll after a tap must not start a drag');
}

{
  const t = create();
  t.physicalButtons = 1;
  t.virtualButtons = 4;
  t.event('Down', [a, b]);
  for (const y of [154, 230, 240]) {
    const other = { ...b, y };
    t.event('Move', [other], [other, a]);
  }
  t.event('Up', [b, a]);
  assert.deepEqual(t.wheelPackets, [[5, 0.5, 0.5, 0, -256], [5, 0.5, 0.5, 0, -32]]);
  assert.deepEqual(t.pointers, []);
}

// A pinch, extra contacts, and incomplete samples must not turn into clicks.
for (const events of [
  [['Move', [{ ...a, x: 70 }, { ...b, x: 230 }]]],
  [['Down', [c]], ['Up', [c]], ['Move', [a, { ...b, y: 200 }]]],
  [['Up', [b]], ['Down', [c]], ['Move', [a, { ...c, y: 200 }]], ['Up', [c]]],
  [['Move', [{ ...b, y: 200 }], []]],
  [['Up', [a]], ['Move', [{ ...b, y: 200 }]]],
  [['Up', [{ ...b, y: 200 }]]]
]) {
  const t = create();
  t.event('Down', [a, b]);
  for (const args of events) t.event(...args);
  t.event('Up', [a, b]);
  assert.deepEqual(t.wheelPackets, []);
  assert.deepEqual(t.pointers, []);
}

{
  const t = create();
  t.tap();
  t.tap();
  assert.deepEqual(t.masks(), [1, 0, 1, 0]);
  t.event('Down', [a]);
  t.event('Move', [{ ...a, x: 104 }]);
  t.event('Move', [{ ...a, x: 200 }]);
  assert.deepEqual(t.pointers[0], [1, 0.5, 0.5]);
  assert.ok(t.pointers[1][1] > 0.5);
  t.event('Up', [a]);
  assert.deepEqual(t.masks(), [1, 1, 0]);
  t.event('Down', [a, b]);
  t.event('Cancel', []);
  t.event('Down', [b], [b], 2);
  t.event('Up', [b], [], 2);
  t.tap();
  assert.deepEqual(t.masks(), [0, 1, 0]);
}
console.log('Touchpad scroll, Q8.8 packet direction, tap, drag and cancellation passed');
