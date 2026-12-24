/**
 * Unit tests for bindings/frame_slots.ts: the JS consumer must read the
 * bytes core/gpu/frame_slots.c writes and follow the same §6 protocol.
 * tests/frame_slots_test.c asserts the same literal offsets.
 */
import assert from "node:assert/strict";
import { test } from "node:test";

import { acquireNewestFrame, FrameFormat, releaseFrame } from "../../bindings/frame_slots.ts";
import type { MemoryLayout } from "../../bindings/layout.ts";

const CONTROL_BASE = 64;
const FRAME_BASE = 1024;
const SLOT_BYTES = 1920 * 1080 * 4;
const PAGES = Math.ceil((FRAME_BASE + 128 + 2 * SLOT_BYTES) / 65536);

interface Fixture {
  readonly memory: WebAssembly.Memory;
  readonly layout: MemoryLayout;
  readonly view: DataView;
}

function fixture(counters = 0): Fixture {
  const memory = new WebAssembly.Memory({ initial: PAGES, maximum: PAGES, shared: true });
  const layout = { framebufferSlotBase: FRAME_BASE, controlRegionBase: CONTROL_BASE } as MemoryLayout;
  const view = new DataView(memory.buffer);
  view.setUint32(FRAME_BASE, counters, true);
  view.setUint32(FRAME_BASE + 4, counters, true);
  return { memory, layout, view };
}

/** What the core does, written with literal offsets. */
function publish({ view }: Fixture, width: number, height: number, fill: number): void {
  const published = view.getUint32(FRAME_BASE, true);
  const slot = published % 2;
  const metadata = FRAME_BASE + 8 + slot * 16;
  view.setUint32(metadata, width, true);
  view.setUint32(metadata + 4, height, true);
  view.setUint32(metadata + 8, 1, true);
  const pixels = FRAME_BASE + 128 + slot * SLOT_BYTES;
  for (let i = 0; i < width * height * 4; i++) view.setUint8(pixels + i, fill);
  view.setUint32(FRAME_BASE, published + 1, true);
}

const consumed = ({ view }: Fixture): number => view.getUint32(FRAME_BASE + 4, true);
const wakeWord = ({ view }: Fixture): number => view.getInt32(CONTROL_BASE, true);

test("no frame is available before the first publish", () => {
  const f = fixture();
  assert.equal(acquireNewestFrame(f.memory, f.layout), null);
});

test("frames are read from alternating slots with their metadata", () => {
  const f = fixture();
  for (let frame = 0; frame < 4; frame++) {
    publish(f, 4 + frame, 3, 0x10 + frame);
    const view = acquireNewestFrame(f.memory, f.layout);
    assert.ok(view);
    assert.equal(view.width, 4 + frame);
    assert.equal(view.height, 3);
    assert.equal(view.format, FrameFormat.Rgba8);
    assert.equal(view.sequence, frame + 1);
    assert.equal(view.pixels.byteOffset, FRAME_BASE + 128 + (frame % 2) * SLOT_BYTES);
    assert.equal(view.pixels.length, (4 + frame) * 3 * 4);
    assert.ok(view.pixels.every(byte => byte === 0x10 + frame));
    releaseFrame(f.memory, f.layout, view.sequence);
    assert.equal(acquireNewestFrame(f.memory, f.layout), null);
  }
});

/* 0, and two starts from which the publish counter wraps at 2^32. */
for (const start of [0, 0xffff_fffe, 0xffff_ffff]) {
  test(`the newest frame wins and releasing it frees both, counters from ${start}`, () => {
    const f = fixture(start);
    publish(f, 2, 2, 1);
    publish(f, 2, 2, 2);
    const view = acquireNewestFrame(f.memory, f.layout);
    assert.ok(view);
    assert.equal(view.pixels[0], 2);
    assert.equal(view.sequence, (start + 2) >>> 0);

    for (const bad of [start + 3, start, start - 1]) {
      assert.throws(() => releaseFrame(f.memory, f.layout, bad >>> 0), RangeError);
    }
    assert.equal(consumed(f), start);
    assert.equal(wakeWord(f), 0);

    releaseFrame(f.memory, f.layout, view.sequence);
    assert.equal(consumed(f), (start + 2) >>> 0);
    assert.equal(acquireNewestFrame(f.memory, f.layout), null);
  });
}

test("releasing a held frame keeps one published since", () => {
  const f = fixture();
  publish(f, 2, 2, 1);
  const held = acquireNewestFrame(f.memory, f.layout);
  assert.ok(held);
  publish(f, 2, 2, 2);
  releaseFrame(f.memory, f.layout, held.sequence);
  assert.equal(acquireNewestFrame(f.memory, f.layout)?.pixels[0], 2);
});

test("each release bumps the CPU worker's wake word once", () => {
  const f = fixture();
  publish(f, 2, 2, 1);
  releaseFrame(f.memory, f.layout, 1);
  assert.equal(wakeWord(f), 1);
  publish(f, 2, 2, 1);
  releaseFrame(f.memory, f.layout, 2);
  assert.equal(wakeWord(f), 2);
});
