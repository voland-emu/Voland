/**
 * src/driver.ts: the CPU worker's slice loop (§6), driven by a scripted
 * fake core and a fake host (clock, yield, wake word) under Node.
 */
import assert from "node:assert/strict";
import { test } from "node:test";

import {
  INITIAL_SLICE_MS,
  MAX_SLICE_MS,
  MIN_SLICE_MS,
  SliceKind,
  StopReason,
  TARGET_SLICE_WALL_MS,
  WAIT_FOREVER,
  nextSliceMs,
  startDriver,
  type DriverHost,
  type SliceCore,
} from "../../src/driver.ts";

interface ScriptedSlice {
  readonly kind: number;
  readonly timeoutMs?: number;
  readonly stopReason?: number;
  readonly stopPc?: number;
  /** Wall milliseconds the slice takes on the fake clock. */
  readonly wallMs?: number;
  /** Runs while the slice runs (e.g. a wake arriving mid-slice). */
  readonly during?: () => void;
}

interface Fake {
  readonly core: SliceCore;
  readonly host: DriverHost;
  readonly sliceArgs: number[][];
  readonly waits: Array<{ observed: number; timeoutMs: number | undefined }>;
  yields: number;
  wake: number;
  /** Resolves the pending wait, as Atomics.notify would. */
  bump(): void;
}

function fake(script: readonly ScriptedSlice[]): Fake {
  let clock = 1000;
  let next = 0;
  let current: ScriptedSlice | undefined;
  let release: (() => void) | null = null;
  const state: Fake = {
    sliceArgs: [],
    waits: [],
    yields: 0,
    wake: 0,
    bump: () => {
      state.wake += 1;
      const r = release;
      release = null;
      r?.();
    },
    core: {
      runSlice: (sliceMs, hostNowMs) => {
        state.sliceArgs.push([sliceMs, hostNowMs]);
        current = script[next];
        next += 1;
        if (current === undefined) throw new Error("script exhausted");
        current.during?.();
        clock += current.wallMs ?? 1;
        return current.kind;
      },
      sliceTimeoutMs: () => current?.timeoutMs ?? 0,
      sliceStopReason: () => current?.stopReason ?? StopReason.None,
      sliceStopPc: () => current?.stopPc ?? 0,
    },
    host: {
      now: () => clock,
      yieldToEvents: () => {
        state.yields += 1;
        return Promise.resolve();
      },
      readWake: () => state.wake,
      waitForWake: (observed, timeoutMs) => {
        state.waits.push({ observed, timeoutMs });
        /* Like Atomics.waitAsync: a stale value returns at once, a finite
         * timeout elapses, otherwise wait for bump(). */
        if (observed !== state.wake || timeoutMs !== undefined) return Promise.resolve();
        return new Promise<void>((resolve) => {
          release = resolve;
        });
      },
    },
  };
  return state;
}

const RUN: ScriptedSlice = { kind: SliceKind.Running, wallMs: TARGET_SLICE_WALL_MS };

test("running slices yield to the event loop, then a stop ends the loop with its reason and pc", async () => {
  const f = fake([RUN, RUN, { kind: SliceKind.Stopped, stopReason: StopReason.Fault, stopPc: 0x8000088 }]);
  const driver = startDriver(f.core, f.host);
  const end = await driver.done;
  assert.deepEqual(end, { kind: "stopped", reason: StopReason.Fault, pc: 0x8000088 });
  assert.equal(f.yields, 2);
  assert.equal(f.sliceArgs.length, 3);
  assert.equal(driver.slices(), 3);
  assert.equal(f.sliceArgs[0]?.[0], INITIAL_SLICE_MS);
  /* Each slice is told the host time it started at. */
  assert.equal(f.sliceArgs[0]?.[1], 1000);
  assert.equal(f.sliceArgs[1]?.[1], 1000 + TARGET_SLICE_WALL_MS);
});

test("an idle slice waits on the wake word with its timeout", async () => {
  const f = fake([
    { kind: SliceKind.Idle, timeoutMs: 7 },
    { kind: SliceKind.Idle, timeoutMs: WAIT_FOREVER },
    { kind: SliceKind.Stopped, stopReason: StopReason.AllExited },
  ]);
  const driver = startDriver(f.core, f.host);
  await new Promise((resolve) => setImmediate(resolve));
  assert.deepEqual(f.waits, [
    { observed: 0, timeoutMs: 7 },
    { observed: 0, timeoutMs: undefined }, /* WAIT_FOREVER: no timeout */
  ]);
  assert.equal(f.sliceArgs.length, 2); /* still waiting, nothing spins */
  f.bump();
  const end = await driver.done;
  assert.deepEqual(end, { kind: "stopped", reason: StopReason.AllExited, pc: 0 });
  assert.equal(f.yields, 0);
});

test("a wake during a slice is not lost: the wait compares against the value read before it", async () => {
  const f = fake([
    { kind: SliceKind.Idle, timeoutMs: WAIT_FOREVER, during: () => f.bump() },
    { kind: SliceKind.Stopped, stopReason: StopReason.Halt },
  ]);
  const end = await startDriver(f.core, f.host).done;
  assert.equal(end.kind, "stopped");
  assert.deepEqual(f.waits, [{ observed: 0, timeoutMs: undefined }]);
});

test("halt ends an idle wait and runs no further slice", async () => {
  const f = fake([{ kind: SliceKind.Idle, timeoutMs: WAIT_FOREVER }]);
  const driver = startDriver(f.core, f.host);
  await new Promise((resolve) => setImmediate(resolve));
  driver.halt();
  f.bump(); /* the worker bumps the wake word after halting */
  assert.deepEqual(await driver.done, { kind: "halted" });
  assert.equal(f.sliceArgs.length, 1);
});

test("halt between running slices ends the loop at the next check", async () => {
  const f = fake([RUN, RUN, RUN]);
  const driver = startDriver(f.core, f.host);
  driver.halt(); /* the first slice ran synchronously; the yield is pending */
  assert.deepEqual(await driver.done, { kind: "halted" });
  assert.equal(f.sliceArgs.length, 1);
});

test("an unknown slice kind stops the loop rather than spinning", async () => {
  const f = fake([{ kind: 7, stopReason: StopReason.Fault }]);
  assert.deepEqual(await startDriver(f.core, f.host).done, { kind: "stopped", reason: StopReason.None, pc: 0 });
});

test("slow slices shorten and fast slices lengthen the next slice, within bounds", async () => {
  const slow: ScriptedSlice = { kind: SliceKind.Running, wallMs: 4 * TARGET_SLICE_WALL_MS };
  const f = fake([slow, slow, slow, slow, { kind: SliceKind.Stopped }]);
  await startDriver(f.core, f.host).done;
  assert.deepEqual(f.sliceArgs.map(([ms]) => ms), [4, 2, 1, 1, 1]);

  const quick: ScriptedSlice = { kind: SliceKind.Running, wallMs: TARGET_SLICE_WALL_MS / 4 };
  const g = fake([quick, quick, quick, quick, { kind: SliceKind.Stopped }]);
  await startDriver(g.core, g.host).done;
  assert.deepEqual(g.sliceArgs.map(([ms]) => ms), [4, 8, 16, 16, 16]);
});

test("nextSliceMs: on target keeps the length, steps are capped, bounds hold, noise is floored", () => {
  assert.equal(nextSliceMs(4, TARGET_SLICE_WALL_MS), 4);
  assert.equal(nextSliceMs(8, TARGET_SLICE_WALL_MS * 2), 4);
  assert.equal(nextSliceMs(4, TARGET_SLICE_WALL_MS * 100), 2); /* at most halved */
  assert.equal(nextSliceMs(4, 0), 8);                          /* at most doubled */
  assert.equal(nextSliceMs(MAX_SLICE_MS, 0), MAX_SLICE_MS);
  assert.equal(nextSliceMs(MIN_SLICE_MS, 1000), MIN_SLICE_MS);
  assert.equal(nextSliceMs(1, 0.01), 2);
});
