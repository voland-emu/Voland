import { readFileSync } from "node:fs";
import { fileURLToPath } from "node:url";

import { expect, test, type Locator, type Page } from "@playwright/test";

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
export const DATA_GVA = 0x8010000;
const DATA_BYTES = 0xe000;
const PORT_NAME = 0x80;
const STEP_COUNT = 0x84;
const STEPS = 0x1000;
const STEP_BYTES = 0x120;
const STEP_MESSAGE = 0x20;
export const EXPECTED = 0x9000;
export const READ = 0xa000;
const NO_PATCH = 0x1fc;
export const SEND = 0;
export const MAP = 1;
export const COMPARE = 2;
export const SLOT_SM = 0;
export const SLOT_DISCARD = 6;
export const SLOT_FIRST_FREE = 7;

/* tests/loader_fixtures.h FIXTURE_NRO_*. */
const NRO_HEADER_BYTES = 0x80;
const ASSET_HEADER_BYTES = 0x38;
const ASSET_ROMFS_FIELD = 0x28;

/* SleepThread(100 ms): where a tail takes over. */
const CODE_END = 0xd29c2000;
const A64_B = 0x14000000;

function programCode(tail: readonly number[] = []): Buffer {
  const header = readFileSync(fileURLToPath(new URL("../../../tests/frame_program.h", import.meta.url)), "utf8");
  const base = (/k_frame_program_code\[\] = \{([^}]*)\}/.exec(header)?.[1]?.match(/0x[0-9A-F]{8}/g) ?? []).map(Number);
  if (base.length === 0) throw new Error("tests/frame_program.h: no code found");
  const end = base.indexOf(CODE_END);
  if (end < 0) throw new Error("tests/frame_program.h: the end of the code has changed");
  const words = tail.length === 0 ? base : [...base.with(end, A64_B | (base.length - end)), ...tail];
  const code = Buffer.alloc(words.length * 4);
  words.forEach((word, i) => code.writeUInt32LE(word, i * 4));
  return code;
}

export interface Step { readonly session: number; readonly save: number; readonly kind: number; readonly message: Buffer }

interface GuestBuffer { readonly gva: number; readonly size: number }
interface RequestOptions {
  /** A B buffer for the reply. */
  readonly out?: GuestBuffer;
  /** An X buffer. */
  readonly pointer?: GuestBuffer;
  readonly sendPid?: boolean;
}

/** A request as libnx builds it. */
export function request(command: number, payload: Buffer, { out, pointer, sendPid = false }: RequestOptions = {}): Buffer {
  const message = Buffer.alloc(0x100);
  const words = (32 + payload.length + (out ? 2 : 0) + 3) >> 2;
  let offset = 8;
  message.writeUInt32LE(4 | (pointer ? 1 << 16 : 0) | (out ? 1 << 24 : 0), 0);
  message.writeUInt32LE((words | (out ? 3 << 10 : 0) | (sendPid ? 1 << 31 : 0)) >>> 0, 4);
  if (sendPid) {
    message.writeUInt32LE(1, offset);
    offset += 12; // the flags, then room for the id
  }
  if (pointer) {
    message.writeUInt32LE((pointer.size << 16) >>> 0, offset);
    message.writeUInt32LE(pointer.gva, offset + 4);
    offset += 8;
  }
  if (out) {
    message.writeUInt32LE(out.size, offset);
    message.writeUInt32LE(out.gva, offset + 4);
    offset += 12;
  }
  offset = (offset + 15) & ~15;
  message.write("SFCI", offset, "latin1");
  message.writeUInt32LE(command, offset + 8);
  payload.copy(message, offset + 16);
  return message;
}

export function u64s(...values: number[]): Buffer {
  const bytes = Buffer.alloc(values.length * 8);
  values.forEach((value, i) => bytes.writeBigUInt64LE(BigInt(value), i * 8));
  return bytes;
}

interface ProgramParts {
  readonly steps: readonly Step[];
  /** What goes at EXPECTED in .data. */
  readonly expected: Buffer;
  readonly romfs?: Buffer;
  /** Runs once the steps are done, in place of "sleep 100 ms, exit". */
  readonly tail?: readonly number[];
}

/** The NRO of a program that takes `steps`. */
export function guestProgram({ steps, expected, romfs, tail }: ProgramParts): Buffer {
  const imageBytes = DATA_OFFSET + DATA_BYTES;
  const assets = romfs === undefined ? Buffer.alloc(0) : Buffer.concat([Buffer.alloc(ASSET_HEADER_BYTES), romfs]);
  const nro = Buffer.concat([Buffer.alloc(imageBytes), assets]);
  nro.writeUInt32LE(0x14000000 | (NRO_HEADER_BYTES >> 2), 0); // b #0x80
  nro.write("NRO0", 0x10, "latin1");
  nro.writeUInt32LE(imageBytes, 0x18);
  nro.writeUInt32LE(PAGE, 0x24); // .text size
  nro.writeUInt32LE(PAGE, 0x28); // .rodata: padding that puts .data at DATA_GVA
  nro.writeUInt32LE(DATA_OFFSET - PAGE, 0x2c);
  nro.writeUInt32LE(DATA_OFFSET, 0x30);
  nro.writeUInt32LE(DATA_BYTES, 0x34);
  programCode(tail).copy(nro, NRO_HEADER_BYTES);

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

  if (romfs !== undefined) {
    nro.write("ASET", imageBytes, "latin1");
    nro.writeBigUInt64LE(BigInt(ASSET_HEADER_BYTES), imageBytes + ASSET_ROMFS_FIELD);
    nro.writeBigUInt64LE(BigInt(romfs.length), imageBytes + ASSET_ROMFS_FIELD + 8);
    romfs.copy(nro, imageBytes + ASSET_HEADER_BYTES);
  }
  return nro;
}

/* driverEnd for the StopReason values in bindings/core.ts. */
export const STOPPED_BREAKPOINT = "stopped:3";
export const STOPPED_ALL_EXITED = "stopped:4";

/** Boots the page as far as its file input, or skips where it cannot run. */
export async function openForPrograms(page: Page): Promise<Locator> {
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
  return input;
}

export async function driverEnd(page: Page): Promise<string | undefined> {
  return page.evaluate(() => window.__VOLAND_E2E__?.driverEnd);
}
