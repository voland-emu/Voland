/**
 * JS side of the §6 framebuffer slots: the two counters of
 * core/gpu/framebuffer.h. The core publishes frames and the renderer module
 * takes them; TypeScript only watches the counters.
 */
import type { MemoryLayout } from "./layout.ts";

/* LAYOUT_FRAMEBUFFER_HEADER_BYTES. */
export const FRAMEBUFFER_HEADER_BYTES = 128;

/* Int32Array indices of the counters. */
export const FRAMEBUFFER_PUBLISH_WORD = 0;
export const FRAMEBUFFER_CONSUME_WORD = 1;

/** The region's header as int32 words, for Atomics. */
export function framebufferWords(memory: WebAssembly.Memory, layout: MemoryLayout): Int32Array {
  return new Int32Array(memory.buffer, layout.framebufferSlotBase, FRAMEBUFFER_HEADER_BYTES / Int32Array.BYTES_PER_ELEMENT);
}
