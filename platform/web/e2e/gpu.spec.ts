import { readFileSync } from "node:fs";
import { fileURLToPath } from "node:url";

import { expect, test, type Page } from "@playwright/test";

import type { VolandE2EBootMilestone } from "../src/e2e-hooks";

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

/** An NRO that tests/gpu_program_test.c has written as text. */
function readProgram(name: string): Buffer {
  const text = readFileSync(fileURLToPath(new URL(`../../../tests/${name}`, import.meta.url)), "utf8");
  const [size, ...lines] = text.trimEnd().split(/\r?\n/).map((line) => line.split(" "));
  if (size?.[0] !== "size") throw new Error(`tests/${name}: no size`);
  const nro = Buffer.alloc(Number(size[1]));
  for (const [offset = "", hex = ""] of lines) nro.write(hex, Number.parseInt(offset, 16), "hex");
  return nro;
}

/** tests/gpu_program.h's program, sleeping at its end. */
function gpuProgram(): Buffer {
  const nro = readProgram("gpu_program.txt");
  const sleep = nro.indexOf(SLEEP_SHORT);
  if (sleep < 0) throw new Error("tests/frame_program.h: the end of the code has changed");
  SLEEP_LONG.copy(nro, sleep);
  return nro;
}

const PICTURE_WIDTH = 64;
const PICTURE_HEIGHT = 32;
/* gpu_program_pixel: the copy, the first clear, the second clear. */
const PIXELS: ReadonlyArray<{ readonly at: readonly [number, number]; readonly colour: Rgb }> = [
  { at: [4, 4], colour: [16, 32, 128] },
  { at: [28, 28], colour: [112, 224, 128] },
  { at: [35, 4], colour: [51, 102, 153] },
  { at: [60, 28], colour: [51, 102, 153] },
  { at: [48, 16], colour: [255, 128, 0] },
];

/* gpu_loop_program_color. */
const LOOP_COLOUR: Rgb = [0, 255, 102];

/** The picture's colours at those pixels, from a real screenshot. */
async function samplePicture(page: Page): Promise<Rgb[]> {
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
  }, { bytes: [...png], at: PIXELS.map(({ at }) => at), width: PICTURE_WIDTH, height: PICTURE_HEIGHT });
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

/*
 * Without a renderer the core carries the commands out itself: the frame is
 * published, which its fence allows only once they are done. Nobody shows it.
 */
test.describe("no renderer", () => {
  test.use({ serviceWorkers: "block" }); // it would answer before route() is asked

  test("without a renderer the core does the GPU's work", async ({ page, browserName }) => {
    await page.context().route("**/core/switch_renderer.js*", (route) => route.abort());
    await boot(page, browserName, false);
    await load(page, "gpu.nro", gpuProgram());
    await expect.poll(() => frameCounters(page), { timeout: 15_000 }).toEqual({ published: 1, consumed: 0 });
    expect(await gpuCommands(page)).toBeUndefined();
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
