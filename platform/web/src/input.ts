/**
 * Turns gamepads and held keys into the controllers of the input region
 * (docs/DESIGN.md §18 "Sources" and "Controller mapping").
 *
 * Buttons are matched by position, not by label: the bottom face button of
 * any pad is the Switch's B. The Standard Gamepad layout is itself
 * positional, so a Switch Pro Controller needs no table of its own, except
 * in Safari, which numbers that one's face buttons by label.
 *
 * Pure: src/input-capture.ts reads the browser and writes the region, so
 * tests/unit/input.test.ts runs this under Node.
 */
import { INPUT_AXIS_COUNT, INPUT_BUTTON, INPUT_SLOT_COUNT } from "../bindings/input_region.ts";

/** One controller. Sticks as in the region: up and right positive, ±32767. */
export interface PadState {
  readonly buttons: number;
  /** Left x, left y, right x, right y (INPUT_AXIS order). */
  readonly axes: readonly [number, number, number, number];
}

/** The part of the browser's Gamepad that is read. */
export interface GamepadSnapshot {
  readonly id: string;
  readonly index: number;
  readonly connected: boolean;
  readonly mapping: string;
  readonly buttons: readonly { readonly pressed: boolean }[];
  readonly axes: readonly number[];
}

/** The gamepad (Gamepad.index) that holds each controller slot, or null. */
export type SlotOwners = readonly (number | null)[];

export const NO_OWNERS: SlotOwners = Array.from({ length: INPUT_SLOT_COUNT }, () => null);

/* The keyboard always plays as player 1, along with the first gamepad. */
const KEYBOARD_SLOT = 0;

const STICK_MAX = 32767;
/* Radius, of 1, in which a worn stick at rest may sit. */
const STICK_DEADZONE = 0.1;

/* Standard Gamepad button index -> Switch button. 16, the guide button, is
 * left out: Home belongs to the system, not to a program. */
const GAMEPAD_BUTTONS: readonly number[] = [
  INPUT_BUTTON.B, INPUT_BUTTON.A, INPUT_BUTTON.Y, INPUT_BUTTON.X, // bottom, right, left, top
  INPUT_BUTTON.L, INPUT_BUTTON.R, INPUT_BUTTON.ZL, INPUT_BUTTON.ZR,
  INPUT_BUTTON.Minus, INPUT_BUTTON.Plus,
  INPUT_BUTTON.StickL, INPUT_BUTTON.StickR,
  INPUT_BUTTON.Up, INPUT_BUTTON.Down, INPUT_BUTTON.Left, INPUT_BUTTON.Right,
];

/* Safari has button 0 be Apple's "Button A" and so on. On this controller
 * Apple goes by the label, so 0 is A, on the right, and not the bottom one.
 * Other browsers number it by position, and call it something else. */
const SAFARI_PRO_CONTROLLER_ID = "Pro Controller Extended Gamepad";
const LABELLED_FACE_BUTTONS: readonly number[] = [
  INPUT_BUTTON.A, INPUT_BUTTON.B, INPUT_BUTTON.X, INPUT_BUTTON.Y,
];
const SAFARI_PRO_CONTROLLER_BUTTONS: readonly number[] = [
  ...LABELLED_FACE_BUTTONS, ...GAMEPAD_BUTTONS.slice(LABELLED_FACE_BUTTONS.length),
];

/* KeyboardEvent.code -> Switch button: physical keys, whatever the layout. */
const KEY_BUTTONS: Readonly<Record<string, number>> = {
  KeyL: INPUT_BUTTON.A,
  KeyK: INPUT_BUTTON.B,
  KeyI: INPUT_BUTTON.X,
  KeyJ: INPUT_BUTTON.Y,
  KeyQ: INPUT_BUTTON.L,
  KeyO: INPUT_BUTTON.R,
  KeyE: INPUT_BUTTON.ZL,
  KeyU: INPUT_BUTTON.ZR,
  KeyX: INPUT_BUTTON.StickL,
  KeyM: INPUT_BUTTON.StickR,
  Enter: INPUT_BUTTON.Plus,
  Backspace: INPUT_BUTTON.Minus,
  ArrowUp: INPUT_BUTTON.Up,
  ArrowDown: INPUT_BUTTON.Down,
  ArrowLeft: INPUT_BUTTON.Left,
  ArrowRight: INPUT_BUTTON.Right,
};

interface StickKeys { readonly up: string; readonly down: string; readonly left: string; readonly right: string }
const LEFT_STICK_KEYS: StickKeys = { up: "KeyW", down: "KeyS", left: "KeyA", right: "KeyD" };
const RIGHT_STICK_KEYS: StickKeys = { up: "KeyT", down: "KeyG", left: "KeyF", right: "KeyH" };

/** What the shell tells the player. Names are of a US keyboard. */
export const KEYBOARD_HELP: readonly { readonly control: string; readonly keys: string }[] = [
  { control: "Left stick", keys: "W A S D" },
  { control: "Right stick", keys: "T F G H" },
  { control: "D-pad", keys: "Arrow keys" },
  { control: "A / B / X / Y", keys: "L / K / I / J" },
  { control: "L / R", keys: "Q / O" },
  { control: "ZL / ZR", keys: "E / U" },
  { control: "+ / −", keys: "Enter / Backspace" },
  { control: "Stick press", keys: "X / M" },
];

const MAPPED_KEYS: ReadonlySet<string> = new Set([
  ...Object.keys(KEY_BUTTONS),
  ...Object.values(LEFT_STICK_KEYS) as string[],
  ...Object.values(RIGHT_STICK_KEYS) as string[],
]);

export function isMappedKey(code: string): boolean {
  return MAPPED_KEYS.has(code);
}

/** A stick from a position with up positive: no drift at rest, no further
 * than the rim, and a smooth start past the dead zone. */
function stick(x: number, y: number): readonly [number, number] {
  const distance = Math.hypot(x, y);
  if (!(distance > STICK_DEADZONE)) return [0, 0]; // also for NaN
  const travel = (Math.min(distance, 1) - STICK_DEADZONE) / (1 - STICK_DEADZONE);
  const scale = (travel * STICK_MAX) / distance;
  /* `+ 0` turns -0 into 0. */
  return [Math.round(x * scale) + 0, Math.round(y * scale) + 0];
}

/** Reads a gamepad with the "standard" mapping, whose sticks have down positive. */
export function padFromGamepad(gamepad: GamepadSnapshot): PadState {
  const table = gamepad.id === SAFARI_PRO_CONTROLLER_ID ? SAFARI_PRO_CONTROLLER_BUTTONS : GAMEPAD_BUTTONS;
  const buttons = table.reduce(
    (held, button, index) => (gamepad.buttons[index]?.pressed === true ? held | button : held), 0);
  const [leftX = 0, leftY = 0, rightX = 0, rightY = 0] = gamepad.axes;
  return { buttons, axes: [...stick(leftX, -leftY), ...stick(rightX, -rightY)] };
}

function stickFromKeys(held: ReadonlySet<string>, keys: StickKeys): readonly [number, number] {
  const direction = (positive: string, negative: string): number =>
    Number(held.has(positive)) - Number(held.has(negative));
  return stick(direction(keys.right, keys.left), direction(keys.up, keys.down));
}

/** `held` has the KeyboardEvent.code of every key that is down. */
export function padFromKeys(held: ReadonlySet<string>): PadState {
  let buttons = 0;
  for (const code of held) buttons |= KEY_BUTTONS[code] ?? 0;
  return { buttons, axes: [...stickFromKeys(held, LEFT_STICK_KEYS), ...stickFromKeys(held, RIGHT_STICK_KEYS)] };
}

/** Two devices as one controller; a stick is `first`'s unless that one rests. */
export function mergePads(first: PadState, second: PadState): PadState {
  const [lx, ly, rx, ry] = first.axes;
  const [otherLx, otherLy, otherRx, otherRy] = second.axes;
  const left = lx !== 0 || ly !== 0 ? [lx, ly] as const : [otherLx, otherLy] as const;
  const right = rx !== 0 || ry !== 0 ? [rx, ry] as const : [otherRx, otherRy] as const;
  return { buttons: first.buttons | second.buttons, axes: [...left, ...right] };
}

export function isUsable(gamepad: GamepadSnapshot): boolean {
  return gamepad.connected && gamepad.mapping === "standard";
}

/** A gamepad keeps its slot until it goes; a new one takes the first free
 * slot. Those beyond the last slot wait for one. */
export function assignSlots(owners: SlotOwners, gamepads: readonly GamepadSnapshot[]): SlotOwners {
  const present = gamepads.filter(isUsable).map(gamepad => gamepad.index);
  const kept = owners.map(owner => (owner !== null && present.includes(owner) ? owner : null));
  const waiting = present.filter(index => !kept.includes(index));
  let next = 0;
  return kept.map(owner => owner ?? waiting[next++] ?? null);
}

/** Every slot's controller, or null where there is none. */
export function composeSlots(
  owners: SlotOwners,
  gamepads: readonly GamepadSnapshot[],
  held: ReadonlySet<string>,
): readonly (PadState | null)[] {
  return owners.map((owner, slot) => {
    const gamepad = owner === null ? undefined : gamepads.find(candidate => candidate.index === owner);
    const pad = gamepad === undefined ? null : padFromGamepad(gamepad);
    if (slot !== KEYBOARD_SLOT) return pad;
    const keys = padFromKeys(held);
    return pad === null ? keys : mergePads(keys, pad);
  });
}

export function samePad(a: PadState | null, b: PadState | null): boolean {
  if (a === null || b === null) return a === b;
  return a.buttons === b.buttons && a.axes.every((value, i) => value === b.axes[i]);
}

/** The region's eight axes; the last four are unused (§18). */
export function regionAxes(pad: PadState): readonly number[] {
  return Array.from({ length: INPUT_AXIS_COUNT }, (_, i) => pad.axes[i] ?? 0);
}
