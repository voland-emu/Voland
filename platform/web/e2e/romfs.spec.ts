import { expect, test } from "@playwright/test";

import {
  COMPARE, DATA_GVA, EXPECTED, READ, SEND, SLOT_DISCARD, SLOT_FIRST_FREE, SLOT_SM, STOPPED_ALL_EXITED, STOPPED_BREAKPOINT,
  driverEnd, guestProgram, openForPrograms, request, u64s, type Step,
} from "./guest-program";

const SLOT_FSP = SLOT_FIRST_FREE;
const SLOT_STORAGE = SLOT_FIRST_FREE + 1;

const ROMFS = Buffer.from("this is read while the program runs", "latin1");

/** Opens its own RomFS through fsp-srv, reads it, and checks that it got `expected`. */
function romfsNro(expected: Buffer): Buffer {
  const steps: readonly Step[] = [
    { session: SLOT_SM, save: SLOT_FSP, kind: SEND, message: request(1, Buffer.from("fsp-srv\0", "latin1")) },
    { session: SLOT_FSP, save: SLOT_STORAGE, kind: SEND, message: request(200, Buffer.alloc(0)) },
    {
      session: SLOT_STORAGE, save: SLOT_DISCARD, kind: SEND,
      message: request(0, u64s(0, ROMFS.length), { out: { gva: DATA_GVA + READ, size: ROMFS.length } }),
    },
    {
      session: SLOT_DISCARD, save: SLOT_DISCARD, kind: COMPARE,
      message: u64s(DATA_GVA + READ, DATA_GVA + EXPECTED, expected.length),
    },
  ];
  return guestProgram({ steps, expected, romfs: ROMFS });
}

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
    const input = await openForPrograms(page);
    await input.setInputFiles({ name: "romfs.nro", mimeType: "application/octet-stream", buffer: romfsNro(expected) });
    await expect.poll(() => driverEnd(page), { timeout: 15_000 }).toBe(end);
  });
}
