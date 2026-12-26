/** Unit tests for src/gpu-drain.ts with fake hosts, and bindings/gpu-ring.ts. */
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { test } from "node:test";

import { GPU_RING_HEADER_BYTES, GPU_RING_READ_WORD, GPU_RING_WRITE_WORD } from "../../bindings/gpu-ring.ts";
import { DRAIN_RETRY_MS, startDrain, waitForIdle, waitForQueue, type Drain } from "../../src/gpu-drain.ts";

interface Ring { write: number; read: number; stuck: boolean; pixels?: boolean }

/** Runs the loop with a share of two records per call. Step k's action happens
 * at the k-th await; after the last, it stops. */
async function run(start: Ring, steps: ReadonlyArray<(ring: Ring) => void>): Promise<string[]> {
  const ring = { ...start };
  const events: string[] = [];
  let step = 0;
  let drain: Drain | null = null;
  const advance = async (name: string): Promise<void> => {
    events.push(name);
    await Promise.resolve();
    const action = steps[step];
    step += 1;
    if (action === undefined) drain?.stop();
    else action(ring);
  };
  drain = startDrain({
    readWrite: () => ring.write,
    readRead: () => ring.read,
    drain: () => {
      if (!ring.stuck) ring.read += Math.min(2, ring.write - ring.read);
      if (ring.pixels === true) return "waits-for-gpu";
      return ring.read !== ring.write ? "more" : "empty";
    },
    wakeCore: () => { events.push("wake"); },
    waitForWrite: (observed, timeoutMs) => advance(`wait ${observed} ${timeoutMs}`),
    waitForGpu: () => advance("gpu"),
    yieldToEvents: () => advance("yield"),
  });
  await drain.done;
  return events;
}

const nothing = (): void => undefined;

test("waits on an empty ring without waking the core", async () => {
  assert.deepEqual(await run({ write: 7, read: 7, stuck: false }, []), ["wait 7 undefined"]);
});

test("carries out what comes, wakes the core, and waits again", async () => {
  assert.deepEqual(await run({ write: 0, read: 0, stuck: false }, [(ring) => { ring.write = 2; }]),
    ["wait 0 undefined", "wake", "wait 2 undefined"]);
});

test("gives the event loop a turn between shares", async () => {
  assert.deepEqual(await run({ write: 5, read: 0, stuck: false }, [nothing, nothing]),
    ["wake", "yield", "wake", "yield", "wake", "wait 5 undefined"]);
});

test("records that cannot be carried out are tried again after a while", async () => {
  const events = await run({ write: 2, read: 0, stuck: true }, [nothing, (ring) => { ring.stuck = false; }]);
  assert.deepEqual(events,
    [`wait 2 ${DRAIN_RETRY_MS}`, `wait 2 ${DRAIN_RETRY_MS}`, "wake", "wait 2 undefined"]);
});

test("waits for the GPU when a record needs its pixels, moved or not", async () => {
  const start = { write: 1, read: 0, stuck: false, pixels: true };
  assert.deepEqual(await run(start, [nothing, (ring) => { ring.pixels = false; }]),
    ["wake", "gpu", "gpu", "wait 1 undefined"]);
});

test("waits on the index from before the call, so a late record is not missed", async () => {
  const waits: number[] = [];
  let write = 1;
  const drain: Drain = startDrain({
    readWrite: () => write,
    readRead: () => 1,
    drain: () => { write = 2; return "empty"; }, // one arrives as the call ends
    wakeCore: nothing,
    waitForWrite: async (observed) => { waits.push(observed); await Promise.resolve(); drain.stop(); },
    waitForGpu: () => Promise.resolve(),
    yieldToEvents: () => Promise.resolve(),
  });
  await drain.done;
  assert.deepEqual(waits, [1]);
});

test("waitForQueue nudges the browser until the work is done or fails", async () => {
  for (const isLost of [false, true]) {
    let pauses = 0;
    let nudges = 0;
    let settle = nothing;
    await waitForQueue({
      workDone: () => new Promise<void>((resolve, reject) => {
        settle = isLost ? () => reject(new Error("lost")) : resolve;
      }),
      nudge: () => { nudges += 1; },
      pause: async () => {
        pauses += 1;
        if (pauses === 3) settle();
        await new Promise((resolve) => setImmediate(resolve));
      },
    });
    assert.deepEqual([pauses, nudges], [3, 2]);
  }
});

test("waitForIdle returns at once, after a wake, or at the limit", async () => {
  let time = 0;
  let busyFor = 0;
  const waits: number[] = [];
  const host = {
    isIdle: () => busyFor === 0,
    now: () => time,
    readWake: () => 3,
    waitForWake: async (observed: number, timeoutMs: number) => {
      assert.equal(observed, 3);
      waits.push(timeoutMs);
      await Promise.resolve();
      busyFor -= 1;
      time += 40;
    },
  };
  assert.equal(await waitForIdle(host, 100), true);
  assert.deepEqual(waits, []);
  busyFor = 2;
  assert.equal(await waitForIdle(host, 100), true);
  assert.deepEqual(waits, [100, 60]);
  busyFor = 100;
  assert.equal(await waitForIdle(host, 100), false);
  assert.deepEqual(waits, [100, 60, 100, 60, 20]);
});

test("the ring's words are where the core puts them", () => {
  const read = (path: string): string => readFileSync(new URL(`../../../../core/${path}`, import.meta.url), "utf8");
  const ring = read("gpu/command_stream.h");
  const define = (text: string, name: string): number =>
    Number(new RegExp(`#define ${name} \\(*(?:\\(uint64_t\\)|\\(uint32_t\\))?\\(*(\\d+)`).exec(text)?.[1]);
  assert.equal(GPU_RING_WRITE_WORD * 4, define(ring, "GPU_RING_WRITE_INDEX_OFFSET"));
  assert.equal(GPU_RING_READ_WORD * 4, define(ring, "GPU_RING_READ_INDEX_OFFSET"));
  assert.equal(GPU_RING_HEADER_BYTES, define(read("common/layout.h"), "LAYOUT_GPU_RING_HEADER_BYTES"));
});
