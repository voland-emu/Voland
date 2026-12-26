/**
 * Unit tests for bindings/framebuffer.ts, the mirror of
 * core/gpu/framebuffer.h (§6). Offsets are literals on purpose: the C test
 * (tests/framebuffer_test.c) restates the same ones.
 */
import assert from "node:assert/strict";
import { test } from "node:test";

import { framebufferWords } from "../../bindings/framebuffer.ts";
import type { MemoryLayout } from "../../bindings/layout.ts";

const BASE = 65536;
const PAGES = 2;

const layout: MemoryLayout = {
  guestRamBase: 0, guestRamSize: 0, pageTableL1Base: 0, framebufferSlotBase: BASE,
  audioRingBase: 0, gpuRingBase: 0, gpuCompletionRingBase: 0, inputRegionBase: 0,
  traceBufferBase: 0, breakpointRegionBase: 0, outputRegionBase: 0, controlRegionBase: 0,
};

test("the counters are the first two words", () => {
  const memory = new WebAssembly.Memory({ initial: PAGES, maximum: PAGES });
  new DataView(memory.buffer, BASE).setUint32(0, 7, true);
  new DataView(memory.buffer, BASE).setUint32(4, 5, true);
  const words = framebufferWords(memory, layout);
  assert.equal(words[0], 7);
  assert.equal(words[1], 5);
  assert.equal(words.byteLength, 128);
});
