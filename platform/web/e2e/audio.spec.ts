import { expect, test, type Page } from "@playwright/test";

import type { AudioRingStatus } from "../bindings/audio_ring";
import { readProgram } from "./program-text";

const WASM_MAGIC = Buffer.from([0x00, 0x61, 0x73, 0x6d]);
/* tests/tone_program.h: a triangle wave of 128 frames, 0.5 on the left, and
 * half of that, turned over, on the right. */
const TONE_PERIOD_FRAMES = 128;
const TONE_PEAKS = [0.5, 0.25];
const ANALYSED_FRAMES = 2048;

interface Tap {
  readonly context: AudioContext;
  readonly channels: readonly AnalyserNode[];
}
declare global {
  interface Window {
    __TAP__?: Tap;
  }
}

/** Puts analysers on what the page plays, and plays it at volume 0. */
async function tapOutput(page: Page): Promise<void> {
  await page.addInitScript((frames) => {
    const connect = AudioNode.prototype.connect;
    const patched = function (this: AudioNode, target: AudioNode): AudioNode {
      if (!(target instanceof AudioDestinationNode)) return connect.call(this, target) as unknown as AudioNode;
      const context = this.context as AudioContext;
      const splitter = context.createChannelSplitter(2);
      connect.call(this, splitter);
      const channels = [0, 1].map((channel) => {
        const analyser = new AnalyserNode(context, { fftSize: frames });
        connect.call(splitter, analyser, channel);
        return analyser;
      });
      const mute = new GainNode(context, { gain: 0 });
      connect.call(this, mute);
      connect.call(mute, target);
      window.__TAP__ = { context, channels };
      return target;
    };
    AudioNode.prototype.connect = patched as typeof AudioNode.prototype.connect;
  }, ANALYSED_FRAMES);
}

const ring = (page: Page): Promise<AudioRingStatus | undefined> =>
  page.evaluate(() => window.__VOLAND_E2E__?.audioRing?.());

interface Heard {
  readonly peak: number;
  readonly periods: number;
}
const heard = (page: Page): Promise<Heard[]> =>
  page.evaluate((frames) => (window.__TAP__?.channels ?? []).map((analyser) => {
    const samples = new Float32Array(frames);
    analyser.getFloatTimeDomainData(samples);
    let periods = 0;
    samples.forEach((sample, i) => { if (i > 0 && sample >= 0 && (samples[i - 1] ?? 0) < 0) periods += 1; });
    return { peak: samples.reduce((peak, sample) => Math.max(peak, Math.abs(sample)), 0), periods };
  }), ANALYSED_FRAMES);

interface Stretch {
  /** Frames taken from the ring for each second of sound. */
  readonly rate: number;
  readonly underruns: number;
}
/** Two seconds of what the page plays. */
const playedStretch = (page: Page): Promise<Stretch> =>
  page.evaluate(async () => {
    const tap = window.__TAP__;
    const status = window.__VOLAND_E2E__?.audioRing;
    if (!tap || !status) throw new Error("nothing plays");
    const [from, start] = [status(), tap.context.currentTime];
    await new Promise((resolve) => { setTimeout(resolve, 2000); });
    const [to, end] = [status(), tap.context.currentTime];
    return { rate: ((to.read - from.read) >>> 0) / (end - start), underruns: (to.underruns - from.underruns) >>> 0 };
  });

/*
 * §14 in the browser: a guest program plays a tone through audout, the core
 * writes it to the audio ring, and the worklet plays it once the user has
 * clicked.
 */
test("a program's tone is heard", async ({ page, browserName }) => {
  await tapOutput(page);
  await page.goto("/");
  await page.waitForFunction(() => crossOriginIsolated, undefined, { timeout: 15_000 });
  test.skip(!(await page.evaluate(() => "gpu" in navigator)),
    "this engine build exposes no navigator.gpu; boot stops at the WebGPU gate (§16)");
  const wasmResponse = await page.request.get("/core/switch_core.wasm");
  const coreServed = wasmResponse.ok() && (await wasmResponse.body()).subarray(0, 4).equals(WASM_MAGIC);
  test.skip(!coreServed, "the compiled core is not served; there is nothing to run");
  await page.getByTestId("load-input").waitFor({ state: "attached", timeout: 30_000 });
  await page.getByTestId("load-input").setInputFiles({
    name: "tone.nro", mimeType: "application/octet-stream", buffer: readProgram("tone_loop_program.txt"),
  });
  await expect.poll(async () => (await ring(page))?.active, { timeout: 15_000 }).toBe(true);

  await page.waitForFunction(() => window.__TAP__ !== undefined, undefined, { timeout: 15_000 });
  await page.mouse.click(5, 5);
  const before = (await ring(page))?.read ?? 0;
  const plays = await expect.poll(async () => (await ring(page))?.read ?? 0, { timeout: 10_000 })
    .not.toBe(before).then(() => true, () => false);
  if (browserName === "chromium") expect(plays).toBe(true); // it has a silent output of its own
  test.skip(!plays, "this machine gives the engine no sound output");

  /* Both of one reading: the first ones may have silence from before the tone. */
  await expect.poll(async () => (await heard(page)).map(({ peak, periods }, channel) =>
    Math.abs(peak - (TONE_PEAKS[channel] ?? NaN)) < 0.02 &&
    Math.abs(periods - ANALYSED_FRAMES / TONE_PERIOD_FRAMES) <= 1), { timeout: 10_000 }).toEqual([true, true]);

  /* At the speed it was made, within the rate control's 1% and the clocks'.
   * Where the machine stalled and the ring ran dry, the player waits for more:
   * that says nothing about the speed, so another stretch is measured. */
  let rate = 0;
  await expect.poll(async () => {
    const stretch = await playedStretch(page);
    rate = stretch.rate;
    return stretch.underruns;
  }, { timeout: 15_000 }).toBe(0);
  expect(rate).toBeGreaterThan(46_000);
  expect(rate).toBeLessThan(50_000);
});
