/**
 * JS side of the §18 input and output regions. Mirrors
 * core/hle/services/hid/input_region.h offset for offset: the main thread
 * is the input writer (seqlock: odd, payload, even) and the output reader,
 * through views over the one shared WebAssembly.Memory. Nothing here
 * allocates per call beyond the returned snapshot, and nothing goes over
 * postMessage (rule 6).
 */
import type { MemoryLayout } from "./layout.ts";

export const INPUT_SLOT_COUNT = 8;
export const INPUT_SLOT_BYTES = 64;
export const INPUT_AXIS_COUNT = 8;
export const INPUT_TOUCH_MAX_POINTS = 10;
export const INPUT_TOUCH_POINT_BYTES = 12;
export const INPUT_TOUCH_BYTES = 128;
export const OUTPUT_SLOT_BYTES = 32;
export const SEQLOCK_MAX_READ_RETRIES = 8;

/** Bits of InputPad.buttons, by the Switch's own labels. */
export const INPUT_BUTTON = {
  A: 1 << 0,
  B: 1 << 1,
  X: 1 << 2,
  Y: 1 << 3,
  StickL: 1 << 4,
  StickR: 1 << 5,
  L: 1 << 6,
  R: 1 << 7,
  ZL: 1 << 8,
  ZR: 1 << 9,
  Plus: 1 << 10,
  Minus: 1 << 11,
  Left: 1 << 12,
  Up: 1 << 13,
  Right: 1 << 14,
  Down: 1 << 15,
} as const;

/** Indexes of InputPad.axes: +x right, +y up, full scale 32767. */
export const INPUT_AXIS = { LeftX: 0, LeftY: 1, RightX: 2, RightY: 3 } as const;

/** The controller a player chose to be; Auto takes the best the program supports. */
export const INPUT_STYLE = { Auto: 0, Pro: 1, Handheld: 2, JoyDual: 3, JoyLeft: 4, JoyRight: 5 } as const;
export type InputStyle = (typeof INPUT_STYLE)[keyof typeof INPUT_STYLE];

const FLAG_CONNECTED = 1;
const FLAG_STYLE_SHIFT = 1;

/** InputPad.flags of a connected controller; 0 is none. */
export function connectedFlags(style: InputStyle): number {
  return FLAG_CONNECTED | (style << FLAG_STYLE_SHIFT);
}

const PAD_BUTTONS = 4;
const PAD_AXES = 8;
const PAD_FLAGS = 24;
const PAD_MOTION_SAMPLE = 28;
const PAD_ACCEL = 32;
const PAD_GYRO = 44;
const TOUCH_COUNT = 4;
const TOUCH_POINTS = 8;
const OUTPUT_LOW_BAND = 4;
const OUTPUT_HIGH_BAND = 12;
const OUTPUT_LEDS = 20;

const LITTLE_ENDIAN = true;

export interface InputPad {
  readonly buttons: number;
  readonly axes: readonly number[];
  readonly flags: number;
  readonly motionSample: number;
  readonly accel: readonly [number, number, number];
  readonly gyro: readonly [number, number, number];
}

export interface TouchPoint {
  readonly id: number;
  readonly x: number;
  readonly y: number;
}

export interface OutputBand {
  readonly amplitude: number;
  readonly frequencyHz: number;
}

export interface OutputPad {
  readonly low: OutputBand;
  readonly high: OutputBand;
  readonly leds: number;
}

function checkSlot(slot: number): void {
  if (!Number.isInteger(slot) || slot < 0 || slot >= INPUT_SLOT_COUNT) {
    throw new RangeError(`controller slot ${slot} is outside 0..${INPUT_SLOT_COUNT - 1}`);
  }
}

/** Runs `write` between the odd and even sequence bumps of the `bytes`-long block at `offset`. */
function seqlockWrite(
  memory: WebAssembly.Memory,
  offset: number,
  bytes: number,
  write: (view: DataView) => void,
): void {
  const seq = new Int32Array(memory.buffer, offset, 1);
  const view = new DataView(memory.buffer, offset, bytes);
  Atomics.store(seq, 0, (Atomics.load(seq, 0) + 1) | 0);
  write(view);
  Atomics.store(seq, 0, (Atomics.load(seq, 0) + 1) | 0);
}

/** Copies a consistent snapshot of the block, or null if still torn after the bounded retries. */
function seqlockRead<T>(
  memory: WebAssembly.Memory,
  offset: number,
  bytes: number,
  decode: (view: DataView) => T,
): T | null {
  const seq = new Int32Array(memory.buffer, offset, 1);
  for (let attempt = 0; attempt < SEQLOCK_MAX_READ_RETRIES; attempt++) {
    const before = Atomics.load(seq, 0);
    if ((before & 1) !== 0) continue;
    const copy = new DataView(memory.buffer.slice(offset, offset + bytes));
    if (Atomics.load(seq, 0) === before) return decode(copy);
  }
  return null;
}

/** Main thread, each rAF: publish one controller's state. */
export function writePad(memory: WebAssembly.Memory, layout: MemoryLayout, slot: number, pad: InputPad): void {
  checkSlot(slot);
  const offset = layout.inputRegionBase + slot * INPUT_SLOT_BYTES;
  seqlockWrite(memory, offset, INPUT_SLOT_BYTES, view => {
    view.setUint32(PAD_BUTTONS, pad.buttons, LITTLE_ENDIAN);
    for (let i = 0; i < INPUT_AXIS_COUNT; i++) view.setInt16(PAD_AXES + i * 2, pad.axes[i] ?? 0, LITTLE_ENDIAN);
    view.setUint32(PAD_FLAGS, pad.flags, LITTLE_ENDIAN);
    view.setUint32(PAD_MOTION_SAMPLE, pad.motionSample, LITTLE_ENDIAN);
    for (let i = 0; i < 3; i++) {
      view.setFloat32(PAD_ACCEL + i * 4, pad.accel[i] ?? 0, LITTLE_ENDIAN);
      view.setFloat32(PAD_GYRO + i * 4, pad.gyro[i] ?? 0, LITTLE_ENDIAN);
    }
  });
}

/** Main thread, each rAF: publish the touch block. At most INPUT_TOUCH_MAX_POINTS points. */
export function writeTouch(memory: WebAssembly.Memory, layout: MemoryLayout, points: readonly TouchPoint[]): void {
  if (points.length > INPUT_TOUCH_MAX_POINTS) {
    throw new RangeError(`${points.length} touch points exceeds ${INPUT_TOUCH_MAX_POINTS}`);
  }
  const offset = layout.inputRegionBase + INPUT_SLOT_COUNT * INPUT_SLOT_BYTES;
  seqlockWrite(memory, offset, INPUT_TOUCH_BYTES, view => {
    view.setUint32(TOUCH_COUNT, points.length, LITTLE_ENDIAN);
    points.forEach((point, i) => {
      const at = TOUCH_POINTS + i * INPUT_TOUCH_POINT_BYTES;
      view.setUint32(at, point.id, LITTLE_ENDIAN);
      view.setFloat32(at + 4, point.x, LITTLE_ENDIAN);
      view.setFloat32(at + 8, point.y, LITTLE_ENDIAN);
    });
  });
}

/** Main thread, each rAF: read rumble and LED state the CPU worker published, or null if torn. */
export function readOutputPad(memory: WebAssembly.Memory, layout: MemoryLayout, slot: number): OutputPad | null {
  checkSlot(slot);
  const offset = layout.outputRegionBase + slot * OUTPUT_SLOT_BYTES;
  return seqlockRead(memory, offset, OUTPUT_SLOT_BYTES, view => ({
    low: {
      amplitude: view.getFloat32(OUTPUT_LOW_BAND, LITTLE_ENDIAN),
      frequencyHz: view.getFloat32(OUTPUT_LOW_BAND + 4, LITTLE_ENDIAN),
    },
    high: {
      amplitude: view.getFloat32(OUTPUT_HIGH_BAND, LITTLE_ENDIAN),
      frequencyHz: view.getFloat32(OUTPUT_HIGH_BAND + 4, LITTLE_ENDIAN),
    },
    leds: view.getUint32(OUTPUT_LEDS, LITTLE_ENDIAN),
  }));
}
