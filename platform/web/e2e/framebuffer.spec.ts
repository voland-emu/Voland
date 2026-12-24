import { expect, test, type Page } from "@playwright/test";

import type { VolandE2EBootMilestone } from "../src/e2e-hooks";

declare global {
  interface Window {
    __VOLAND_E2E__?: VolandE2EBootMilestone;
  }
}

const WASM_MAGIC = Buffer.from([0x00, 0x61, 0x73, 0x6d]); // "\0asm"

type Rgb = readonly [number, number, number];

async function counters(page: Page): Promise<{ published: number; consumed: number } | undefined> {
  return page.evaluate(() => window.__VOLAND_E2E__?.frameCounters?.());
}

/** The page's colours at fractional positions, from a real screenshot. */
async function sample(page: Page, points: ReadonlyArray<readonly [number, number]>): Promise<Rgb[]> {
  const png = await page.screenshot();
  return page.evaluate(async ({ bytes, at }) => {
    const bitmap = await createImageBitmap(new Blob([new Uint8Array(bytes)], { type: "image/png" }));
    const context = new OffscreenCanvas(bitmap.width, bitmap.height).getContext("2d");
    if (context === null) throw new Error("no 2d context");
    context.drawImage(bitmap, 0, 0);
    return at.map(([x, y]) => {
      const { data } = context.getImageData(Math.floor(x * bitmap.width), Math.floor(y * bitmap.height), 1, 1);
      return [data[0] ?? 0, data[1] ?? 0, data[2] ?? 0] as const;
    });
  }, { bytes: [...png], at: points });
}

/*
 * §25 Phase 3, the framebuffer path (§6): the core publishes a frame into a
 * slot, the GPU worker wakes, draws it with WebGPU and frees the slot. The
 * frame is the core's diagnostic one (red, green / blue, white), since no
 * guest can draw before Phase 4.
 */
test("a frame published by the core reaches the screen and frees its slot", async ({ page, browserName }) => {
  await page.goto("/");
  await page.waitForFunction(() => crossOriginIsolated, undefined, { timeout: 15_000 });

  const hasWebGPU = await page.evaluate(() => "gpu" in navigator);
  test.skip(!hasWebGPU, "this engine build exposes no navigator.gpu; boot stops at the WebGPU gate (§16)");
  const hasAdapter = await page.evaluate(async () => (await navigator.gpu.requestAdapter()) !== null);
  // CI gives Chromium a software adapter (playwright.config.ts), so there a
  // missing one is a failure, not a reason to skip.
  if (process.env.CI && browserName === "chromium") expect(hasAdapter).toBe(true);
  test.skip(!hasAdapter, "this machine offers the engine no WebGPU adapter; nothing can be drawn");
  const wasmResponse = await page.request.get("/core/switch_core.wasm");
  const coreServed = wasmResponse.ok() && (await wasmResponse.body()).subarray(0, 4).equals(WASM_MAGIC);
  test.skip(!coreServed, "the compiled core is not served; nothing can publish a frame");

  await page.getByTestId("load-input").waitFor({ state: "attached", timeout: 30_000 });
  expect(await counters(page)).toEqual({ published: 0, consumed: 0 });

  // More frames than there are slots, so each one needs the last one freed.
  const FRAMES = 5;
  for (let frame = 1; frame <= FRAMES; frame += 1) {
    await page.evaluate(() => window.__VOLAND_E2E__?.publishTestFrame?.());
    await expect.poll(() => counters(page), { timeout: 10_000 }).toEqual({ published: frame, consumed: frame });
  }

  // The first frame hides the shell. The canvas keeps 16:9 and is centred,
  // so these points are inside the picture at the default viewport.
  await expect(page.locator("#app-root")).toBeHidden();
  await expect.poll(() => sample(page, [[0.25, 0.3], [0.75, 0.3], [0.25, 0.7], [0.75, 0.7]]), { timeout: 10_000 })
    .toEqual([[255, 0, 0], [0, 255, 0], [0, 0, 255], [255, 255, 255]]);
});
