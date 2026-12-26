/**
 * The waits around the GPU command ring (docs/DESIGN.md §13):
 *
 *   startDrain    the GPU worker's loop: carries records out as they come
 *   waitForQueue  within that loop: until the GPU has done its work
 *   waitForIdle   the CPU worker's: until the renderer is done with a program
 *
 * Neither blocks its worker. Pure: everything is injected, so
 * tests/unit/gpu-drain.test.ts runs this under Node with fakes. No imports,
 * for the same reason.
 */

/** With records left that could not be carried out (the core has not taken in
 * the completions yet), how long until the next try. Nothing announces it. */
export const DRAIN_RETRY_MS = 1;

/** What a share ended with; bindings/renderer.ts has the renderer's numbers. */
export type DrainState = "empty" | "more" | "waits-for-gpu";

export interface DrainHost {
  /** The ring's write and read indices, as int32. */
  readWrite(): number;
  readRead(): number;
  /** Carries out a limited share. */
  drain(): DrainState;
  /** Wakes the CPU worker, which may be waiting for what was done. */
  wakeCore(): void;
  /** Resolves once the write index differs from `observed`, or after
   * `timeoutMs` (undefined: no timeout). May resolve early. */
  waitForWrite(observed: number, timeoutMs: number | undefined): Promise<void>;
  /** Resolves once the GPU has done what was submitted, or is lost. */
  waitForGpu(): Promise<void>;
  /** One turn of the event loop. */
  yieldToEvents(): Promise<void>;
}

export interface Drain {
  /** Rejects if the host throws; otherwise resolves after stop(). */
  readonly done: Promise<void>;
  /** Ends the loop before its next share. */
  stop(): void;
}

export function startDrain(host: DrainHost): Drain {
  let stopped = false;

  const loop = async (): Promise<void> => {
    while (!stopped) {
      /* Read first: a record that comes during the call changes it. */
      const written = host.readWrite();
      const before = host.readRead();
      const state = host.drain();
      const moved = host.readRead() !== before;
      if (moved) host.wakeCore();
      if (state === "empty") await host.waitForWrite(written, undefined);
      else if (state === "waits-for-gpu") await host.waitForGpu();
      else if (moved) await host.yieldToEvents();
      else await host.waitForWrite(host.readWrite(), DRAIN_RETRY_MS);
    }
  };

  return {
    done: loop(),
    stop: () => {
      stopped = true;
    },
  };
}

/** Between two looks at the GPU. */
export const QUEUE_NUDGE_MS = 1;

export interface QueueHost {
  /** Settles once the GPU has done what was submitted, or is lost. */
  workDone(): Promise<unknown>;
  /** Submits nothing, which makes the browser look at what is done. */
  nudge(): void;
  pause(milliseconds: number): Promise<void>;
}

/** Firefox looks for finished work only every 100 ms, or when something is
 * submitted, and a frame would wait that long for its pixels. */
export async function waitForQueue(host: QueueHost): Promise<void> {
  let isDone = false;
  const finish = (): void => { isDone = true; };
  const done = host.workDone().then(finish, finish);
  while (!isDone) {
    await Promise.race([done, host.pause(QUEUE_NUDGE_MS)]);
    if (!isDone) host.nudge();
  }
}

export interface IdleHost {
  /** Whether the renderer is done with every record. */
  isIdle(): boolean;
  /** Monotonic milliseconds. */
  now(): number;
  /** Current value of the wake word, which wakeCore() changes. */
  readWake(): number;
  waitForWake(observed: number, timeoutMs: number): Promise<void>;
}

/** Resolves to true once the GPU is idle, to false after `limitMs`. */
export async function waitForIdle(host: IdleHost, limitMs: number): Promise<boolean> {
  const deadline = host.now() + limitMs;
  for (;;) {
    const observed = host.readWake();
    if (host.isIdle()) return true;
    const left = deadline - host.now();
    if (left <= 0) return false;
    await host.waitForWake(observed, left);
  }
}
