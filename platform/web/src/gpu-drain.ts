/**
 * The two waits around the GPU command ring (docs/DESIGN.md §13):
 *
 *   startDrain    the GPU worker's loop: carries records out as they come
 *   waitForIdle   the CPU worker's: until the renderer is done with a program
 *
 * Neither blocks its worker. Pure: everything is injected, so
 * tests/unit/gpu-drain.test.ts runs this under Node with fakes. No imports,
 * for the same reason.
 */

/** With records left that could not be carried out (the core has not taken in
 * the completions yet), how long until the next try. Nothing announces it. */
export const DRAIN_RETRY_MS = 1;

export interface DrainHost {
  /** The ring's write and read indices, as int32. */
  readWrite(): number;
  readRead(): number;
  /** Carries out a limited share. True if records are left. */
  drain(): boolean;
  /** Wakes the CPU worker, which may be waiting for what was done. */
  wakeCore(): void;
  /** Resolves once the write index differs from `observed`, or after
   * `timeoutMs` (undefined: no timeout). May resolve early. */
  waitForWrite(observed: number, timeoutMs: number | undefined): Promise<void>;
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
      const isMore = host.drain();
      const moved = host.readRead() !== before;
      if (moved) host.wakeCore();
      if (!isMore) await host.waitForWrite(written, undefined);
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
