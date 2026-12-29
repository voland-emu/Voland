/**
 * Phase 0 boot sequence (docs/DESIGN.md section 16). The page loads as a
 * black screen with a boot log on the right; once the CPU and GPU workers
 * each report "ready" we dynamically import the Solid shell and fade the
 * boot overlay out. Keeping the Solid runtime out of the boot-critical
 * path means the black screen appears immediately and the UI chunk only
 * loads once the core has actually come up.
 *
 * There is no Audio Worker (§14): an AudioWorkletProcessor takes the sound
 * out of the audio ring itself (audio.ts).
 */

import type { CPUToMainMessage, GPUToMainMessage, MainToCPUMessage, MainToGPUMessage } from "@bindings/protocol";
import { audioRingStatus, audioRingViews } from "@bindings/audio_ring";
import { CONTROL_VT_MS_WORD, controlRegionView, type MemoryLayout } from "@bindings/layout";
import { FRAMEBUFFER_CONSUME_WORD, FRAMEBUFFER_PUBLISH_WORD, framebufferWords } from "@bindings/framebuffer";
import { startAudio, type AudioOutput } from "./audio";
import { detectCapabilities, type PlatformCapabilities } from "./capabilities";
import { STOP_REASON_NAMES, StopReason } from "./driver";
import { publishAudioHook, publishBootMilestone, publishDriverEnd, publishDriverHooks, publishFrameHooks, publishGpuCommands, publishLayoutMilestone } from "./e2e-hooks";
import { startInputCapture, type InputCapture } from "./input-capture";
import { RESULT_OK, type LoadResult } from "./load-error";
import { appendLogLine, setStatus } from "./log";
import { createSharedMemory, TOTAL_MEMORY_PAGES } from "./memory";

/** Shows the canvas instead of the shell, or the shell again (index.html). */
function setGameVisible(visible: boolean): void {
  document.body.classList.toggle("presenting", visible);
  /* Keys go to the program, not to a control of the hidden shell (Chromium
   * drops its focus by itself). */
  if (visible && document.activeElement instanceof HTMLElement) document.activeElement.blur();
}

const WORKER_READY_TIMEOUT_MS = 10_000;

function fatal(reason: string): void {
  setStatus(`fatal: ${reason}`);
  appendLogLine("error", reason);
}

function reportCapabilities(caps: PlatformCapabilities): void {
  const lines: string[] = [];
  (Object.keys(caps) as Array<keyof PlatformCapabilities>).forEach(key => {
    lines.push(`${key}=${caps[key] ? "yes" : "no"}`);
  });
  appendLogLine("debug", `capabilities: ${lines.join(", ")}`);
}

/** Guarded one-time reload so a fresh visit under SW-injected COOP/COEP
 * headers (rather than real server headers) gets a second pass once the
 * Service Worker actually controls the page (§16). */
async function reloadOnceForCrossOriginIsolation(): Promise<boolean> {
  if (sessionStorage.getItem("voland-coi-reload-attempted")) return false;
  sessionStorage.setItem("voland-coi-reload-attempted", "1");
  if ("serviceWorker" in navigator) {
    await navigator.serviceWorker.ready;
  }
  location.reload();
  return true;
}

function allocateSharedMemory(): WebAssembly.Memory | null {
  try {
    return createSharedMemory();
  } catch (e) {
    appendLogLine("error", `WebAssembly.Memory allocation failed: ${(e as Error).message}`);
    return null;
  }
}

function attachWorkerLogRelay<TMessage extends { type: string }>(
  workerName: string,
  worker: Worker,
  readyHandler: (msg: TMessage) => void,
  failHandler: (reason: string) => void,
): void {
  worker.addEventListener("message", (event: MessageEvent<TMessage>) => {
    const msg = event.data;
    if (msg.type === "log") {
      const logMsg = msg as TMessage & { level: "debug" | "info" | "warn" | "error"; message: string };
      appendLogLine(logMsg.level, `${workerName}: ${logMsg.message}`);
      return;
    }
    if (msg.type === "error") {
      const errMsg = msg as TMessage & { message: string };
      appendLogLine("error", `${workerName} error: ${errMsg.message}`);
      failHandler(errMsg.message);
      return;
    }
    readyHandler(msg);
  });
  worker.addEventListener("error", (event: ErrorEvent) => {
    appendLogLine("error", `${workerName} uncaught: ${event.message}`);
    failHandler(event.message || "uncaught worker error");
  });
}

interface BootResult {
  readonly adapterLabel: string;
  readonly cpuBackend:   string;
  readonly guestRamMiB:  number;
  readonly loadProgram:  (file: File) => Promise<LoadResult>;
}

async function boot(): Promise<BootResult | null> {
  appendLogLine("info", "Voland web - Phase 0 skeleton booting");

  if ("serviceWorker" in navigator) {
    // Vite serves sw.ts directly (on-the-fly transform) in dev; the
    // production build emits it as a stable, unhashed sw.js (vite.config.ts).
    const swUrl = import.meta.env.DEV ? "/sw.ts" : "/sw.js";
    try {
      await navigator.serviceWorker.register(swUrl, { type: "module" });
    } catch (e) {
      appendLogLine("warn", `Service Worker registration failed: ${(e as Error).message}`);
    }
  }

  if (!crossOriginIsolated) {
    const reloaded = await reloadOnceForCrossOriginIsolation();
    if (reloaded) return null; // navigation is in flight
    fatal("Cross-origin isolation is not active. Ensure the server sets " +
          "COOP: same-origin and COEP: require-corp (§16).");
    return null;
  }

  const caps = detectCapabilities();
  reportCapabilities(caps);

  if (!caps.webGPU) {
    fatal("WebGPU is not available. Update your browser (WebGPU is Baseline " +
          "since Jan 2026: Chrome/Edge 113+, Safari 26+, Firefox 141+).");
    return null;
  }
  if (!caps.opfs) {
    fatal("Origin Private Filesystem (OPFS) is not available.");
    return null;
  }

  /* ONE memory. Guest RAM and every other shared region live inside it
   * (§4). No separate SharedArrayBuffers. */
  const memory = allocateSharedMemory();
  if (!memory) {
    fatal("Could not allocate emulator memory (~4GiB). Your browser or " +
          "device limits shared memory; use a native build.");
    return null;
  }
  appendLogLine("info", `allocated shared memory: ${TOTAL_MEMORY_PAGES} pages (~4GiB)`);
  publishBootMilestone(memory);

  const canvas = document.getElementById("game") as HTMLCanvasElement | null;
  if (!canvas) {
    fatal("boot: #game canvas missing from index.html");
    return null;
  }
  const offscreen = canvas.transferControlToOffscreen();

  const cpuWorker = new Worker(new URL("../workers/cpu.worker.ts", import.meta.url), { type: "module" });
  const gpuWorker = new Worker(new URL("../workers/gpu.worker.ts", import.meta.url), { type: "module" });

  type Slot = "pending" | "ready" | "failed";
  let cpuSlot: Slot = "pending";
  let gpuSlot: Slot = "pending";

  let cpuBackend:   string | null = null;
  let adapterLabel: string | null = null;
  let layout:       MemoryLayout | null = null;
  let hasPresented = false;
  let input: InputCapture | null = null;
  let audio: Promise<AudioOutput | null> | null = null;
  const pendingLoads: Array<(result: LoadResult) => void> = [];

  function slotGlyph(slot: Slot): string {
    return slot === "ready" ? "ok" : slot === "failed" ? "fail" : "…";
  }
  function updateStatus(): void {
    setStatus([`cpu=${slotGlyph(cpuSlot)}`, `gpu=${slotGlyph(gpuSlot)}`].join(" · "));
  }
  updateStatus();

  const cpuReady = new Promise<void>((resolve) => {
    attachWorkerLogRelay<CPUToMainMessage>("cpu", cpuWorker, msg => {
      if (msg.type === "layout") {
        layout = msg.layout;
        appendLogLine("info", `layout handshake: guestRamBase=0x${layout.guestRamBase.toString(16)}`);
        publishLayoutMilestone(layout.guestRamSize);
        input = startInputCapture(memory, layout);
        audio = startAudio(memory.buffer, layout);
        const ring = audioRingViews(memory.buffer, layout.audioRingBase);
        publishAudioHook(() => audioRingStatus(ring));
        const control = controlRegionView(memory, layout);
        publishDriverHooks(
          () => Atomics.load(control, CONTROL_VT_MS_WORD) >>> 0,
          () => cpuWorker.postMessage({ type: "halt" } satisfies MainToCPUMessage),
        );
        const frames = framebufferWords(memory, layout);
        publishFrameHooks(
          () => ({
            published: Atomics.load(frames, FRAMEBUFFER_PUBLISH_WORD) >>> 0,
            consumed: Atomics.load(frames, FRAMEBUFFER_CONSUME_WORD) >>> 0,
          }),
          () => cpuWorker.postMessage({ type: "test-frame" } satisfies MainToCPUMessage),
        );
        gpuWorker.postMessage(
          { type: "init", canvas: offscreen, memory, layout, layoutPtr: msg.layoutPtr } satisfies MainToGPUMessage,
          [offscreen],
        );
        return;
      }
      if (msg.type === "ready") {
        cpuBackend = `${msg.backendName} v${msg.backendVersion}`;
        appendLogLine("info", `cpu backend: ${cpuBackend}`);
        cpuSlot = "ready";
        updateStatus();
        resolve();
      } else if (msg.type === "load-result") {
        input?.setRunning(msg.code === RESULT_OK);
        if (msg.code === RESULT_OK && hasPresented) setGameVisible(true);
        pendingLoads.shift()?.({ code: msg.code, message: msg.message });
      } else if (msg.type === "gpu-handed-over") {
        gpuWorker.postMessage({ type: "drain" } satisfies MainToGPUMessage);
        appendLogLine("info", "GPU commands run in the gpu worker");
        publishGpuCommands("renderer");
      } else if (msg.type === "halted") {
        appendLogLine("warn", "cpu halted");
        input?.setRunning(false);
        setGameVisible(false);
        publishDriverEnd("halted");
      } else if (msg.type === "stopped") {
        input?.setRunning(false);
        const reason = STOP_REASON_NAMES[msg.reason] ?? `unknown(${msg.reason})`;
        const at = msg.pc !== 0 ? ` at pc=0x${msg.pc.toString(16)}` : "";
        appendLogLine(msg.reason === StopReason.AllExited ? "info" : "error", `guest stopped: ${reason}${at}`);
        setGameVisible(false);
        publishDriverEnd(`stopped:${msg.reason}`);
      }
    }, () => { cpuSlot = "failed"; updateStatus(); resolve(); });
  });

  const gpuReady = new Promise<void>((resolve) => {
    attachWorkerLogRelay<GPUToMainMessage>("gpu", gpuWorker, msg => {
      if (msg.type === "ready") {
        adapterLabel = msg.adapterName ?? "Software/Unknown";
        appendLogLine("info", `gpu adapter: ${adapterLabel}`);
        gpuSlot = "ready";
        updateStatus();
        cpuWorker.postMessage({ type: "gpu-ready" } satisfies MainToCPUMessage);
        resolve();
      } else if (msg.type === "presenting") {
        hasPresented = true;
        setGameVisible(true);
      }
    }, () => { gpuSlot = "failed"; updateStatus(); resolve(); });
  });

  const timeout = new Promise<void>((resolve) => {
    window.setTimeout(() => {
      if (cpuSlot === "pending") { cpuSlot = "failed"; appendLogLine("error", `cpu worker did not report within ${WORKER_READY_TIMEOUT_MS}ms`); }
      if (gpuSlot === "pending") { gpuSlot = "failed"; appendLogLine("error", `gpu worker did not report within ${WORKER_READY_TIMEOUT_MS}ms`); }
      updateStatus();
      resolve();
    }, WORKER_READY_TIMEOUT_MS);
  });

  cpuWorker.postMessage({ type: "init", memory } satisfies MainToCPUMessage);
  appendLogLine("info", "cpu worker posted init message; awaiting layout handshake");

  await Promise.race([Promise.all([cpuReady, gpuReady]), timeout]);

  const loadProgram = (file: File): Promise<LoadResult> =>
    new Promise((resolve) => {
      pendingLoads.push(resolve);
      cpuWorker.postMessage({ type: "load", file } satisfies MainToCPUMessage);
    });

  /* rAF stops in hidden tabs, freezing input writes (§18); auto-pause
   * keeps the policy explicit instead of leaving it as a silent symptom. */
  document.addEventListener("visibilitychange", () => {
    const msg: MainToCPUMessage = { type: document.hidden ? "pause" : "resume" };
    cpuWorker.postMessage(msg);
    void audio?.then((output) => (document.hidden ? output?.suspend() : output?.resume()));
  });

  // TypeScript's control flow analysis doesn't see assignments made inside
  // closures (the "layout" case above), so it treats `layout` as still
  // `null` here; the cast reasserts the declared type.
  const finalLayout = layout as MemoryLayout | null;
  return {
    adapterLabel: adapterLabel ?? "unavailable",
    cpuBackend:   cpuBackend   ?? "unavailable",
    guestRamMiB:  finalLayout ? finalLayout.guestRamSize / (1024 * 1024) : 0,
    loadProgram,
  };
}

boot()
  .then(async result => {
    if (!result) return;
    appendLogLine("info", "core online - mounting Solid shell");
    const { mountShell } = await import("./ui/mount");
    mountShell(result);
  })
  .catch(e => fatal(`unhandled boot error: ${(e as Error).message}`));
