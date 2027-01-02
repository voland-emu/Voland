/**
 * CPU emulation worker (docs/DESIGN.md section 16). Owns the core WASM
 * module instance and drives the guest thread scheduler (§7) one slice at
 * a time through src/driver.ts (§6): started by a successful load, ended
 * by halt or by the core stopping. Lifecycle messages run between slices.
 *
 * Instantiation contract: `cmake --build --preset web` (the interpreter
 * backend, §24) emits `switch_core.js` + `switch_core.wasm` as an
 * EXPORT_ES6 module. The build pipeline is expected to place (copy or
 * symlink) that output at `platform/web/public/core/switch_core.js` so
 * Vite serves it as a static asset, in a production build under a name made
 * from its contents (build-files.ts); that copy step is CI plumbing, not
 * part of this design and not wired up in this repository yet. Until it
 * is, the dynamic import below fails and this worker reports a clear
 * "error" message instead of a fake "ready" - Phase 0's boot path is
 * meant to be exercised honestly, not stubbed into looking alive.
 */

import type { CpuBackendId, SwitchCoreExports } from "@bindings/core";
import { ResultCode } from "@bindings/core";
import { CPU_BACKEND_DISPLAY_NAMES } from "@bindings/core";
import { CORE_BASE_URL } from "@bindings/core-url";
import { CONTROL_WAKE_WORD, controlRegionView, readMemoryLayout } from "@bindings/layout";
import type { CPUToMainMessage, MainToCPUMessage } from "@bindings/protocol";
import { waitForIdle } from "@/gpu-drain";
import { startDriver, type Driver, type DriverEnd, type DriverHost, type SliceCore } from "@/driver";
import { waitForChange } from "@/wait-async";
import { yieldToEvents } from "@/yield";

const self: DedicatedWorkerGlobalScope =
  globalThis as unknown as DedicatedWorkerGlobalScope;

function log(level: "debug" | "info" | "warn" | "error", message: string): void {
  const msg: CPUToMainMessage = { type: "log", level, message };
  self.postMessage(msg);
}

/** Emscripten EXPORT_ES6+MODULARIZE factory shape: a default export that
 * takes an options object (here, the imported WebAssembly.Memory for
 * -sIMPORTED_MEMORY) and resolves to the instantiated module's exports. */
type CoreModuleFactory = (options: { wasmMemory: WebAssembly.Memory }) => Promise<SwitchCoreExports>;

const CORE_MODULE_URL = `${CORE_BASE_URL}switch_core.js`;

async function loadCoreModule(memory: WebAssembly.Memory): Promise<SwitchCoreExports> {
  const factory = (await import(/* @vite-ignore */ CORE_MODULE_URL)).default as CoreModuleFactory;
  return factory({ wasmMemory: memory });
}

let core: SwitchCoreExports | null = null;
let coreMemory: WebAssembly.Memory | null = null;
/* The control region (§6): the wake word (and the core's heartbeat). */
let control: Int32Array | null = null;
let driver: Driver | null = null;

async function init(memory: WebAssembly.Memory): Promise<void> {
  log("info", "cpu.worker initialising");

  try {
    core = await loadCoreModule(memory);
    coreMemory = memory;
  } catch (e) {
    const err: CPUToMainMessage = {
      type: "error",
      message: `failed to load core module from ${CORE_MODULE_URL}: ${e instanceof Error ? e.message : String(e)}. ` +
        `Build it with emcmake cmake -B build-web && cmake --build build-web (docs/DESIGN.md §24), ` +
        `then copy build-web/core/switch_core.{js,wasm} to platform/web/public/core/.`,
    };
    self.postMessage(err);
    return;
  }

  if (core._emulator_create_ffi() === 0) {
    const err: CPUToMainMessage = { type: "error", message: "emulator_create_ffi failed" };
    self.postMessage(err);
    return;
  }

  // Unsigned: the i32 comes back signed for addresses at or above 2 GiB.
  const layoutPtr = core._layout_get_ffi() >>> 0;
  const layout = readMemoryLayout(memory, layoutPtr);
  control = controlRegionView(memory, layout);
  const layoutMsg: CPUToMainMessage = { type: "layout", layout, layoutPtr };
  self.postMessage(layoutMsg);

  const backendId = core._cpu_backend_id_ffi() as CpuBackendId;
  const backendName = CPU_BACKEND_DISPLAY_NAMES[backendId] ?? `unknown(${backendId})`;
  log("info", `guestRamSize=${layout.guestRamSize} bytes, backend=${backendName}`);

  const ready: CPUToMainMessage = {
    type: "ready",
    backendName,
    backendVersion: "1.0.0",
  };
  self.postMessage(ready);
}

/* core/stubs/wasm_entry.c LOAD_ERROR_MESSAGE_BYTES: the size of the buffer
 * emulator_last_error_ffi() points into. */
const LOAD_ERROR_MESSAGE_BYTES = 512;

/* Return codes of Module.volandSource.read (0 = success, as the core's
 * EM_JS voland_source_read expects). */
const SOURCE_READ_OK = 0;
const SOURCE_READ_FAILED = 1;

/* emulator_load_program's `aslr_seed`: 0 disables ASLR (emulator.h). A real
 * seed arrives with the settings UI. */
const ASLR_DISABLED = 0;

const MS_PER_SECOND = 1000;

/** Reads a NUL-terminated C string out of linear memory. */
function readCString(memory: WebAssembly.Memory, ptr: number): string {
  const bytes = new Uint8Array(memory.buffer, ptr, LOAD_ERROR_MESSAGE_BYTES);
  const end = bytes.indexOf(0);
  // Copy out of the shared buffer: TextDecoder rejects SharedArrayBuffer views.
  return new TextDecoder().decode(bytes.slice(0, end < 0 ? bytes.length : end));
}

interface LoadOutcome { readonly code: number; readonly message: string }

function postLoadResult(outcome: LoadOutcome): void {
  const msg: CPUToMainMessage = { type: "load-result", code: outcome.code, message: outcome.message };
  self.postMessage(msg);
}

/** Hands the selected File to the core as a Byte_Source (§15): synchronous
 * FileReaderSync reads of File.slice() copied straight into linear memory.
 * It stays after a successful load, since fsp-srv reads the program's RomFS
 * through it, and goes with the next load. */
function loadProgram(file: File): LoadOutcome {
  if (core === null || coreMemory === null) {
    return { code: ResultCode.InvalidArgument, message: "the core is not running yet" };
  }
  const memory = coreMemory;
  const reader = new FileReaderSync();
  core.volandSource = {
    read: (offset, outPtr, size) => {
      const chunk = reader.readAsArrayBuffer(file.slice(offset, offset + size));
      if (chunk.byteLength !== size) return SOURCE_READ_FAILED;
      new Uint8Array(memory.buffer, outPtr, size).set(new Uint8Array(chunk));
      return SOURCE_READ_OK;
    },
  };
  let loaded = false;
  try {
    const code = core._emulator_load_program_ffi(file.size, ASLR_DISABLED);
    loaded = code === ResultCode.Ok;
    return { code, message: loaded ? "" : readCString(memory, core._emulator_last_error_ffi() >>> 0) };
  } finally {
    if (!loaded) core.volandSource = null;
  }
}

/** Sets the guest's clocks (core/hle/services/time): the core reads no clock
 * itself, and its virtual time stands still while paused. */
function sendWallClock(c: SwitchCoreExports): void {
  c._emulator_set_wall_clock_ffi(Date.now() / MS_PER_SECOND);
}

/* ---- §6 driver host -------------------------------------------------- */

/** Wakes an idle driver: everything that changes what the core would do
 * (pause, resume, halt, load) bumps the wake word after changing it. */
function bumpWake(): void {
  if (control === null) return;
  Atomics.add(control, CONTROL_WAKE_WORD, 1);
  Atomics.notify(control, CONTROL_WAKE_WORD);
}

function postDriverEnd(end: DriverEnd): void {
  const msg: CPUToMainMessage = end.kind === "stopped"
    ? { type: "stopped", reason: end.reason, pc: end.pc }
    : { type: "halted" };
  self.postMessage(msg);
}

/** Starts the slice loop unless it is already running. */
function startDriving(c: SwitchCoreExports, view: Int32Array): void {
  if (driver !== null) return;
  const sliceCore: SliceCore = {
    /* The core also stores the heartbeat (CONTROL_VT_MS_WORD). */
    runSlice: (sliceMs, hostNowMs) => c._emulator_run_slice_ffi(sliceMs, hostNowMs),
    sliceTimeoutMs: () => c._emulator_slice_timeout_ms_ffi() >>> 0,
    sliceStopReason: () => c._emulator_slice_stop_reason_ffi() >>> 0,
    sliceStopPc: () => c._emulator_slice_stop_pc_ffi(),
  };
  const host: DriverHost = {
    now: () => performance.now(),
    yieldToEvents,
    readWake: () => Atomics.load(view, CONTROL_WAKE_WORD),
    waitForWake: (observed, timeoutMs) => waitForChange(view, CONTROL_WAKE_WORD, observed, timeoutMs),
  };
  const started = startDriver(sliceCore, host);
  driver = started;
  started.done.then(
    (end) => {
      driver = null;
      if (!isReplacing) postDriverEnd(end);
    },
    (e: unknown) => {
      driver = null;
      const err: CPUToMainMessage = {
        type: "error",
        message: `driver threw: ${e instanceof Error ? e.message : String(e)}`,
      };
      self.postMessage(err);
    },
  );
}

/* ---- Changing programs (§13) ------------------------------------------ */

/* The renderer has offered to carry out GPU commands, and the core has not
 * agreed yet: it can only do so with no program loaded. */
let isRendererOffered = false;
/* A load has stopped the old program's loop; nobody is told that it ended. */
let isReplacing = false;
/* Loads, hand-overs and halts, one after the other: a load has to wait. */
let queue: Promise<void> = Promise.resolve();

function enqueue(task: () => Promise<void> | void): void {
  queue = queue.then(task).catch((e: unknown) => {
    const err: CPUToMainMessage = {
      type: "error",
      message: `cpu.worker: ${e instanceof Error ? e.message : String(e)}`,
    };
    self.postMessage(err);
  });
}

function handOverGpu(): void {
  if (!isRendererOffered || core === null) return;
  if (core._emulator_set_external_gpu_ffi(1) !== ResultCode.Ok) return; // at the next load
  isRendererOffered = false;
  const msg: CPUToMainMessage = { type: "gpu-handed-over" };
  self.postMessage(msg);
}

/* Far longer than a full ring takes. Past it the GPU worker is gone. */
const GPU_IDLE_LIMIT_MS = 10_000;

/** Ends the old program and starts the new one. In between, the renderer has
 * to finish the old one's GPU commands: they write its memory. */
async function replaceProgram(file: File): Promise<void> {
  const c = core;
  const view = control;
  if (c === null || view === null) {
    postLoadResult({ code: ResultCode.InvalidArgument, message: "the core is not running yet" });
    return;
  }
  const running = driver;
  if (running !== null) {
    isReplacing = true;
    running.halt();
    bumpWake();
    await running.done.catch(() => undefined); // reported by startDriving
    isReplacing = false;
  }
  const isIdle = await waitForIdle({
    isIdle: () => c._emulator_is_gpu_idle_ffi() !== 0,
    now: () => performance.now(),
    readWake: () => Atomics.load(view, CONTROL_WAKE_WORD),
    waitForWake: (observed, timeoutMs) => waitForChange(view, CONTROL_WAKE_WORD, observed, timeoutMs),
  }, GPU_IDLE_LIMIT_MS);
  let outcome: LoadOutcome = {
    code: ResultCode.IoError,
    message: "the GPU worker does not finish the last program's commands; reload the page",
  };
  if (isIdle) {
    c._emulator_unload_program_ffi();
    handOverGpu();
    outcome = loadProgram(file);
  }
  postLoadResult(outcome);
  if (outcome.code === ResultCode.Ok) sendWallClock(c);
  /* After a failure too, if something ran: its loop then reports the end. */
  if (outcome.code === ResultCode.Ok || running !== null) startDriving(c, view);
}

function halt(): void {
  if (driver !== null) {
    /* "halted" is posted when the loop actually ends. */
    driver.halt();
    bumpWake();
    return;
  }
  const halted: CPUToMainMessage = { type: "halted" };
  self.postMessage(halted);
}

self.addEventListener("message", (event: MessageEvent<MainToCPUMessage>) => {
  const msg = event.data;

  if (msg.type === "init") {
    init(msg.memory).catch((e: unknown) => {
      const err: CPUToMainMessage = {
        type: "error",
        message: `init threw: ${e instanceof Error ? e.message : String(e)}`,
      };
      self.postMessage(err);
    });
    return;
  }

  if (msg.type === "load") {
    enqueue(() => replaceProgram(msg.file));
    return;
  }

  if (msg.type === "gpu-ready") {
    isRendererOffered = true;
    enqueue(handOverGpu);
    return;
  }

  if (msg.type === "pause" || msg.type === "resume") {
    if (core === null) return;
    if (msg.type === "pause") core._emulator_pause_ffi();
    else {
      core._emulator_resume_ffi();
      sendWallClock(core);
    }
    bumpWake();
    return;
  }

  if (msg.type === "test-frame") {
    if (core === null || core._emulator_publish_test_frame_ffi() === 0) {
      log("warn", "test frame not published: no core, or both framebuffer slots are taken");
    }
    return;
  }

  if (msg.type === "halt") {
    enqueue(halt);
    return;
  }
});
