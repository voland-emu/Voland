import { readFileSync } from "node:fs";
import { fileURLToPath } from "node:url";

import { expect, test } from "@playwright/test";

import type { VolandE2EBootMilestone } from "../src/e2e-hooks";

declare global {
  interface Window {
    __VOLAND_E2E__?: VolandE2EBootMilestone;
  }
}

const WASM_MAGIC = Buffer.from([0x00, 0x61, 0x73, 0x6d]); // "\0asm"

/* The guest program of tests/frame_program.h, whose comment explains it: a
 * loop that sends prepared requests and stops at a breakpoint if one fails
 * or if FP_COMPARE finds a difference. Its code is taken from that file;
 * the constants below are the FP_* ones there. */
const PAGE = 0x1000;
const DATA_OFFSET = 0x10000;
const DATA_GVA = 0x8010000;
const DATA_BYTES = 0xe000;
const PORT_NAME = 0x80;
const STEP_COUNT = 0x84;
const STEPS = 0x1000;
const STEP_BYTES = 0x120;
const STEP_MESSAGE = 0x20;
const EXPECTED = 0x9000;
const READ = 0xa000;
const NO_PATCH = 0x1fc;
const SEND = 0;
const COMPARE = 2;
const SLOT_SM = 0;
const SLOT_DISCARD = 6;
const SLOT_FSP = 7;
const SLOT_STORAGE = 8;

/* tests/loader_fixtures.h FIXTURE_NRO_*. */
const NRO_HEADER_BYTES = 0x80;
const ASSET_HEADER_BYTES = 0x38;
const ASSET_ROMFS_FIELD = 0x28;

const ROMFS = Buffer.from("this is read while the program runs", "latin1");

function programCode(): Buffer {
  const header = readFileSync(fileURLToPath(new URL("../../../tests/frame_program.h", import.meta.url)), "utf8");
  const words = /k_frame_program_code\[\] = \{([^}]*)\}/.exec(header)?.[1]?.match(/0x[0-9A-F]{8}/g) ?? [];
  if (words.length === 0) throw new Error("tests/frame_program.h: no code found");
  const code = Buffer.alloc(words.length * 4);
  words.forEach((word, i) => code.writeUInt32LE(Number(word), i * 4));
  return code;
}

interface Step { readonly session: number; readonly save: number; readonly kind: number; readonly message: Buffer }

/** A request as libnx builds it; `out` is a B buffer of the reply's. */
function request(command: number, payload: Buffer, out?: { gva: number; size: number }): Buffer {
  const message = Buffer.alloc(0x100);
  const words = (32 + payload.length + (out ? 2 : 0) + 3) >> 2;
  let offset = 8;
  message.writeUInt32LE(4 | (out ? 1 << 24 : 0), 0);
  message.writeUInt32LE(words | (out ? 3 << 10 : 0), 4);
  if (out) {
    message.writeUInt32LE(out.size, 8);
    message.writeUInt32LE(out.gva, 12);
    offset = 20;
  }
  offset = (offset + 15) & ~15;
  message.write("SFCI", offset, "latin1");
  message.writeUInt32LE(command, offset + 8);
  payload.copy(message, offset + 16);
  return message;
}

function u64s(...values: number[]): Buffer {
  const bytes = Buffer.alloc(values.length * 8);
  values.forEach((value, i) => bytes.writeBigUInt64LE(BigInt(value), i * 8));
  return bytes;
}

/** Opens its own RomFS through fsp-srv, reads it, and checks that it got `expected`. */
function romfsNro(expected: Buffer): Buffer {
  const steps: readonly Step[] = [
    { session: SLOT_SM, save: SLOT_FSP, kind: SEND, message: request(1, Buffer.from("fsp-srv\0", "latin1")) },
    { session: SLOT_FSP, save: SLOT_STORAGE, kind: SEND, message: request(200, Buffer.alloc(0)) },
    {
      session: SLOT_STORAGE, save: SLOT_DISCARD, kind: SEND,
      message: request(0, u64s(0, ROMFS.length), { gva: DATA_GVA + READ, size: ROMFS.length }),
    },
    {
      session: SLOT_DISCARD, save: SLOT_DISCARD, kind: COMPARE,
      message: u64s(DATA_GVA + READ, DATA_GVA + EXPECTED, expected.length),
    },
  ];
  const imageBytes = DATA_OFFSET + DATA_BYTES;
  const nro = Buffer.alloc(imageBytes + ASSET_HEADER_BYTES + ROMFS.length);
  nro.writeUInt32LE(0x14000000 | (NRO_HEADER_BYTES >> 2), 0); // b #0x80
  nro.write("NRO0", 0x10, "latin1");
  nro.writeUInt32LE(imageBytes, 0x18);
  nro.writeUInt32LE(PAGE, 0x24); // .text size
  nro.writeUInt32LE(PAGE, 0x28); // .rodata: padding that puts .data at DATA_GVA
  nro.writeUInt32LE(DATA_OFFSET - PAGE, 0x2c);
  nro.writeUInt32LE(DATA_OFFSET, 0x30);
  nro.writeUInt32LE(DATA_BYTES, 0x34);
  programCode().copy(nro, NRO_HEADER_BYTES);

  const data = nro.subarray(DATA_OFFSET, imageBytes);
  data.write("sm:\0", PORT_NAME, "latin1");
  data.writeUInt32LE(steps.length, STEP_COUNT);
  steps.forEach((step, i) => {
    const at = STEPS + i * STEP_BYTES;
    data.writeUInt32LE(step.session, at);
    data.writeUInt32LE(step.save, at + 4);
    data.writeUInt32LE(NO_PATCH, at + 12);
    data.writeUInt32LE(step.kind, at + 16);
    step.message.copy(data, at + STEP_MESSAGE);
  });
  expected.copy(data, EXPECTED);

  nro.write("ASET", imageBytes, "latin1");
  nro.writeBigUInt64LE(BigInt(ASSET_HEADER_BYTES), imageBytes + ASSET_ROMFS_FIELD);
  nro.writeBigUInt64LE(BigInt(ROMFS.length), imageBytes + ASSET_ROMFS_FIELD + 8);
  ROMFS.copy(nro, imageBytes + ASSET_HEADER_BYTES);
  return nro;
}

/* StopReason in bindings/core.ts. */
const STOPPED_BREAKPOINT = "stopped:3";
const STOPPED_ALL_EXITED = "stopped:4";

/*
 * §12 fsp-srv over §15's file: the worker keeps the selected File after the
 * load, and the program reads its RomFS from it while it runs. The second
 * program expects other bytes, which shows that the first one did compare.
 */
for (const { name, expected, end } of [
  { name: "a running program reads its RomFS from the selected file", expected: ROMFS, end: STOPPED_ALL_EXITED },
  { name: "a program that reads something else stops", expected: Buffer.from("other bytes"), end: STOPPED_BREAKPOINT },
]) {
  test(name, async ({ page }) => {
    await page.goto("/");
    await page.waitForFunction(() => crossOriginIsolated, undefined, { timeout: 15_000 });
    const hasWebGPU = await page.evaluate(() => "gpu" in navigator);
    test.skip(!hasWebGPU, "this engine build exposes no navigator.gpu; boot stops at the WebGPU gate (§16)");
    const wasmResponse = await page.request.get("/core/switch_core.wasm");
    const coreServed = wasmResponse.ok() && (await wasmResponse.body()).subarray(0, 4).equals(WASM_MAGIC);
    test.skip(!coreServed, "the compiled core is not served; there is nothing to run");

    const input = page.getByTestId("load-input");
    await input.waitFor({ state: "attached", timeout: 30_000 });
    const backend = page.locator("dt", { hasText: "CPU backend" }).locator("+ dd");
    // Not a skip: with the noop backend the page would run nothing (§24).
    await expect(backend, "the web core must be built with a CPU backend that runs guest code").toHaveText(/^interpreter /);
    await page.waitForFunction(() => window.__VOLAND_E2E__?.guestVtMs !== undefined, undefined, { timeout: 15_000 });
    await input.setInputFiles({ name: "romfs.nro", mimeType: "application/octet-stream", buffer: romfsNro(expected) });
    await expect.poll(() => page.evaluate(() => window.__VOLAND_E2E__?.driverEnd), { timeout: 15_000 }).toBe(end);
  });
}
