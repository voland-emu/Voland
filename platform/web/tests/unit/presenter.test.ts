/** Unit tests for src/presenter.ts, the §6 consumer loop, with a fake host. */
import assert from "node:assert/strict";
import { test } from "node:test";

import { startPresenter, type Presenter, type PresenterHost } from "../../src/presenter.ts";

/** Runs the loop against a script: step k's action happens at the k-th
 * await (a wait for a frame or for a refresh); after the last, it stops. */
async function run(steps: ReadonlyArray<(publish: (count: number) => void) => void>, start = 0): Promise<string[]> {
  const events: string[] = [];
  let publish = start;
  let consume = start;
  let step = 0;
  let presenter: Presenter | null = null;
  const advance = async (name: string): Promise<void> => {
    events.push(name);
    await Promise.resolve();
    const action = steps[step];
    step += 1;
    if (action === undefined) presenter?.stop();
    else action((count) => { publish = (publish + count) | 0; });
  };
  const host: PresenterHost = {
    readPublish: () => publish,
    readConsume: () => consume,
    storeConsume: (published) => { consume = published; events.push(`consume ${published}`); },
    present: (published) => { events.push(`present ${published}`); },
    waitForPublish: () => advance("wait"),
    nextRefresh: () => advance("refresh"),
  };
  presenter = startPresenter(host);
  await presenter.done;
  return events;
}

test("waits, presents a published frame, then frees its slot", async () => {
  const events = await run([(publish) => publish(1), () => undefined]);
  assert.deepEqual(events, ["wait", "present 1", "consume 1", "refresh", "wait"]);
});

test("shows only the newest frame, once, when several were published", async () => {
  const events = await run([(publish) => publish(2), () => undefined]);
  assert.deepEqual(events, ["wait", "present 2", "consume 2", "refresh", "wait"]);
});

test("a frame published while waiting for the refresh is shown next", async () => {
  const events = await run([(publish) => publish(1), (publish) => publish(1), () => undefined]);
  assert.deepEqual(events, ["wait", "present 1", "consume 1", "refresh", "present 2", "consume 2", "refresh", "wait"]);
});

test("an early wake with nothing published goes back to waiting", async () => {
  assert.deepEqual(await run([() => undefined]), ["wait", "wait"]);
});

test("keeps going across the counter's sign change and wrap", async () => {
  assert.deepEqual(await run([(publish) => publish(1), () => undefined], 0x7fffffff),
    ["wait", "present -2147483648", "consume -2147483648", "refresh", "wait"]);
  assert.deepEqual(await run([(publish) => publish(1), () => undefined], -1),
    ["wait", "present 0", "consume 0", "refresh", "wait"]);
});

test("a failing present rejects done and leaves the slot taken", async () => {
  let consumed = false;
  const presenter = startPresenter({
    readPublish: () => 1,
    readConsume: () => 0,
    storeConsume: () => { consumed = true; },
    present: () => { throw new Error("device lost"); },
    waitForPublish: () => Promise.resolve(),
    nextRefresh: () => Promise.resolve(),
  });
  await assert.rejects(presenter.done, /device lost/);
  assert.equal(consumed, false);
});
