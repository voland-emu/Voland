/**
 * Consumer side of the §6 framebuffer slots. Mirrors
 * core/gpu/frame_slots.h offset for offset: the core publishes finished
 * frames, and the GPU worker shows the newest one and releases it, through
 * views over the one shared WebAssembly.Memory (rule 6: no postMessage).
 */
import { CONTROL_WAKE_WORD, controlRegionView } from "./layout.ts";
import type { MemoryLayout } from "./layout.ts";

export const FRAME_SLOT_COUNT = 2;
export const FRAME_SLOT_BYTES_PER_PIXEL = 4;
/* core/common/layout.h LAYOUT_FRAMEBUFFER_SLOT_BYTES: 1920x1080 RGBA8. */
export const FRAME_SLOT_BYTES = 1920 * 1080 * FRAME_SLOT_BYTES_PER_PIXEL;
export const FRAME_SLOTS_PIXELS_OFFSET = 128;

/* Frame_Format, core/gpu/frame_slots.h. */
export const FrameFormat = { Rgba8: 1 } as const;

/* uint32 word indices from the region base. */
const PUBLISH_WORD = 0;
const CONSUME_WORD = 1;
const METADATA_WORD = 2;
const METADATA_WORDS = 4;
const HEADER_WORDS = METADATA_WORD + FRAME_SLOT_COUNT * METADATA_WORDS;
const METADATA_WIDTH = 0;
const METADATA_HEIGHT = 1;
const METADATA_FORMAT = 2;

export interface FrameView {
  readonly width: number;
  readonly height: number;
  /** A FrameFormat value. */
  readonly format: number;
  /** Tightly packed rows, top row first. A live view of the slot, valid
   * until releaseFrame. */
  readonly pixels: Uint8Array;
  /** Pass to releaseFrame. */
  readonly sequence: number;
}

function header(memory: WebAssembly.Memory, layout: MemoryLayout): Uint32Array {
  return new Uint32Array(memory.buffer, layout.framebufferSlotBase, HEADER_WORDS);
}

/** The newest published frame, or null if every one has been released.
 * Older unreleased frames are skipped. */
export function acquireNewestFrame(memory: WebAssembly.Memory, layout: MemoryLayout): FrameView | null {
  const words = header(memory, layout);
  const published = Atomics.load(words, PUBLISH_WORD);
  if (published === Atomics.load(words, CONSUME_WORD)) return null;

  const slot = ((published - 1) >>> 0) % FRAME_SLOT_COUNT;
  const metadata = METADATA_WORD + slot * METADATA_WORDS;
  const width = Atomics.load(words, metadata + METADATA_WIDTH);
  const height = Atomics.load(words, metadata + METADATA_HEIGHT);
  return {
    width,
    height,
    format: Atomics.load(words, metadata + METADATA_FORMAT),
    pixels: new Uint8Array(
      memory.buffer,
      layout.framebufferSlotBase + FRAME_SLOTS_PIXELS_OFFSET + slot * FRAME_SLOT_BYTES,
      width * height * FRAME_SLOT_BYTES_PER_PIXEL,
    ),
    sequence: published,
  };
}

/** Frees the frame `sequence` and every older one, then wakes the CPU
 * worker, whose guest may be waiting for a slot (§6). */
export function releaseFrame(memory: WebAssembly.Memory, layout: MemoryLayout, sequence: number): void {
  const words = header(memory, layout);
  const consumed = Atomics.load(words, CONSUME_WORD);
  const pending = (Atomics.load(words, PUBLISH_WORD) - consumed) >>> 0;
  const advance = (sequence - consumed) >>> 0;
  if (advance === 0 || advance > pending) {
    throw new RangeError(`frame ${sequence} is not an unreleased published frame`);
  }
  Atomics.store(words, CONSUME_WORD, sequence);

  const control = controlRegionView(memory, layout);
  Atomics.add(control, CONTROL_WAKE_WORD, 1);
  Atomics.notify(control, CONTROL_WAKE_WORD);
}
