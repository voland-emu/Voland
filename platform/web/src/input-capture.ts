/**
 * The main thread's input loop (docs/DESIGN.md §18): each animation frame
 * it reads the gamepads and the held keys, and writes the controllers that
 * changed into the input region in linear memory. Nothing is posted to a
 * worker (rule 6). The mapping is in src/input.ts.
 *
 * Keys are taken only while a program runs, and never from a form control
 * or together with Ctrl, Alt or Meta, so the shell and the browser's own
 * shortcuts keep working. Keys held when the page loses the keyboard are
 * let go, since their keyup goes elsewhere.
 */
import { INPUT_STYLE, connectedFlags, writePad, type InputPad } from "@bindings/input_region";
import type { MemoryLayout } from "@bindings/layout";
import {
  NO_OWNERS, assignSlots, composeSlots, isMappedKey, isUsable, regionAxes, samePad,
  type GamepadSnapshot, type PadState, type SlotOwners,
} from "./input";
import { appendLogLine } from "./log";

export interface InputCapture {
  /** Whether a program runs, and so whether keys go to it. */
  setRunning(running: boolean): void;
}

const NO_MOTION = [0, 0, 0] as const;
const INTERACTIVE = "a[href], button, input, select, summary, textarea, [contenteditable]";

function regionPad(pad: PadState | null): InputPad {
  return {
    buttons: pad?.buttons ?? 0,
    axes: pad === null ? [] : regionAxes(pad),
    flags: pad === null ? 0 : connectedFlags(INPUT_STYLE.Auto),
    motionSample: 0,
    accel: NO_MOTION,
    gyro: NO_MOTION,
  };
}

function isForShell(event: KeyboardEvent): boolean {
  return event.target instanceof Element && event.target.closest(INTERACTIVE) !== null;
}

export function startInputCapture(memory: WebAssembly.Memory, layout: MemoryLayout): InputCapture {
  const held = new Set<string>();
  const refused = new Set<string>();
  let running = false;
  let owners: SlotOwners = NO_OWNERS;
  let written: readonly (PadState | null)[] = owners.map(() => null);

  const readGamepads = (): readonly GamepadSnapshot[] => {
    const gamepads = navigator.getGamepads().filter((gamepad): gamepad is Gamepad => gamepad !== null);
    for (const gamepad of gamepads) {
      if (!gamepad.connected || isUsable(gamepad) || refused.has(gamepad.id)) continue;
      refused.add(gamepad.id);
      appendLogLine("warn", `gamepad ignored, the browser does not know its button layout: ${gamepad.id}`);
    }
    return gamepads;
  };

  const update = (): void => {
    const gamepads = readGamepads();
    owners = assignSlots(owners, gamepads);
    const slots = composeSlots(owners, gamepads, held);
    slots.forEach((pad, slot) => {
      if (!samePad(pad, written[slot] ?? null)) writePad(memory, layout, slot, regionPad(pad));
    });
    written = slots;
  };

  const onFrame = (): void => {
    update();
    requestAnimationFrame(onFrame);
  };

  window.addEventListener("keydown", (event) => {
    if (event.ctrlKey || event.altKey || event.metaKey) {
      held.clear(); // macOS sends no keyup for a key released while Meta is down
      return;
    }
    if (!running || !isMappedKey(event.code) || isForShell(event)) return;
    held.add(event.code);
    event.preventDefault(); // no scrolling, no quick find
  });
  window.addEventListener("keyup", (event) => { held.delete(event.code); });
  window.addEventListener("blur", () => { held.clear(); });
  /* No animation frame comes while the page is hidden, so the program would
   * resume with the old state for a moment. */
  document.addEventListener("visibilitychange", () => {
    held.clear();
    update();
  });

  onFrame();
  return {
    setRunning: (value) => {
      running = value;
      if (!value) held.clear();
    },
  };
}
