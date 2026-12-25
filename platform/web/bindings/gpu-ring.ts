/**
 * JS side of the GPU command ring (core/gpu/command_stream.h, docs/DESIGN.md
 * §13): its two indices. The core writes records and the renderer module
 * carries them out; TypeScript only watches the indices.
 */
import type { MemoryLayout } from "./layout.ts";

/* LAYOUT_GPU_RING_HEADER_BYTES. */
export const GPU_RING_HEADER_BYTES = 64;

/* Int32Array indices: GPU_RING_WRITE_INDEX_OFFSET, GPU_RING_READ_INDEX_OFFSET. */
export const GPU_RING_WRITE_WORD = 0;
export const GPU_RING_READ_WORD = 1;

/** The ring's header as int32 words, for Atomics. */
export function gpuRingWords(memory: WebAssembly.Memory, layout: MemoryLayout): Int32Array {
  return new Int32Array(memory.buffer, layout.gpuRingBase, GPU_RING_HEADER_BYTES / Int32Array.BYTES_PER_ELEMENT);
}
