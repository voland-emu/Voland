/**
 * Typed message protocol between the main thread and the workers. See
 * docs/DESIGN.md section 16 ("Worker message protocol - lifecycle only").
 * Per-frame data (input, frames, audio, GPU commands) never travels over
 * postMessage - it lives in the single shared WebAssembly.Memory (§4) and
 * is addressed through MemoryLayout offsets. Phase 0 ships the minimum
 * lifecycle surface: init + log plumbing + halt. Loading games, gamepad
 * input, and save-state messages arrive in later phases.
 */
import type { MemoryLayout } from "./layout";

export type LogLevel = "trace" | "debug" | "info" | "warn" | "error";

export type MainToCPUMessage =
  | { readonly type: "init"; readonly memory: WebAssembly.Memory }
  | { readonly type: "load"; readonly file: File } // lifecycle: a File handle, never file bytes
  | { readonly type: "pause" }
  | { readonly type: "resume" }
  | { readonly type: "halt" }
  | { readonly type: "gpu-ready" } // the renderer can carry out GPU commands (§13)
  | { readonly type: "test-frame" }; // diagnostic, one-shot: the frame itself goes through the §6 slots

export type CPUToMainMessage =
  /* layoutPtr: where the core keeps the struct, for the renderer module. */
  | { readonly type: "layout"; readonly layout: MemoryLayout; readonly layoutPtr: number }
  | { readonly type: "ready"; readonly backendName: string; readonly backendVersion: string }
  | { readonly type: "log"; readonly level: LogLevel; readonly message: string }
  | { readonly type: "halted" }
  /* From now on the core leaves the GPU command ring to the renderer. */
  | { readonly type: "gpu-handed-over" }
  /* The driver ended because the core stopped (§6): reason is a StopReason
   * (src/driver.ts), pc the stopping thread's PC or 0. */
  | { readonly type: "stopped"; readonly reason: number; readonly pc: number }
  | { readonly type: "load-result"; readonly code: number; readonly message: string }
  | { readonly type: "error"; readonly message: string };

export type MainToGPUMessage =
  | {
      readonly type: "init";
      readonly canvas: OffscreenCanvas;
      readonly memory: WebAssembly.Memory;
      readonly layout: MemoryLayout;
      readonly layoutPtr: number;
    }
  | { readonly type: "drain" } // once, after "gpu-handed-over": the command ring is the renderer's
  | { readonly type: "resize"; readonly width: number; readonly height: number };

export type GPUToMainMessage =
  | { readonly type: "ready"; readonly adapterName: string | null }
  | { readonly type: "presenting" } // once: the first frame is on the canvas
  | { readonly type: "log"; readonly level: LogLevel; readonly message: string }
  | { readonly type: "error"; readonly message: string };
