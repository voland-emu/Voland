/**
 * JS side of the §6 framebuffer slots: mirrors core/gpu/framebuffer.h and
 * the LAYOUT_FRAMEBUFFER_* sizes in core/common/layout.h offset for offset.
 * The core publishes frames; the GPU worker reads them through these views
 * over the one shared WebAssembly.Memory and owns the consume counter.
 */
import type { MemoryLayout } from "./layout.ts";

export const FRAMEBUFFER_SLOT_COUNT = 2;
export const FRAMEBUFFER_MAX_WIDTH = 1920;
export const FRAMEBUFFER_MAX_HEIGHT = 1080;
export const FRAMEBUFFER_BYTES_PER_PIXEL = 4;
export const FRAMEBUFFER_HEADER_BYTES = 128;
export const FRAMEBUFFER_SLOT_BYTES = FRAMEBUFFER_MAX_WIDTH * FRAMEBUFFER_MAX_HEIGHT * FRAMEBUFFER_BYTES_PER_PIXEL;

/* Int32Array indices of the counters. */
export const FRAMEBUFFER_PUBLISH_WORD = 0;
export const FRAMEBUFFER_CONSUME_WORD = 1;

/* Framebuffer_Info, in uint32 words from the region's start. */
const INFO_FIRST_WORD = 2;
const INFO_WORDS = 6;
const INFO_WIDTH = 0;
const INFO_HEIGHT = 1;
const INFO_FORMAT = 2;

/* Framebuffer_Format. */
export const FRAMEBUFFER_FORMAT_RGBA8 = 1;

export interface Frame {
  readonly width: number;
  readonly height: number;
  /** Tightly packed RGBA8 rows, a view into shared memory: valid only
   * until the frame is consumed. */
  readonly pixels: Uint8Array;
}

/** The region's header as int32 words, for Atomics. */
export function framebufferWords(memory: WebAssembly.Memory, layout: MemoryLayout): Int32Array {
  return new Int32Array(memory.buffer, layout.framebufferSlotBase, FRAMEBUFFER_HEADER_BYTES / Int32Array.BYTES_PER_ELEMENT);
}

/** The slot holding the frame that made the publish counter `published`.
 * `published` may be negative: it is an int32 view of a wrapping uint32. */
export function slotOfPublished(published: number): number {
  return ((published - 1) >>> 0) % FRAMEBUFFER_SLOT_COUNT;
}

/** The frame in `slot`, or null if its metadata is not one the core could
 * have published. */
export function readFrame(memory: WebAssembly.Memory, layout: MemoryLayout, slot: number): Frame | null {
  const infoOffset = (INFO_FIRST_WORD + slot * INFO_WORDS) * Uint32Array.BYTES_PER_ELEMENT;
  const info = new Uint32Array(memory.buffer, layout.framebufferSlotBase + infoOffset, INFO_WORDS);
  const width = info[INFO_WIDTH] ?? 0;
  const height = info[INFO_HEIGHT] ?? 0;
  if (info[INFO_FORMAT] !== FRAMEBUFFER_FORMAT_RGBA8) return null;
  if (width === 0 || width > FRAMEBUFFER_MAX_WIDTH || height === 0 || height > FRAMEBUFFER_MAX_HEIGHT) return null;
  const pixelOffset = layout.framebufferSlotBase + FRAMEBUFFER_HEADER_BYTES + slot * FRAMEBUFFER_SLOT_BYTES;
  return {
    width,
    height,
    pixels: new Uint8Array(memory.buffer, pixelOffset, width * height * FRAMEBUFFER_BYTES_PER_PIXEL),
  };
}
