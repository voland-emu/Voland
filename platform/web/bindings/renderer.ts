/**
 * Typed surface of the renderer module (core/gpu/renderer/web_module.h,
 * docs/DESIGN.md §13): the C renderer the GPU worker runs beside the core,
 * in the same memory. The build puts `switch_renderer.js` + `.wasm` next to
 * `switch_core.js`.
 */

import type { DrainState } from "../src/gpu-drain.ts";
import { CORE_BASE_URL } from "./core-url.ts";

export const RENDERER_MODULE_URL = `${CORE_BASE_URL}switch_renderer.js`;

/** emdawnwebgpu's handle table: a browser object in, a C handle out. */
interface HandleTable {
  readonly importJsDevice: (device: GPUDevice) => number;
  readonly importJsTextureView: (view: GPUTextureView) => number;
}

export interface SwitchRendererExports {
  readonly WebGPU: HandleTable;
  /* `layoutPtr`: the core's layout_get_ffi(). Takes over the device handle.
   * `drainsRing`: 1, or 0 for a renderer that leaves the command ring alone.
   * Returns a ResultCode (bindings/core.ts). */
  readonly _renderer_create_ffi: (layoutPtr: number, device: number, format: number, drainsRing: number) => number;
  /* Carries out a share of the GPU command ring; a RENDERER_DRAIN_* number. */
  readonly _renderer_drain_ffi: () => number;
  /* The frame to draw, see frameSize(); 0 if there is none. */
  readonly _renderer_next_frame_ffi: () => number;
  /* Draws it and frees its slot. Takes over the view handle. A ResultCode. */
  readonly _renderer_draw_frame_ffi: (view: number) => number;
  /* Bytes its heap can still grow by. */
  readonly _renderer_heap_left_ffi: () => number;
  readonly _malloc: (bytes: number) => number;
}

/* WGPUTextureFormat, for the two formats a canvas can prefer. web_module.c
 * asserts the values. */
const TEXTURE_FORMATS: Readonly<Partial<Record<GPUTextureFormat, number>>> = {
  rgba8unorm: 0x16,
  bgra8unorm: 0x1b,
};

export function textureFormatNumber(format: GPUTextureFormat): number {
  const value = TEXTURE_FORMATS[format];
  if (value === undefined) throw new RangeError(`the renderer cannot draw to ${format}`);
  return value;
}

/* Renderer_Drain in core/gpu/renderer/renderer.h, by number. */
const DRAIN_STATES = ["empty", "more", "waits-for-gpu"] as const satisfies readonly DrainState[];

export function drainState(value: number): DrainState {
  const state = DRAIN_STATES[value];
  if (state === undefined) throw new RangeError(`the renderer's drain returned ${value}`);
  return state;
}

export interface FrameSize {
  readonly width: number;
  readonly height: number;
}

const WIDTH_SHIFT = 16;
const HEIGHT_MASK = 0xffff;

/** Unpacks `_renderer_next_frame_ffi`'s result; null if there is no frame. */
export function frameSize(packed: number): FrameSize | null {
  if (packed === 0) return null;
  return { width: packed >>> WIDTH_SHIFT, height: packed & HEIGHT_MASK };
}

type RendererModuleFactory = (options: { wasmMemory: WebAssembly.Memory }) => Promise<SwitchRendererExports>;

export async function loadRendererModule(memory: WebAssembly.Memory): Promise<SwitchRendererExports> {
  const factory = (await import(/* @vite-ignore */ RENDERER_MODULE_URL)).default as RendererModuleFactory;
  return factory({ wasmMemory: memory });
}
