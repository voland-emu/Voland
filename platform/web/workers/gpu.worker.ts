/**
 * GPU rendering worker (docs/DESIGN.md sections 6 and 16). Receives the
 * transferred OffscreenCanvas plus the shared memory + layout handshake,
 * acquires a WebGPU device, then shows the frames the core publishes into
 * the framebuffer slots: src/presenter.ts is the loop, src/blit-renderer.ts
 * the drawing. The GPU command ring drain and shader translation arrive in
 * Phase 4 (§13).
 */

import {
  FRAMEBUFFER_CONSUME_WORD, FRAMEBUFFER_PUBLISH_WORD, framebufferWords, readFrame, slotOfPublished,
} from "@bindings/framebuffer";
import { CONTROL_WAKE_WORD, controlRegionView, type MemoryLayout } from "@bindings/layout";
import type { GPUToMainMessage, MainToGPUMessage } from "@bindings/protocol";
import { createBlitRenderer, type BlitRenderer } from "@/blit-renderer";
import { startPresenter, type Presenter } from "@/presenter";
import { waitForChange } from "@/wait-async";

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

/** Shows published frames until stopped (§6). */
function present(renderer: BlitRenderer, memory: WebAssembly.Memory, layout: MemoryLayout): Presenter {
  const words = framebufferWords(memory, layout);
  const control = controlRegionView(memory, layout);
  let announced = false;
  return startPresenter({
    readPublish: () => Atomics.load(words, FRAMEBUFFER_PUBLISH_WORD),
    readConsume: () => Atomics.load(words, FRAMEBUFFER_CONSUME_WORD),
    storeConsume: (published) => {
      Atomics.store(words, FRAMEBUFFER_CONSUME_WORD, published);
      Atomics.add(control, CONTROL_WAKE_WORD, 1);
      Atomics.notify(control, CONTROL_WAKE_WORD);
    },
    present: (published) => {
      const frame = readFrame(memory, layout, slotOfPublished(published));
      if (frame === null) {
        log("error", `published frame ${published >>> 0} has invalid metadata; skipped`);
        return;
      }
      renderer.draw(frame);
      if (announced) return;
      announced = true;
      const msg: GPUToMainMessage = { type: "presenting" };
      self.postMessage(msg);
    },
    waitForPublish: (observed) => waitForChange(words, FRAMEBUFFER_PUBLISH_WORD, observed, undefined),
    nextRefresh: () => new Promise((resolve) => { self.requestAnimationFrame(() => resolve()); }),
  });
}

async function init(canvas: OffscreenCanvas, memory: WebAssembly.Memory, layout: MemoryLayout): Promise<void> {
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

  const device = await adapter.requestDevice();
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

  log("info", `WebGPU ready, format=${format}`);
  const ready: GPUToMainMessage = {
    type: "ready",
    adapterName: ((adapter as unknown as { info?: { vendor?: string } }).info?.vendor) ?? null,
  };
  self.postMessage(ready);

  const presenter = present(createBlitRenderer(device, context, canvas, format), memory, layout);
  presenter.done.catch((e: unknown) => {
    postError(`presenting stopped: ${e instanceof Error ? e.message : String(e)}`);
  });
  device.addEventListener("uncapturederror", (event) => {
    log("error", `WebGPU: ${event.error.message}`);
  });
  const lost = await device.lost;
  presenter.stop();
  postError(`WebGPU device lost (${lost.reason}): ${lost.message}`);
}

self.addEventListener("message", (event: MessageEvent<MainToGPUMessage>) => {
  if (event.data.type === "init") {
    init(event.data.canvas, event.data.memory, event.data.layout).catch((e: unknown) => {
      postError(`init threw: ${e instanceof Error ? e.message : String(e)}`);
    });
  }
});
