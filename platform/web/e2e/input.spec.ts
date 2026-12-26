import { expect, test, type Page } from "@playwright/test";

import {
  DATA_GVA, MAP, READ, SEND, SLOT_DISCARD, SLOT_FIRST_FREE, SLOT_SM, STOPPED_ALL_EXITED,
  driverEnd, guestProgram, openForPrograms, request, u64s, type Step,
} from "./guest-program";

const SLOT_HID = SLOT_FIRST_FREE;
const SLOT_RESOURCE = SLOT_FIRST_FREE + 1;
const SLOT_MEMORY = SLOT_FIRST_FREE + 2;

const HID_GVA = 0x1190000000; // free address space, as in tests/startup_program.h
const HID_BYTES = 0x40000;
const STYLE_FULL_KEY = 1;

/* What the program does once hid is set up (clang -target arm64). It takes
 * the newest state of player 1's Pro Controller from hid's shared memory:
 *
 *   x21 = HID_GVA + 0x9A28 (the first npad's full-key states)
 *   x19 = EXPECTED; x20 = *(u64 *)x19; x19 += 8
 *   do {
 *     while (true) {
 *       x8 = x21 + 0x30 * *(u64 *)(x21 + 0x10)            // the newest entry
 *       if (the 24 bytes at x8 + 0x30, buttons and sticks, equal those at x19) break
 *       SleepThread(1 ms)
 *     }
 *     x19 += 24
 *   } while (--x20)
 *   ExitThread()
 */
const WAIT_FOR_STATES: readonly number[] = [
  0xd2934515, 0xf2b20015, 0xf2c00235, 0xd2920013, 0xf2a10033, 0xf8408674, 0xf9400aa8, 0xd2800609,
  0x9b095508, 0xf9401909, 0xa943ad0a, 0xa940366c, 0xf9400a6e, 0xeb0c013f, 0xfa4d0140, 0xfa4e0160,
  0x540000a0, 0xd2884800, 0xf2a001e0, 0xd4000161, 0x17fffff2, 0x91006273, 0xf1000694, 0x54fffde1,
  0xd4000141,
];

/** A controller state as the program reads it. */
interface GuestState { readonly buttons: number; readonly sticks: readonly [number, number, number, number] }

const AT_REST: GuestState = { buttons: 0, sticks: [0, 0, 0, 0] };

/** Exits once player 1's controller has been in each of `states`, in order. */
function inputNro(states: readonly GuestState[]): Buffer {
  const u32s = (...values: number[]): Buffer => Buffer.from(new Uint32Array(values).buffer);
  const send = (session: number, save: number, message: Buffer): Step => ({ session, save, kind: SEND, message });
  const steps: readonly Step[] = [
    send(SLOT_SM, SLOT_HID, request(1, Buffer.from("hid\0\0\0\0\0", "latin1"))),
    send(SLOT_HID, SLOT_RESOURCE, request(0, u64s(0), { sendPid: true })),
    send(SLOT_RESOURCE, SLOT_MEMORY, request(0, Buffer.alloc(0))),
    { session: SLOT_MEMORY, save: SLOT_DISCARD, kind: MAP, message: u64s(HID_GVA, HID_BYTES) },
    /* padConfigureInput(1, HidNpadStyleSet_NpadFullKey). The id, 0, is read from memory that is 0. */
    send(SLOT_HID, SLOT_DISCARD, request(109, u32s(5, 0, 0, 0))),
    send(SLOT_HID, SLOT_DISCARD, request(102, u64s(0), { pointer: { gva: DATA_GVA + READ, size: 4 } })),
    send(SLOT_HID, SLOT_DISCARD, request(100, u32s(STYLE_FULL_KEY, 0, 0, 0))),
  ];
  const expected = Buffer.concat([
    u64s(states.length),
    ...states.flatMap(({ buttons, sticks }) => [u64s(buttons), Buffer.from(new Int32Array(sticks).buffer)]),
  ]);
  return guestProgram({ steps, expected, tail: WAIT_FOR_STATES });
}

async function run(page: Page, states: readonly GuestState[]): Promise<void> {
  const input = page.getByTestId("load-input");
  await input.setInputFiles({ name: "input.nro", mimeType: "application/octet-stream", buffer: inputNro(states) });
  await expect(page.getByText("Loaded input.nro.")).toBeAttached({ timeout: 15_000 });
}

const guestVtMs = (page: Page): Promise<number> => page.evaluate(() => window.__VOLAND_E2E__?.guestVtMs?.() ?? -1);

/* Virtual ms in which a waiting program looks at its controller many times. */
const LOOK_MS = 60;

async function letProgramLook(page: Page): Promise<void> {
  await page.evaluate(() => new Promise<void>(done => requestAnimationFrame(() => requestAnimationFrame(() => done()))));
  const start = await guestVtMs(page);
  await expect.poll(() => guestVtMs(page), { timeout: 15_000 }).toBeGreaterThan(start + LOOK_MS);
}

/* hid's bits: a stick that is pushed also presses its four direction buttons. */
const A = 0x1;
const B = 0x2;
const L = 0x40;
const R = 0x80;
const LEFT = 0x1000;
const STICK_L_UP = 0x20000;
const STICK_R_RIGHT = 0x400000;

/*
 * §18: what the player does on the page reaches a running program through
 * the input region, hid and hid's shared memory. The program ends only if
 * it sees exactly the expected states, in order.
 */
test("a running program sees the keyboard, and sees it let go", async ({ page }) => {
  await openForPrograms(page);
  await run(page, [
    { buttons: A | L | LEFT | STICK_L_UP, sticks: [0, 32767, 0, 0] },
    AT_REST,
    { buttons: B, sticks: [0, 0, 0, 0] },
    { buttons: R, sticks: [0, 0, 0, 0] },
    { buttons: A, sticks: [0, 0, 0, 0] },
  ]);
  await letProgramLook(page);
  expect(await driverEnd(page)).toBeUndefined();

  for (const key of ["l", "q", "ArrowLeft", "w"]) await page.keyboard.down(key);
  await letProgramLook(page);
  /* The page loses the keyboard: no keyup arrives, yet nothing stays held. */
  await page.evaluate(() => window.dispatchEvent(new Event("blur")));
  await letProgramLook(page);
  expect(await driverEnd(page)).toBeUndefined();
  await page.keyboard.down("k");
  await letProgramLook(page);
  await page.keyboard.up("k");
  await page.keyboard.down("o");
  await letProgramLook(page);
  for (const key of ["o", "l", "q", "ArrowLeft", "w"]) await page.keyboard.up(key);
  /* With Ctrl it is the browser's, not the program's. */
  await page.keyboard.down("Control");
  await page.keyboard.down("l");
  await letProgramLook(page);
  expect(await driverEnd(page)).toBeUndefined();
  await page.keyboard.up("l");
  await page.keyboard.up("Control");

  await page.keyboard.down("l");
  await expect.poll(() => driverEnd(page), { timeout: 15_000 }).toBe(STOPPED_ALL_EXITED);
});

test("a running program sees a gamepad, with the right button as A", async ({ page }) => {
  await page.addInitScript(() => {
    const held = { pressed: true, touched: true, value: 1 };
    const free = { pressed: false, touched: false, value: 0 };
    const gamepad = {
      id: "test", index: 2, connected: true, mapping: "standard", timestamp: 0,
      buttons: Array.from({ length: 17 }, (_, i) => (i === 1 ? held : free)),
      axes: [0.02, -0.02, 1, 0],
    };
    Object.defineProperty(navigator, "getGamepads", { value: () => [null, null, gamepad, null] });
  });
  await openForPrograms(page);
  await run(page, [{ buttons: A | STICK_R_RIGHT, sticks: [0, 0, 32767, 0] }]);
  await expect.poll(() => driverEnd(page), { timeout: 15_000 }).toBe(STOPPED_ALL_EXITED);
});

test("keys stay with the page while no program runs", async ({ page }) => {
  await openForPrograms(page);
  const taken = (): Promise<boolean> => page.evaluate(
    () => !document.body.dispatchEvent(new KeyboardEvent("keydown", { code: "ArrowDown", bubbles: true, cancelable: true })));
  expect(await taken()).toBe(false);
  await run(page, [{ buttons: 0x8000, sticks: [0, 0, 0, 0] }]);
  const inControl = await page.getByTestId("load-input").evaluate(
    control => !control.dispatchEvent(new KeyboardEvent("keydown", { code: "ArrowDown", bubbles: true, cancelable: true })));
  expect(inControl).toBe(false);
  expect(await taken()).toBe(true);
  await expect.poll(() => driverEnd(page), { timeout: 15_000 }).toBe(STOPPED_ALL_EXITED);
  expect(await taken()).toBe(false);
});
