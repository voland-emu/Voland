/**
 * Unit tests for bindings/input_region.ts: the JS writer must produce the
 * exact bytes core/hle/services/hid/input_region.h reads (§18).
 */
import assert from "node:assert/strict";
import { test } from "node:test";

import {
  INPUT_AXIS,
  INPUT_BUTTON,
  INPUT_SLOT_BYTES,
  INPUT_STYLE,
  INPUT_TOUCH_BYTES,
  INPUT_TOUCH_MAX_POINTS,
  OUTPUT_SLOT_BYTES,
  connectedFlags,
  readOutputPad,
  writePad,
  writeTouch,
} from "../../bindings/input_region.ts";
import type { MemoryLayout } from "../../bindings/layout.ts";

const INPUT_BASE = 1024;
const OUTPUT_BASE = 4096;

function fixture(): { memory: WebAssembly.Memory; layout: MemoryLayout; view: DataView } {
  const memory = new WebAssembly.Memory({ initial: 1, maximum: 1 });
  const layout = { inputRegionBase: INPUT_BASE, outputRegionBase: OUTPUT_BASE } as MemoryLayout;
  return { memory, layout, view: new DataView(memory.buffer) };
}

test("region sizes match §18 and layout.h", () => {
  assert.equal(INPUT_SLOT_BYTES, 64);
  assert.equal(INPUT_TOUCH_BYTES, 8 + INPUT_TOUCH_MAX_POINTS * 12);
  assert.equal(OUTPUT_SLOT_BYTES, 32);
});

/* The same literals as test_button_axis_and_style_values in tests/input_region_test.c. */
test("button, axis and style numbers match input_region.h", () => {
  assert.deepEqual(INPUT_BUTTON, {
    A: 0x1, B: 0x2, X: 0x4, Y: 0x8, StickL: 0x10, StickR: 0x20, L: 0x40, R: 0x80,
    ZL: 0x100, ZR: 0x200, Plus: 0x400, Minus: 0x800, Left: 0x1000, Up: 0x2000, Right: 0x4000, Down: 0x8000,
  });
  assert.deepEqual(INPUT_AXIS, { LeftX: 0, LeftY: 1, RightX: 2, RightY: 3 });
  assert.deepEqual(INPUT_STYLE, { Auto: 0, Pro: 1, Handheld: 2, JoyDual: 3, JoyLeft: 4, JoyRight: 5 });
  assert.equal(connectedFlags(INPUT_STYLE.Auto), 0x1);
  assert.equal(connectedFlags(INPUT_STYLE.JoyRight), 0xb);
});

test("writePad lays fields at the §18 offsets and leaves the sequence even", () => {
  const { memory, layout, view } = fixture();
  writePad(memory, layout, 3, {
    buttons: 0x11223344,
    axes: [-1, 2, -3, 4, -5, 6, -7, 8],
    flags: 1,
    motionSample: 9,
    accel: [0.5, 1.5, 2.5],
    gyro: [-0.5, -1.5, -2.5],
  });
  const slot = INPUT_BASE + 3 * INPUT_SLOT_BYTES;
  assert.equal(view.getUint32(slot, true), 2); // odd then even: advanced by 2
  assert.equal(view.getUint32(slot + 4, true), 0x11223344);
  assert.equal(view.getInt16(slot + 8, true), -1);
  assert.equal(view.getInt16(slot + 22, true), 8);
  assert.equal(view.getUint32(slot + 24, true), 1);
  assert.equal(view.getUint32(slot + 28, true), 9);
  assert.equal(view.getFloat32(slot + 32, true), 0.5);
  assert.equal(view.getFloat32(slot + 52, true), -2.5);
});

test("writeTouch writes count then 12-byte points after the 8 pad slots", () => {
  const { memory, layout, view } = fixture();
  writeTouch(memory, layout, [{ id: 7, x: 640.5, y: 360 }, { id: 8, x: 1, y: 2 }]);
  const block = INPUT_BASE + 8 * INPUT_SLOT_BYTES;
  assert.equal(view.getUint32(block, true), 2);
  assert.equal(view.getUint32(block + 4, true), 2);
  assert.equal(view.getUint32(block + 8, true), 7);
  assert.equal(view.getFloat32(block + 12, true), 640.5);
  assert.equal(view.getUint32(block + 20, true), 8);
});

test("writeTouch rejects more than ten points; slots are bounds-checked", () => {
  const { memory, layout } = fixture();
  const many = Array.from({ length: INPUT_TOUCH_MAX_POINTS + 1 }, (_, id) => ({ id, x: 0, y: 0 }));
  assert.throws(() => writeTouch(memory, layout, many), RangeError);
  const pad = { buttons: 0, axes: [], flags: 0, motionSample: 0, accel: [0, 0, 0], gyro: [0, 0, 0] } as const;
  assert.throws(() => writePad(memory, layout, 8, pad), RangeError);
  assert.throws(() => readOutputPad(memory, layout, -1), RangeError);
});

test("readOutputPad decodes a slot and returns null while the writer is mid-update", () => {
  const { memory, layout, view } = fixture();
  const slot = OUTPUT_BASE + 2 * OUTPUT_SLOT_BYTES;
  view.setUint32(slot, 2, true);
  view.setFloat32(slot + 4, 0.25, true);
  view.setFloat32(slot + 8, 160, true);
  view.setFloat32(slot + 12, 0.75, true);
  view.setFloat32(slot + 16, 320, true);
  view.setUint32(slot + 20, 0b101, true);
  assert.deepEqual(readOutputPad(memory, layout, 2), {
    low: { amplitude: 0.25, frequencyHz: 160 },
    high: { amplitude: 0.75, frequencyHz: 320 },
    leds: 5,
  });
  view.setUint32(slot, 3, true); // odd: writer active
  assert.equal(readOutputPad(memory, layout, 2), null);
});
