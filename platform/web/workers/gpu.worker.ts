/**
 * GPU rendering worker (docs/DESIGN.md sections 6, 13 and 16). Receives the
 * transferred OffscreenCanvas plus the shared memory + layout handshake,
 * acquires a WebGPU device, and loads the renderer: a second C module in the
 * core's memory (bindings/renderer.ts), which shows the frames the core
 * publishes into the framebuffer slots (src/presenter.ts is the loop) and,
 * once the core has handed it over, carries out the GPU command ring, draws
 * included (src/gpu-drain.ts).
 */

import { ResultCode } from "@bindings/core";
import { FRAMEBUFFER_CONSUME_WORD, FRAMEBUFFER_PUBLISH_WORD, framebufferWords } from "@bindings/framebuffer";
import { GPU_RING_READ_WORD, GPU_RING_WRITE_WORD, gpuRingWords } from "@bindings/gpu-ring";
import { CONTROL_WAKE_WORD, controlRegionView, type MemoryLayout } from "@bindings/layout";
import type { GPUToMainMessage, MainToGPUMessage } from "@bindings/protocol";
import {
  drainState, frameSize, loadRendererModule, RENDERER_MODULE_URL, textureFormatNumber, type SwitchRendererExports,
} from "@bindings/renderer";
import { startDrain, waitForQueue } from "@/gpu-drain";
import { startPresenter, type Presenter } from "@/presenter";
import { waitForChange } from "@/wait-async";
import { yieldToEvents } from "@/yield";

const self: DedicatedWorkerGlobalScope =
  globalThis as unknown as DedicatedWorkerGlobalScope;

function log(level: "debug" | "info" | "warn" | "error", message: string): void {
  const msg: GPUToMainMessage = { type: "log", level, message };
  self.postMessage(msg);
}

function postError(message: string): void {
  const msg: GPUToMainMessage = { type: "error", message };
  self.postMessage(msg);
}

/** Wakes the CPU worker if it is idle (§6). */
function wakeCore(control: Int32Array): void {
  Atomics.add(control, CONTROL_WAKE_WORD, 1);
  Atomics.notify(control, CONTROL_WAKE_WORD);
}

/** Set once the renderer runs; the "drain" message calls it. */
let startDraining: (() => void) | null = null;

/** Carries out GPU commands from now on. It goes on when the device is lost:
 * draws are then skipped, and the program waits for the rest. */
function drainRing(
  renderer: SwitchRendererExports, device: GPUDevice, memory: WebAssembly.Memory, layout: MemoryLayout,
): void {
  const ring = gpuRingWords(memory, layout);
  const control = controlRegionView(memory, layout);
  startDrain({
    readWrite: () => Atomics.load(ring, GPU_RING_WRITE_WORD),
    readRead: () => Atomics.load(ring, GPU_RING_READ_WORD),
    drain: () => drainState(renderer._renderer_drain_ffi()),
    wakeCore: () => wakeCore(control),
    waitForWrite: (observed, timeoutMs) => waitForChange(ring, GPU_RING_WRITE_WORD, observed, timeoutMs),
    // Its own callbacks have run by then or will in the next turn.
    waitForGpu: async () => {
      await waitForQueue({
        workDone: () => device.queue.onSubmittedWorkDone(),
        nudge: () => device.queue.submit([]),
        pause: (milliseconds) => new Promise((resolve) => { setTimeout(resolve, milliseconds); }),
      });
      await yieldToEvents();
    },
    yieldToEvents,
  }).done.catch((e: unknown) => {
    postError(`GPU commands stopped: ${e instanceof Error ? e.message : String(e)}`);
  });
}

/** Shows published frames until stopped (§6). */
function present(
  renderer: SwitchRendererExports, context: GPUCanvasContext, canvas: OffscreenCanvas,
  memory: WebAssembly.Memory, layout: MemoryLayout,
): Presenter {
  const words = framebufferWords(memory, layout);
  const control = controlRegionView(memory, layout);
  let announced = false;

  /** Draws the newest frame, if there is one. The canvas takes the frame's
   * size, so texels map 1:1 to canvas pixels and the page scales it
   * (index.html, `object-fit: contain`). */
  const draw = (): void => {
    const size = frameSize(renderer._renderer_next_frame_ffi());
    if (size === null) return;
    // Setting a canvas's size, even to what it is, throws its picture away.
    if (canvas.width !== size.width) canvas.width = size.width;
    if (canvas.height !== size.height) canvas.height = size.height;
    const view = renderer.WebGPU.importJsTextureView(context.getCurrentTexture().createView());
    if (renderer._renderer_draw_frame_ffi(view) !== ResultCode.Ok || announced) return;
    announced = true;
    const msg: GPUToMainMessage = { type: "presenting" };
    self.postMessage(msg);
  };

  return startPresenter({
    readPublish: () => Atomics.load(words, FRAMEBUFFER_PUBLISH_WORD),
    readConsume: () => Atomics.load(words, FRAMEBUFFER_CONSUME_WORD),
    present: () => {
      draw();
      wakeCore(control);
    },
    waitForPublish: (observed) => waitForChange(words, FRAMEBUFFER_PUBLISH_WORD, observed, undefined),
    nextRefresh: () => new Promise((resolve) => { self.requestAnimationFrame(() => resolve()); }),
  });
}

async function init(
  canvas: OffscreenCanvas, memory: WebAssembly.Memory, layout: MemoryLayout, layoutPtr: number,
): Promise<void> {
  log("debug", `layout handshake: framebufferSlotBase=0x${layout.framebufferSlotBase.toString(16)}`);

  if (!("gpu" in navigator)) {
    postError("WebGPU unavailable inside worker");
    return;
  }

  const gpu = (navigator as Navigator & { gpu: GPU }).gpu;
  const adapter = await gpu.requestAdapter();
  if (!adapter) {
    postError("requestAdapter() returned null");
    return;
  }

  // For the guest's textures; draws that need it are skipped without it.
  const wanted: readonly GPUFeatureName[] = ["texture-compression-bc"];
  const device = await adapter.requestDevice({
    requiredFeatures: wanted.filter((feature) => adapter.features.has(feature)),
  });
  const context = canvas.getContext("webgpu") as GPUCanvasContext | null;
  if (!context) {
    postError("getContext('webgpu') returned null");
    return;
  }

  const format = gpu.getPreferredCanvasFormat();
  context.configure({ device, format, alphaMode: "opaque" });

  const encoder = device.createCommandEncoder();
  const pass = encoder.beginRenderPass({
    colorAttachments: [{
      view:       context.getCurrentTexture().createView(),
      clearValue: { r: 0.04, g: 0.04, b: 0.06, a: 1 },
      loadOp:     "clear",
      storeOp:    "store",
    }],
  });
  pass.end();
  device.queue.submit([encoder.finish()]);

  // Before the renderer exists: its shader or pipeline may be refused.
  device.addEventListener("uncapturederror", (event) => {
    log("error", `WebGPU: ${event.error.message}`);
  });

  let renderer: SwitchRendererExports;
  try {
    renderer = await loadRendererModule(memory);
  } catch (e) {
    postError(`failed to load the renderer from ${RENDERER_MODULE_URL}: ${e instanceof Error ? e.message : String(e)}. ` +
      "The web build writes it next to switch_core.js (docs/DESIGN.md §24).");
    return;
  }
  const created = renderer._renderer_create_ffi(
    layoutPtr, renderer.WebGPU.importJsDevice(device), textureFormatNumber(format), 1,
  );
  if (created !== ResultCode.Ok) {
    postError(`the renderer did not start: result ${created}`);
    return;
  }

  log("info", `WebGPU ready, format=${format}, renderer heap left=${renderer._renderer_heap_left_ffi()} bytes`);
  startDraining = () => drainRing(renderer, device, memory, layout);
  const ready: GPUToMainMessage = {
    type: "ready",
    adapterName: ((adapter as unknown as { info?: { vendor?: string } }).info?.vendor) ?? null,
  };
  self.postMessage(ready);

  const presenter = present(renderer, context, canvas, memory, layout);
  presenter.done.catch((e: unknown) => {
    postError(`presenting stopped: ${e instanceof Error ? e.message : String(e)}`);
  });
  const lost = await device.lost;
  presenter.stop();
  postError(`WebGPU device lost (${lost.reason}): ${lost.message}`);
}

self.addEventListener("message", (event: MessageEvent<MainToGPUMessage>) => {
  if (event.data.type === "init") {
    const { canvas, memory, layout, layoutPtr } = event.data;
    init(canvas, memory, layout, layoutPtr).catch((e: unknown) => {
      postError(`init threw: ${e instanceof Error ? e.message : String(e)}`);
    });
    return;
  }
  if (event.data.type === "drain") {
    startDraining?.();
    startDraining = null;
  }
});
