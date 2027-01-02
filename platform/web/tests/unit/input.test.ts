/**
 * src/input.ts: gamepads and keys to the Switch controllers of §18's input
 * region. Button bits are literals, as in input_region.test.ts.
 */
import assert from "node:assert/strict";
import { test } from "node:test";

import {
  KEYBOARD_HELP,
  NO_OWNERS,
  assignSlots,
  composeSlots,
  isMappedKey,
  mergePads,
  padFromGamepad,
  padFromKeys,
  regionAxes,
  samePad,
  type GamepadSnapshot,
  type PadState,
} from "../../src/input.ts";

const FULL = 32767;
const REST: PadState = { buttons: 0, axes: [0, 0, 0, 0] };

function gamepad(index: number, pressed: readonly number[] = [], axes: readonly number[] = [0, 0, 0, 0]): GamepadSnapshot {
  return {
    id: "test", index, connected: true, mapping: "standard", axes,
    buttons: Array.from({ length: 17 }, (_, i) => ({ pressed: pressed.includes(i) })),
  };
}

function owners(...first: (number | null)[]): (number | null)[] {
  return Array.from({ length: 8 }, (_, i) => first[i] ?? null);
}

test("each Standard Gamepad button is the Switch button in the same place", () => {
  /* bottom B, right A, left Y, top X, L, R, ZL, ZR, Minus, Plus, stick
   * presses, up, down, left, right; the guide button is nothing. */
  const expected = [
    0x2, 0x1, 0x8, 0x4, 0x40, 0x80, 0x100, 0x200, 0x800, 0x400, 0x10, 0x20, 0x2000, 0x8000, 0x1000, 0x4000, 0,
  ];
  expected.forEach((bits, index) => assert.equal(padFromGamepad(gamepad(0, [index])).buttons, bits, `button ${index}`));
  assert.equal(padFromGamepad(gamepad(0, [0, 1, 9])).buttons, 0x403);
});

test("a Pro Controller in Safari has its face buttons by label", () => {
  const inSafari = (pressed: number): GamepadSnapshot =>
    ({ ...gamepad(0, [pressed]), id: "Pro Controller Extended Gamepad" });
  /* A, B, X, Y; the rest is as on any pad. */
  [0x1, 0x2, 0x4, 0x8].forEach((bits, index) =>
    assert.equal(padFromGamepad(inSafari(index)).buttons, bits, `button ${index}`));
  for (let index = 4; index < 17; index += 1) {
    assert.equal(padFromGamepad(inSafari(index)).buttons, padFromGamepad(gamepad(0, [index])).buttons, `button ${index}`);
  }
  /* Chrome's name for it, where the numbers are positions. */
  const inChrome = { ...gamepad(0, [1]), id: "Pro Controller (STANDARD GAMEPAD Vendor: 057e Product: 2009)" };
  assert.equal(padFromGamepad(inChrome).buttons, 0x1);
});

test("a gamepad with fewer buttons and axes has the rest at rest", () => {
  const small = { id: "test", index: 0, connected: true, mapping: "standard", buttons: [{ pressed: true }], axes: [1] };
  assert.deepEqual(padFromGamepad(small), { buttons: 0x2, axes: [FULL, 0, 0, 0] });
});

test("sticks: up is positive, right is right, and each stick is its own", () => {
  assert.deepEqual(padFromGamepad(gamepad(0, [], [0, -1, 0, 0])).axes, [0, FULL, 0, 0]);
  assert.deepEqual(padFromGamepad(gamepad(0, [], [-1, 0, 0, 1])).axes, [-FULL, 0, 0, -FULL]);
  assert.deepEqual(padFromGamepad(gamepad(0, [], [0, 0, 1, 0])).axes, [0, 0, FULL, 0]);
});

test("sticks: a dead zone at rest, a smooth start, and no further than the rim", () => {
  assert.deepEqual(padFromGamepad(gamepad(0, [], [0.07, -0.07, 0.1, 0])).axes, [0, 0, 0, 0]);
  const [justOut] = padFromGamepad(gamepad(0, [], [0.11, 0, 0, 0])).axes;
  assert.ok(justOut > 0 && justOut < 0.02 * FULL, `${justOut}`);
  const [half] = padFromGamepad(gamepad(0, [], [0.55, 0, 0, 0])).axes;
  assert.ok(Math.abs(half - FULL / 2) <= 1, `${half}`);
  const [x, y] = padFromGamepad(gamepad(0, [], [1, 1, 0, 0])).axes;
  assert.deepEqual([x, y], [23170, -23170]);
  assert.deepEqual(padFromGamepad(gamepad(0, [], [NaN, 0, 0, 0])).axes, [0, 0, 0, 0]);
});

test("each key is its button or stick direction", () => {
  const buttons: Readonly<Record<string, number>> = {
    KeyL: 0x1, KeyK: 0x2, KeyI: 0x4, KeyJ: 0x8, KeyX: 0x10, KeyM: 0x20, KeyQ: 0x40, KeyO: 0x80, KeyE: 0x100, KeyU: 0x200,
    Enter: 0x400, Backspace: 0x800, ArrowLeft: 0x1000, ArrowUp: 0x2000, ArrowRight: 0x4000, ArrowDown: 0x8000,
  };
  for (const [code, bits] of Object.entries(buttons)) {
    assert.deepEqual(padFromKeys(new Set([code])), { buttons: bits, axes: [0, 0, 0, 0] }, code);
    assert.ok(isMappedKey(code), code);
  }
  const sticks: Readonly<Record<string, readonly number[]>> = {
    KeyW: [0, FULL, 0, 0], KeyS: [0, -FULL, 0, 0], KeyA: [-FULL, 0, 0, 0], KeyD: [FULL, 0, 0, 0],
    KeyT: [0, 0, 0, FULL], KeyG: [0, 0, 0, -FULL], KeyF: [0, 0, -FULL, 0], KeyH: [0, 0, FULL, 0],
  };
  for (const [code, axes] of Object.entries(sticks)) {
    assert.deepEqual(padFromKeys(new Set([code])), { buttons: 0, axes }, code);
    assert.ok(isMappedKey(code), code);
  }
  assert.ok(!isMappedKey("Escape") && !isMappedKey("F5") && !isMappedKey("Tab"));
  assert.equal(KEYBOARD_HELP.length, 8);
});

test("keys together: diagonals stay on the rim and opposites cancel", () => {
  assert.deepEqual(padFromKeys(new Set(["KeyW", "KeyD", "KeyL", "Escape"])), { buttons: 0x1, axes: [23170, 23170, 0, 0] });
  assert.deepEqual(padFromKeys(new Set(["KeyW", "KeyS"])), REST);
});

test("two devices on one slot: buttons add up, and each stick is the first's unless it rests", () => {
  const first: PadState = { buttons: 0x1, axes: [0, 5, 0, 0] };
  const second: PadState = { buttons: 0x3, axes: [7, 7, 8, 9] };
  assert.deepEqual(mergePads(first, second), { buttons: 0x3, axes: [0, 5, 8, 9] });
});

test("gamepads take the first free slot, keep it, and give it back", () => {
  const one = assignSlots(NO_OWNERS, [gamepad(3)]);
  assert.deepEqual(one, owners(3));
  const two = assignSlots(one, [gamepad(0), gamepad(3)]);
  assert.deepEqual(two, owners(3, 0)); // a lower index does not push it out
  const gone = assignSlots(two, [gamepad(0)]);
  assert.deepEqual(gone, owners(null, 0));
  assert.deepEqual(assignSlots(gone, [gamepad(0), gamepad(5)]), owners(5, 0));
  assert.deepEqual(NO_OWNERS, owners());
});

test("a ninth gamepad waits; unknown layouts and disconnected ones get no slot", () => {
  const nine = Array.from({ length: 9 }, (_, i) => gamepad(i));
  assert.deepEqual(assignSlots(NO_OWNERS, nine), owners(0, 1, 2, 3, 4, 5, 6, 7));
  assert.deepEqual(assignSlots(NO_OWNERS, [{ ...gamepad(0), mapping: "" }, { ...gamepad(1), connected: false }]), owners());
});

test("the keyboard is always player 1, with the first gamepad", () => {
  const keys = new Set(["KeyL"]);
  const none = composeSlots(NO_OWNERS, [], new Set());
  assert.deepEqual(none, [REST, null, null, null, null, null, null, null]);
  const pads = [gamepad(0, [0]), gamepad(1, [1])];
  const slots = composeSlots(owners(0, 1), pads, keys);
  assert.equal(slots.length, 8);
  assert.equal(slots[0]?.buttons, 0x3);
  assert.equal(slots[1]?.buttons, 0x1);
  assert.equal(slots[2], null);
});

test("samePad compares buttons, every axis and absence", () => {
  assert.ok(samePad(null, null) && samePad(REST, { buttons: 0, axes: [0, 0, 0, 0] }));
  assert.ok(!samePad(null, REST) && !samePad(REST, null));
  assert.ok(!samePad(REST, { buttons: 1, axes: [0, 0, 0, 0] }) && !samePad(REST, { buttons: 0, axes: [0, 0, 0, 1] }));
});

test("the region gets eight axes, the last four 0", () => {
  assert.deepEqual(regionAxes({ buttons: 0, axes: [1, 2, 3, 4] }), [1, 2, 3, 4, 0, 0, 0, 0]);
});
