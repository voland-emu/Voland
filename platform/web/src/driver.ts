/**
 * The CPU worker's scheduler driver (docs/DESIGN.md §6, §7). Runs the core
 * one slice at a time and never blocks the worker:
 *
 *   RUNNING  the slice was spent: yield one macrotask (a MessageChannel
 *            round trip; setTimeout clamps to 4 ms) so lifecycle messages
 *            run between slices, then go again.
 *   IDLE     nothing can run until timeoutMs or a host wake: await
 *            Atomics.waitAsync on the control region's wake word.
 *   STOPPED  a thread faulted or halted, or none is left: report and end.
 *
 * The wake word is read *before* each slice, so a wake that lands while a
 * slice runs makes the following wait return at once instead of being
 * lost. Pause and resume live in the core (emulator_pause/resume): a
 * paused core reports IDLE forever, and the handler that paused or
 * resumed it bumps the wake word.
 *
 * Pure: the core and the host (clock, yield, wake word) are injected, so
 * tests/unit/driver.test.ts runs this under Node with fakes. No imports,
 * for the same reason.
 */

/* Scheduler_Slice_Kind, core/hle/kernel/scheduler.h. */
export const SliceKind = { Running: 0, Idle: 1, Stopped: 2 } as const;

/* Scheduler_Stop_Reason, core/hle/kernel/scheduler.h. */
export const StopReason = { None: 0, Fault: 1, Halt: 2, Breakpoint: 3, AllExited: 4 } as const;

export const STOP_REASON_NAMES: Readonly<Record<number, string>> = {
  [StopReason.None]: "none",
  [StopReason.Fault]: "fault",
  [StopReason.Halt]: "halt",
  [StopReason.Breakpoint]: "breakpoint",
  [StopReason.AllExited]: "all threads exited",
};

/* SCHEDULER_SLICE_WAIT_FOREVER (UINT32_MAX), read unsigned. */
export const WAIT_FOREVER = 0xffff_ffff;

/* Slice length, in virtual milliseconds. A slice is measured in virtual
 * time (the core cannot read a clock), so the driver steers its length
 * toward TARGET_SLICE_WALL_MS of real time: short enough that pause, halt
 * and loads are handled promptly, long enough that the per-slice yield
 * stays cheap. */
export const INITIAL_SLICE_MS = 4;
export const MIN_SLICE_MS = 1;
export const MAX_SLICE_MS = 16;
export const TARGET_SLICE_WALL_MS = 4;
/* At most this factor of change per slice, so one slow slice (a GC pause,
 * a tab switch) cannot swing the length from one bound to the other. */
const MAX_SLICE_STEP = 2;
/* Wall times below this are timer noise, not a fast slice. */
const MIN_MEASURED_WALL_MS = 0.25;

/** Next slice length after a RUNNING slice of `sliceMs` took `wallMs`. */
export function nextSliceMs(sliceMs: number, wallMs: number): number {
  const measured = Math.max(wallMs, MIN_MEASURED_WALL_MS);
  const ideal = (sliceMs * TARGET_SLICE_WALL_MS) / measured;
  const stepped = Math.min(Math.max(ideal, sliceMs / MAX_SLICE_STEP), sliceMs * MAX_SLICE_STEP);
  return Math.min(Math.max(Math.round(stepped), MIN_SLICE_MS), MAX_SLICE_MS);
}

/** The core's slice FFI (core/stubs/wasm_entry.c). */
export interface SliceCore {
  /** Runs one slice; returns a SliceKind. hostNowMs is performance.now(). */
  runSlice(sliceMs: number, hostNowMs: number): number;
  /** IDLE: milliseconds to wait, WAIT_FOREVER for none (already unsigned). */
  sliceTimeoutMs(): number;
  /** STOPPED: a StopReason. */
  sliceStopReason(): number;
  /** STOPPED by a thread: its PC, else 0. */
  sliceStopPc(): number;
}

/** What the driver needs from the worker. */
export interface DriverHost {
  /** Monotonic milliseconds (performance.now()). */
  now(): number;
  /** One macrotask, so queued messages run. */
  yieldToEvents(): Promise<void>;
  /** Current value of the wake word. */
  readWake(): number;
  /** Resolves once the wake word differs from `observed`, or after
   * `timeoutMs` (undefined: no timeout). May resolve early. */
  waitForWake(observed: number, timeoutMs: number | undefined): Promise<void>;
}

export type DriverEnd =
  | { readonly kind: "halted" }
  | { readonly kind: "stopped"; readonly reason: number; readonly pc: number };

export interface Driver {
  /** Resolves when the loop ends: halted, or the core stopped. */
  readonly done: Promise<DriverEnd>;
  /** Ends the loop before its next slice. The caller bumps the wake word
   * so an idle wait notices. */
  halt(): void;
  /** Slices run so far (diagnostics and the e2e hook). */
  slices(): number;
}

/** Starts the loop. It runs until halt() or a STOPPED slice. */
export function startDriver(core: SliceCore, host: DriverHost): Driver {
  let halted = false;
  let slices = 0;

  const loop = async (): Promise<DriverEnd> => {
    let sliceMs = INITIAL_SLICE_MS;
    while (!halted) {
      const observed = host.readWake();
      const started = host.now();
      const kind = core.runSlice(sliceMs, started);
      slices += 1;
      if (kind === SliceKind.Running) {
        sliceMs = nextSliceMs(sliceMs, host.now() - started);
        await host.yieldToEvents();
      } else if (kind === SliceKind.Idle) {
        const timeout = core.sliceTimeoutMs();
        await host.waitForWake(observed, timeout === WAIT_FOREVER ? undefined : timeout);
      } else {
        /* STOPPED, or a kind this build does not know: either way nothing
         * more will run. */
        const reason = kind === SliceKind.Stopped ? core.sliceStopReason() : StopReason.None;
        return { kind: "stopped", reason, pc: core.sliceStopPc() };
      }
    }
    return { kind: "halted" };
  };

  return {
    done: loop(),
    halt: () => {
      halted = true;
    },
    slices: () => slices,
  };
}
