import { expect, test, type Page } from "@playwright/test";

import type { VolandE2EBootMilestone } from "../src/e2e-hooks";

declare global {
  interface Window {
    __VOLAND_E2E__?: VolandE2EBootMilestone;
  }
}

const WASM_MAGIC = Buffer.from([0x00, 0x61, 0x73, 0x6d]); // "\0asm"

/* A minimal homebrew NRO (core/hle/loader/nro.h): .text holds `b .` at
 * its entry, an empty .rodata, and an 8-byte .data whose end is the
 * header's size. Offsets as in tests/loader_fixtures.h FIXTURE_NRO_*. */
const PAGE = 0x1000;
const TEXT_BYTES = 0x100;
const DATA_BYTES = 8;
const A64_B_SELF = 0x14000000;

function spinNro(): Buffer {
  const dataOffset = 2 * PAGE;
  const size = dataOffset + DATA_BYTES;
  const nro = Buffer.alloc(size);
  nro.writeUInt32LE(A64_B_SELF, 0);
  nro.write("NRO0", 0x10, "latin1");
  nro.writeUInt32LE(0, 0x14);          // version
  nro.writeUInt32LE(size, 0x18);       // size
  nro.writeUInt32LE(0, 0x20);          // .text offset
  nro.writeUInt32LE(TEXT_BYTES, 0x24); // .text size
  nro.writeUInt32LE(PAGE, 0x28);       // .rodata offset (empty)
  nro.writeUInt32LE(0, 0x2c);
  nro.writeUInt32LE(dataOffset, 0x30); // .data offset
  nro.writeUInt32LE(DATA_BYTES, 0x34);
  return nro;
}

async function guestVtMs(page: Page): Promise<number> {
  return page.evaluate(() => window.__VOLAND_E2E__?.guestVtMs?.() ?? -1);
}

async function setHidden(page: Page, hidden: boolean): Promise<void> {
  await page.evaluate((value) => {
    Object.defineProperty(document, "hidden", { configurable: true, get: () => value });
    document.dispatchEvent(new Event("visibilitychange"));
  }, hidden);
}

/* Lets any slice already in flight land before a reading is taken. */
const SETTLE_MS = 300;
const STILL_WINDOW_MS = 600;
/* Virtual ms that prove the guest is advancing. Few, because the interpreter
 * runs a busy loop far slower than real time, slower still on a CI runner. */
const ADVANCE_MS = 50;

/*
 * §25 Phase 2, "Guest scheduler" (§6 driver): a loaded program runs in
 * slices on the CPU worker while the page stays responsive; hiding the tab
 * pauses it, showing it resumes it, and a "halt" ends the loop. Progress
 * is the guest's virtual time, read from the control region's heartbeat
 * word in shared memory.
 */
test("a loaded program runs in slices, pauses when hidden, resumes, and halts", async ({ page }) => {
  await page.goto("/");
  await page.waitForFunction(() => crossOriginIsolated, undefined, { timeout: 15_000 });

  const hasWebGPU = await page.evaluate(() => "gpu" in navigator);
  test.skip(!hasWebGPU, "this engine build exposes no navigator.gpu; boot stops at the WebGPU gate (§16)");
  const wasmResponse = await page.request.get("/core/switch_core.wasm");
  const coreServed = wasmResponse.ok() && (await wasmResponse.body()).subarray(0, 4).equals(WASM_MAGIC);
  test.skip(!coreServed, "the compiled core is not served; there is nothing to run");

  const input = page.getByTestId("load-input");
  await input.waitFor({ state: "attached", timeout: 30_000 });
  await page.waitForFunction(() => window.__VOLAND_E2E__?.guestVtMs !== undefined, undefined, { timeout: 15_000 });
  expect(await guestVtMs(page)).toBe(0);
  await input.setInputFiles({ name: "spin.nro", mimeType: "application/octet-stream", buffer: spinNro() });

  // Running: the heartbeat climbs while the page keeps answering.
  await expect.poll(() => guestVtMs(page), { timeout: 15_000 }).toBeGreaterThan(ADVANCE_MS);

  // Hidden: paused, so the count holds still.
  await setHidden(page, true);
  await page.waitForTimeout(SETTLE_MS);
  const paused = await guestVtMs(page);
  await page.waitForTimeout(STILL_WINDOW_MS);
  expect(await guestVtMs(page)).toBe(paused);

  // Shown again: it climbs again.
  await setHidden(page, false);
  await expect.poll(() => guestVtMs(page), { timeout: 15_000 }).toBeGreaterThan(paused + ADVANCE_MS);

  // Halt: the worker reports it once the loop has ended, and nothing runs after.
  await page.evaluate(() => window.__VOLAND_E2E__?.haltCpu?.());
  await expect.poll(() => page.evaluate(() => window.__VOLAND_E2E__?.driverEnd), { timeout: 15_000 }).toBe("halted");
  const halted = await guestVtMs(page);
  await page.waitForTimeout(STILL_WINDOW_MS);
  expect(await guestVtMs(page)).toBe(halted);
});
