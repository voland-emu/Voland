import { expect, test, type Page } from "@playwright/test";

import type { VolandE2EBootMilestone } from "../src/e2e-hooks";
import { readProgram } from "./program-text";

declare global {
  interface Window {
    __VOLAND_E2E__?: VolandE2EBootMilestone;
  }
}

const WASM_MAGIC = Buffer.from([0x00, 0x61, 0x73, 0x6d]); // "\0asm"

type Rgb = readonly [number, number, number];

/* The program ends with SleepThread(100 ms) and ExitThread, and the page
 * hides the picture when it exits. `movk x0, #0x5F5` with its shift changed
 * from 16 to 32 makes the sleep last over an hour. */
const SLEEP_SHORT = Buffer.from([0xa0, 0xbe, 0xa0, 0xf2]);
const SLEEP_LONG = Buffer.from([0xa0, 0xbe, 0xc0, 0xf2]);

/** A program that ends once its frame is out, made to sleep there instead. */
function sleepingProgram(name: string): Buffer {
  const nro = readProgram(name);
  const sleep = nro.indexOf(SLEEP_SHORT);
  if (sleep < 0) throw new Error("tests/frame_program.h: the end of the code has changed");
  SLEEP_LONG.copy(nro, sleep);
  return nro;
}

/** tests/gpu_program.h's program. */
const gpuProgram = (): Buffer => sleepingProgram("gpu_program.txt");

const PICTURE_WIDTH = 64;
const PICTURE_HEIGHT = 32;
/* gpu_program_pixel: the copy, the first clear, the second clear. */
interface Sample { readonly at: readonly [number, number]; readonly colour: Rgb }
const PIXELS: readonly Sample[] = [
  { at: [4, 4], colour: [16, 32, 128] },
  { at: [28, 28], colour: [112, 224, 128] },
  { at: [35, 4], colour: [51, 102, 153] },
  { at: [60, 28], colour: [51, 102, 153] },
  { at: [48, 16], colour: [255, 128, 0] },
];

/* gpu_draw_program_pixel: around every shape's edges. */
const CLEARED: Rgb = [51, 102, 153];
const TRIANGLE: Rgb = [255, 128, 0];
const STRIP: Rgb = [0, 255, 102];
const DRAW_PIXELS: readonly Sample[] = [
  { at: [0, 0], colour: TRIANGLE }, { at: [31, 0], colour: TRIANGLE }, { at: [0, 31], colour: TRIANGLE },
  { at: [16, 15], colour: TRIANGLE }, { at: [32, 0], colour: CLEARED }, { at: [16, 16], colour: CLEARED },
  { at: [36, 8], colour: STRIP }, { at: [47, 23], colour: STRIP }, { at: [35, 8], colour: CLEARED },
  { at: [48, 23], colour: CLEARED }, { at: [40, 7], colour: CLEARED },
  // The texture's quarters: two are opaque, two add to the background.
  { at: [37, 25], colour: [255, 255, 0] }, { at: [41, 25], colour: [111, 132, 153] },
  { at: [41, 29], colour: [0, 128, 255] }, { at: [45, 29], colour: [151, 202, 253] },
  { at: [50, 4], colour: [255, 0, 0] }, { at: [55, 27], colour: [255, 0, 0] },
  { at: [56, 4], colour: [0, 0, 255] }, { at: [61, 27], colour: [0, 0, 255] },
  { at: [49, 4], colour: CLEARED }, { at: [62, 4], colour: CLEARED }, { at: [56, 28], colour: CLEARED },
  // A stair: discarded to its left, and each row's green counted by a loop.
  { at: [47, 0], colour: [0, 51, 0] }, { at: [47, 2], colour: [0, 153, 0] }, { at: [47, 4], colour: [0, 255, 0] },
  { at: [37, 4], colour: CLEARED }, { at: [42, 6], colour: CLEARED },
  // Two triangles that cross at x = 28.
  { at: [22, 14], colour: [255, 0, 255] }, { at: [27, 29], colour: [255, 0, 255] },
  { at: [28, 14], colour: [0, 0, 0] }, { at: [33, 29], colour: [0, 0, 0] },
  { at: [21, 20], colour: CLEARED }, { at: [34, 20], colour: CLEARED }, { at: [28, 30], colour: CLEARED },
];

/* The page enlarges the picture smoothly, which mixes a little of a pixel's
 * neighbours into it. cli_test compares the picture itself. */
const SCALING_ERROR = 16;

/* gpu_loop_program_color. */
const LOOP_COLOUR: Rgb = [0, 255, 102];

/** The picture's colours at those pixels, from a real screenshot. */
async function samplePicture(page: Page, samples: readonly Sample[] = PIXELS): Promise<Rgb[]> {
  const png = await page.screenshot();
  return page.evaluate(async ({ bytes, at, width, height }) => {
    const bitmap = await createImageBitmap(new Blob([new Uint8Array(bytes)], { type: "image/png" }));
    const context = new OffscreenCanvas(bitmap.width, bitmap.height).getContext("2d");
    if (context === null) throw new Error("no 2d context");
    context.drawImage(bitmap, 0, 0);
    // The canvas keeps the picture's shape and is centred (index.html).
    const scale = Math.min(bitmap.width / width, bitmap.height / height);
    const left = (bitmap.width - width * scale) / 2;
    const top = (bitmap.height - height * scale) / 2;
    return at.map(([x, y]) => {
      const { data } = context.getImageData(
        Math.floor(left + (x + 0.5) * scale), Math.floor(top + (y + 0.5) * scale), 1, 1);
      return [data[0] ?? 0, data[1] ?? 0, data[2] ?? 0] as const;
    });
  }, { bytes: [...png], at: samples.map(({ at }) => at), width: PICTURE_WIDTH, height: PICTURE_HEIGHT });
}

/** Boots the page. Skips the test where the engine has no WebGPU, there is
 * nothing to run, or `needsAdapter` and the machine has none. */
async function boot(page: Page, browserName: string, needsAdapter: boolean): Promise<void> {
  await page.goto("/");
  await page.waitForFunction(() => crossOriginIsolated, undefined, { timeout: 15_000 });
  const hasWebGPU = await page.evaluate(() => "gpu" in navigator);
  test.skip(!hasWebGPU, "this engine build exposes no navigator.gpu; boot stops at the WebGPU gate (§16)");
  if (needsAdapter) {
    const hasAdapter = await page.evaluate(async () => (await navigator.gpu.requestAdapter()) !== null);
    // As in framebuffer.spec.ts: CI gives Chromium a software adapter.
    if (process.env.CI && browserName === "chromium") expect(hasAdapter).toBe(true);
    test.skip(!hasAdapter, "this machine offers the engine no WebGPU adapter; nothing can be drawn");
  }
  const wasmResponse = await page.request.get("/core/switch_core.wasm");
  const coreServed = wasmResponse.ok() && (await wasmResponse.body()).subarray(0, 4).equals(WASM_MAGIC);
  test.skip(!coreServed, "the compiled core is not served; there is nothing to run");
  await page.getByTestId("load-input").waitFor({ state: "attached", timeout: 30_000 });
  await page.waitForFunction(() => window.__VOLAND_E2E__?.guestVtMs !== undefined, undefined, { timeout: 15_000 });
}

async function load(page: Page, name: string, buffer: Buffer): Promise<void> {
  await page.getByTestId("load-input").setInputFiles({ name, mimeType: "application/octet-stream", buffer });
}

const frameCounters = (page: Page): Promise<{ published: number; consumed: number } | undefined> =>
  page.evaluate(() => window.__VOLAND_E2E__?.frameCounters?.());
const gpuCommands = (page: Page): Promise<string | undefined> =>
  page.evaluate(() => window.__VOLAND_E2E__?.gpuCommands);

/*
 * §13 in the browser: a guest program submits pushbuffers, the core decodes
 * them, the renderer carries them out in the GPU worker, and the frame, which
 * waits for the program's fence, reaches the canvas.
 */
test("a frame that a program drew with the GPU reaches the screen", async ({ page, browserName }) => {
  await boot(page, browserName, true);
  await expect.poll(() => gpuCommands(page)).toBe("renderer");
  await load(page, "gpu.nro", gpuProgram());
  await expect.poll(() => frameCounters(page), { timeout: 15_000 }).toEqual({ published: 1, consumed: 1 });
  await expect.poll(() => samplePicture(page), { timeout: 10_000 }).toEqual(PIXELS.map(({ colour }) => colour));
});

/* The same with triangles: tests/gpu_draw_program.h, also cli_test's. */
test("a program's triangles reach the screen", async ({ page, browserName }) => {
  await boot(page, browserName, true);
  await expect.poll(() => gpuCommands(page)).toBe("renderer");
  await load(page, "draw.nro", sleepingProgram("gpu_draw_program.txt"));
  await expect.poll(() => frameCounters(page), { timeout: 15_000 }).toEqual({ published: 1, consumed: 1 });
  await expect.poll(async () => {
    const shown = await samplePicture(page, DRAW_PIXELS);
    return DRAW_PIXELS.filter(({ colour }, i) =>
      colour.some((value, channel) => Math.abs(value - (shown[i]?.[channel] ?? NaN)) > SCALING_ERROR))
      .map(({ at }) => at);
  }, { timeout: 10_000 }).toEqual([]);
});

/*
 * Without a renderer the core carries the commands out itself: the frame is
 * published, which its fence allows only once they are done. Nobody shows it.
 */
test.describe("no renderer", () => {
  test.use({ serviceWorkers: "block" }); // it would answer before route() is asked

  test("without a renderer the core does the GPU's work", async ({ page, browserName }) => {
    let blocked = 0;
    await page.context().route("**/switch_renderer.js*", (route) => {
      blocked += 1;
      return route.abort();
    });
    await boot(page, browserName, false);
    await load(page, "gpu.nro", gpuProgram());
    await expect.poll(() => frameCounters(page), { timeout: 15_000 }).toEqual({ published: 1, consumed: 0 });
    expect(await gpuCommands(page)).toBeUndefined();
    expect(blocked).toBeGreaterThan(0);
  });
});

/*
 * A program that never stops submitting, replaced while it does: each load
 * waits for the renderer, and the last program finds the GPU as the first did.
 */
test("a program can be replaced while the GPU works for it", async ({ page, browserName }) => {
  await boot(page, browserName, true);
  await expect.poll(() => gpuCommands(page)).toBe("renderer");
  for (let round = 0; round < 3; round += 1) {
    const before = (await frameCounters(page))?.published ?? 0;
    await load(page, `loop-${round}.nro`, readProgram("gpu_loop_program.txt"));
    await expect.poll(async () => (await frameCounters(page))?.published ?? 0, { timeout: 15_000 })
      .toBeGreaterThan(before + 5);
  }
  await expect.poll(() => samplePicture(page), { timeout: 10_000 }).toEqual(PIXELS.map(() => LOOP_COLOUR));
  await load(page, "gpu.nro", gpuProgram());
  await expect.poll(() => samplePicture(page), { timeout: 15_000 }).toEqual(PIXELS.map(({ colour }) => colour));
  // Only the page's own "halt" or the program's end may set this.
  expect(await page.evaluate(() => window.__VOLAND_E2E__?.driverEnd)).toBeUndefined();
});
