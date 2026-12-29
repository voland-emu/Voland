/**
 * Test-only hook for the Playwright boot e2e (e2e/boot.spec.ts, CLAUDE.md's
 * `npm run e2e`). Exposes the boot milestones the e2e spec asserts:
 * crossOriginIsolated and the full shared-memory allocation succeeding
 * (pre-wasm, so they hold without the compiled core), then the guest RAM
 * size the core reported in the layout handshake (needs the core).
 * Not a general debugging API: see docs/DESIGN.md §23 for that (Phase 6+,
 * window.__VOLAND_MEMORY__ / __VOLAND_TRACE_METADATA__).
 */

import type { AudioRingStatus } from "@bindings/audio_ring";

export interface VolandE2EBootMilestone {
  readonly crossOriginIsolated: boolean;
  readonly allocatedMemoryBytes: number;
  /** Set once the CPU worker's layout handshake arrives (§16). */
  readonly guestRamBytes?: number;
  /** §6 driver: the guest's virtual time in ms, read from the control
   * region's heartbeat word in shared memory (no postMessage). */
  readonly guestVtMs?: () => number;
  /** Sends the CPU worker a lifecycle "halt", as a UI would. */
  readonly haltCpu?: () => void;
  /** §6 framebuffer slots: the counters, read from shared memory. */
  readonly frameCounters?: () => { readonly published: number; readonly consumed: number };
  /** Asks the core for one diagnostic frame. */
  readonly publishTestFrame?: () => void;
  /** §14 audio ring: its header, read from shared memory. */
  readonly audioRing?: () => AudioRingStatus;
  /** How the driver last ended: "halted", or "stopped:<reason>". */
  readonly driverEnd?: string;
  /** "renderer" once the GPU worker carries out the GPU commands (§13); the
   * core does it before, and without an adapter. */
  readonly gpuCommands?: "renderer";
}

declare global {
  interface Window {
    __VOLAND_E2E__?: VolandE2EBootMilestone;
  }
}

export function publishBootMilestone(memory: WebAssembly.Memory): void {
  window.__VOLAND_E2E__ = {
    crossOriginIsolated: typeof crossOriginIsolated === "boolean" ? crossOriginIsolated : false,
    allocatedMemoryBytes: memory.buffer.byteLength,
  };
}

export function publishLayoutMilestone(guestRamBytes: number): void {
  const boot = window.__VOLAND_E2E__;
  if (!boot) return;
  window.__VOLAND_E2E__ = { ...boot, guestRamBytes };
}

export function publishDriverHooks(guestVtMs: () => number, haltCpu: () => void): void {
  const boot = window.__VOLAND_E2E__;
  if (!boot) return;
  window.__VOLAND_E2E__ = { ...boot, guestVtMs, haltCpu };
}

export function publishFrameHooks(
  frameCounters: () => { readonly published: number; readonly consumed: number },
  publishTestFrame: () => void,
): void {
  const boot = window.__VOLAND_E2E__;
  if (!boot) return;
  window.__VOLAND_E2E__ = { ...boot, frameCounters, publishTestFrame };
}

export function publishAudioHook(audioRing: () => AudioRingStatus): void {
  const boot = window.__VOLAND_E2E__;
  if (!boot) return;
  window.__VOLAND_E2E__ = { ...boot, audioRing };
}

export function publishGpuCommands(gpuCommands: "renderer"): void {
  const boot = window.__VOLAND_E2E__;
  if (!boot) return;
  window.__VOLAND_E2E__ = { ...boot, gpuCommands };
}

export function publishDriverEnd(driverEnd: string): void {
  const boot = window.__VOLAND_E2E__;
  if (!boot) return;
  window.__VOLAND_E2E__ = { ...boot, driverEnd };
}
