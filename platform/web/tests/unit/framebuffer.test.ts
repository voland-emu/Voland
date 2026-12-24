/**
 * Unit tests for bindings/framebuffer.ts, the mirror of
 * core/gpu/framebuffer.h (§6). Offsets are literals on purpose: the C test
 * (tests/framebuffer_test.c) restates the same ones.
 */
import assert from "node:assert/strict";
import { test } from "node:test";

import { framebufferWords, readFrame, slotOfPublished } from "../../bindings/framebuffer.ts";
import type { MemoryLayout } from "../../bindings/layout.ts";

const BASE = 65536;
const PAGES = 256; // 16 MiB: the header and both slots
const SLOT_BYTES = 1920 * 1080 * 4;
const PIXELS = 128;

const layout: MemoryLayout = {
  guestRamBase: 0, guestRamSize: 0, pageTableL1Base: 0, framebufferSlotBase: BASE,
  audioRingBase: 0, gpuRingBase: 0, gpuCompletionRingBase: 0, inputRegionBase: 0,
  traceBufferBase: 0, breakpointRegionBase: 0, outputRegionBase: 0, controlRegionBase: 0,
};

function memoryWithInfo(slot: number, width: number, height: number, format: number): WebAssembly.Memory {
  const memory = new WebAssembly.Memory({ initial: PAGES, maximum: PAGES });
  const view = new DataView(memory.buffer, BASE);
  const info = 8 + slot * 24;
  view.setUint32(info, width, true);
  view.setUint32(info + 4, height, true);
  view.setUint32(info + 8, format, true);
  return memory;
}

test("the counters are the first two words", () => {
  const memory = memoryWithInfo(0, 1, 1, 1);
  new DataView(memory.buffer, BASE).setUint32(0, 7, true);
  new DataView(memory.buffer, BASE).setUint32(4, 5, true);
  const words = framebufferWords(memory, layout);
  assert.equal(words[0], 7);
  assert.equal(words[1], 5);
  assert.equal(words.byteLength, 128);
});

test("published frame n (from 1) is in slot (n - 1) % 2, across the uint32 wrap", () => {
  assert.equal(slotOfPublished(1), 0);
  assert.equal(slotOfPublished(2), 1);
  assert.equal(slotOfPublished(3), 0);
  assert.equal(slotOfPublished(-1), 0); // 0xffffffff
  assert.equal(slotOfPublished(0), 1);  // wrapped
});

test("readFrame returns each slot's size and exactly its pixels", () => {
  for (const slot of [0, 1]) {
    const memory = memoryWithInfo(slot, 1280, 720, 1);
    const frame = readFrame(memory, layout, slot);
    assert.equal(frame?.width, 1280);
    assert.equal(frame?.height, 720);
    assert.equal(frame?.pixels.byteOffset, BASE + PIXELS + slot * SLOT_BYTES);
    assert.equal(frame?.pixels.byteLength, 1280 * 720 * 4);
  }
});

test("readFrame rejects metadata the core cannot have published", () => {
  const cases = [[0, 720, 1], [1280, 0, 1], [1921, 1080, 1], [1920, 1081, 1], [1280, 720, 0], [1280, 720, 2]] as const;
  cases.forEach(([width, height, format]) => {
    assert.equal(readFrame(memoryWithInfo(0, width, height, format), layout, 0), null);
  });
  assert.notEqual(readFrame(memoryWithInfo(1, 1920, 1080, 1), layout, 1), null);
});
