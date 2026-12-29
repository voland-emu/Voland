/**
 * Unit tests for the page's side of the audio ring (§14): the bindings
 * against core/audio/audio_ring.h, the rate controller and the player.
 */
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { test } from "node:test";

import * as ring from "../../bindings/audio_ring.ts";
import { AudioPlayer } from "../../src/audio-player.ts";
import { INITIAL_RATE, nextRate, SETPOINT_FRAMES, type RateState } from "../../src/audio-rate.ts";

const BLOCK = 128;
const BASE = 256;

function define(path: string, name: string): number {
  const text = readFileSync(new URL(`../../../../core/${path}`, import.meta.url), "utf8");
  const match = new RegExp(`#define ${name} (?:\\(\\(uint64_t\\))?(\\d+)`).exec(text);
  assert.ok(match, `no ${name} in ${path}`);
  return Number(match[1]);
}

test("the offsets are audio_ring.h's", () => {
  const header = "audio/audio_ring.h";
  assert.equal(ring.AUDIO_RING_WRITE_WORD * 4, define(header, "AUDIO_RING_WRITE_OFFSET"));
  assert.equal(ring.AUDIO_RING_READ_WORD * 4, define(header, "AUDIO_RING_READ_OFFSET"));
  assert.equal(ring.AUDIO_RING_ACTIVE_WORD * 4, define(header, "AUDIO_RING_ACTIVE_OFFSET"));
  assert.equal(ring.AUDIO_RING_DROPPED_WORD * 4, define(header, "AUDIO_RING_DROPPED_OFFSET"));
  assert.equal(ring.AUDIO_RING_UNDERRUNS_WORD * 4, define(header, "AUDIO_RING_UNDERRUNS_OFFSET"));
  assert.equal(ring.AUDIO_RING_DATA_OFFSET, define(header, "AUDIO_RING_DATA_OFFSET"));
  assert.equal(ring.AUDIO_RING_SAMPLE_RATE_HZ, define(header, "AUDIO_RING_SAMPLE_RATE_HZ"));
  assert.equal(ring.AUDIO_RING_CAPACITY_FRAMES, define("common/layout.h", "LAYOUT_AUDIO_RING_CAPACITY_FRAMES"));
  assert.equal(ring.AUDIO_RING_CHANNELS, define("common/layout.h", "LAYOUT_AUDIO_RING_CHANNELS"));
});

test("the controller finds a clock that is off, and stays within 1%", () => {
  for (const offset of [-0.005, -0.0001, 0, 0.0001, 0.005]) {
    let state: RateState = INITIAL_RATE;
    let fill = SETPOINT_FRAMES;
    /* Two minutes of blocks; the core writes 5 ms at a time. */
    let owed = 0;
    for (let block = 0; block < 45_000; block += 1) {
      owed += BLOCK * (1 + offset);
      if (owed >= 240) {
        fill += 240;
        owed -= 240;
      }
      state = nextRate(state, fill);
      assert.ok(state.ratio >= 0.99 && state.ratio <= 1.01);
      fill -= BLOCK * state.ratio;
      assert.ok(fill > 500 && fill < 3600, `clock off by ${offset}: ${fill} frames after ${block} blocks`);
    }
    assert.ok(Math.abs(fill - SETPOINT_FRAMES) < 300, `clock off by ${offset}: ends at ${fill}`);
    assert.ok(Math.abs(state.ratio - 1 - offset) < 0.0015);
  }
});

test("the controller does not wind up", () => {
  let state: RateState = INITIAL_RATE;
  for (let block = 0; block < 100_000; block += 1) state = nextRate(state, ring.AUDIO_RING_CAPACITY_FRAMES);
  assert.equal(state.ratio, 1.01);
  for (let block = 0; block < 100_000; block += 1) state = nextRate(state, 0);
  assert.equal(state.ratio, 0.99);
});

interface Rig {
  readonly views: ring.AudioRingViews;
  readonly player: AudioPlayer;
  readonly left: Float32Array;
  readonly right: Float32Array;
}

function rig(startIndex = 0): Rig {
  const views = ring.audioRingViews(new SharedArrayBuffer(BASE + 64 + 4096 * 8), BASE);
  views.words[ring.AUDIO_RING_WRITE_WORD] = startIndex;
  views.words[ring.AUDIO_RING_READ_WORD] = startIndex;
  views.words[ring.AUDIO_RING_ACTIVE_WORD] = 1;
  return { views, player: new AudioPlayer(views), left: new Float32Array(BLOCK), right: new Float32Array(BLOCK) };
}

/** The core's side: `count` frames of a level. */
function write({ views }: Rig, count: number, left: number, right: number): void {
  const at = Atomics.load(views.words, ring.AUDIO_RING_WRITE_WORD);
  for (let i = 0; i < count; i += 1) views.samples.set([left, right], ((at + i) & 4095) * 2);
  Atomics.add(views.words, ring.AUDIO_RING_WRITE_WORD, count);
}

const render = ({ player, left, right }: Rig): void => {
  left.fill(9);
  right.fill(9);
  player.render(left, right);
};

test("it starts at half a ring, runs dry, counts it once and starts again", () => {
  for (const start of [0, -1000 /* the indices wrap on the way */, 0x7fff_fc00]) {
    const r = rig(start);
    write(r, SETPOINT_FRAMES - 1, 0.5, -0.25);
    render(r);
    assert.ok(r.left.every((v) => v === 0) && r.right.every((v) => v === 0));
    assert.equal(ring.audioRingFill(r.views), SETPOINT_FRAMES - 1);

    write(r, 1, 0.5, -0.25);
    render(r);
    assert.ok(Math.abs((r.left[BLOCK - 1] ?? 0) - 0.5) < 1e-6 && Math.abs((r.right[BLOCK - 1] ?? 0) + 0.25) < 1e-6);
    for (let block = 0; block < 30; block += 1) render(r);
    assert.equal(ring.audioRingFill(r.views), 0);
    assert.ok(r.left.every((v) => v === 0));
    assert.equal(ring.audioRingStatus(r.views).underruns, 1);

    write(r, 100, 0.5, -0.25);
    render(r); /* too little to go on */
    assert.equal(ring.audioRingFill(r.views), 100);
    write(r, SETPOINT_FRAMES, 0.5, -0.25);
    render(r);
    assert.ok((r.left[BLOCK - 1] ?? 0) > 0.49);
    assert.equal(ring.audioRingStatus(r.views).underruns, 1);
  }
});

test("a sound that ended is played to its end, and is no underrun", () => {
  const r = rig();
  write(r, 300, 0.5, 0.5);
  r.views.words[ring.AUDIO_RING_ACTIVE_WORD] = 0;
  let loud = 0;
  for (let block = 0; block < 5; block += 1) {
    render(r);
    loud += r.left.filter((v) => v > 0.4).length;
  }
  assert.ok(loud > 290 && loud <= 304, `${loud} frames were played`);
  assert.equal(ring.audioRingFill(r.views), 0);
  assert.equal(ring.audioRingStatus(r.views).underruns, 0);
});

test("it starts with the newest half of a full ring", () => {
  const r = rig();
  write(r, SETPOINT_FRAMES, 0.1, 0.1);
  write(r, SETPOINT_FRAMES, 0.7, 0.7);
  render(r);
  assert.ok(Math.abs((r.left[BLOCK - 1] ?? 0) - 0.7) < 1e-6);
  assert.ok(r.left.every((v) => v <= 0.8));
});

test("a wave comes out as it went in", () => {
  const r = rig();
  const wave = (t: number): number => 0.5 * Math.sin((2 * Math.PI * t) / 100);
  const put = (count: number): void => {
    const at = Atomics.load(r.views.words, ring.AUDIO_RING_WRITE_WORD);
    for (let i = 0; i < count; i += 1) r.views.samples.set([wave(at + i), -wave(at + i)], ((at + i) & 4095) * 2);
    Atomics.add(r.views.words, ring.AUDIO_RING_WRITE_WORD, count);
  };
  put(SETPOINT_FRAMES + 1000); /* it starts with the newest half, at the start of a period */
  let worst = 0;
  let previous = 0;
  for (let block = 0; block < 2000; block += 1) {
    render(r);
    put(BLOCK);
    for (let i = 0; i < BLOCK; i += 1) {
      const value = r.left[i] ?? 0;
      assert.ok(Math.abs(value + (r.right[i] ?? 0)) < 1e-6);
      worst = Math.max(worst, Math.abs(value - previous));
      previous = value;
    }
  }
  /* The steepest step of the wave itself, and 1% more: no clicks. */
  assert.ok(worst < 0.5 * 2 * Math.PI / 100 * 1.015, `a step of ${worst}`);
  assert.equal(ring.audioRingStatus(r.views).underruns, 0);
});
