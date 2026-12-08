import { expect, test } from "@playwright/test";

/* Bytes of noise, comfortably past the NCA header (0xC00) so the core sees a
 * full-size file whose magic is not NCA3/NCA2 - what an encrypted NCA looks
 * like to a parser (core/hle/loader/nca_parse.c). */
const NOISE_BYTES = 0x4000;
const NOISE_BYTE = 0xa5;

const WASM_MAGIC = Buffer.from([0x00, 0x61, 0x73, 0x6d]); // "\0asm"

/*
 * §25 Phase 1, "User-facing error path for encrypted input": picking a file
 * the core refuses as encrypted must show the explanation and a link to the
 * dumping guide, via the real path: File -> CPU worker -> FileReaderSync
 * Byte_Source -> emulator_load_program_ffi -> RESULT_ENCRYPTED_INPUT.
 */
test("an encrypted-looking file shows the explanation and the dumping guide link", async ({ page }) => {
  await page.goto("/");
  await page.waitForFunction(() => crossOriginIsolated, undefined, { timeout: 15_000 });

  const hasWebGPU = await page.evaluate(() => "gpu" in navigator);
  test.skip(!hasWebGPU, "this engine build exposes no navigator.gpu; boot stops at the WebGPU gate (§16)");

  // As in boot.spec.ts, the core is placed in public/core by CI; vite
  // preview answers a missing file with index.html, so check the magic.
  const wasmResponse = await page.request.get("/core/switch_core.wasm");
  const coreServed = wasmResponse.ok() && (await wasmResponse.body()).subarray(0, 4).equals(WASM_MAGIC);
  test.skip(!coreServed, "the compiled core is not served; there is nothing to load a file into");

  const input = page.getByTestId("load-input");
  await input.waitFor({ state: "attached", timeout: 30_000 });
  await input.setInputFiles({
    name: "encrypted.nca",
    mimeType: "application/octet-stream",
    buffer: Buffer.alloc(NOISE_BYTES, NOISE_BYTE),
  });

  const panel = page.getByTestId("load-error");
  await expect(panel).toBeVisible({ timeout: 15_000 });
  await expect(panel).toContainText("This file is encrypted");

  const guide = panel.getByRole("link", { name: "Read the dumping guide" });
  await expect(guide).toHaveAttribute("href", /\/docs\/DUMP\.md$/);
});
