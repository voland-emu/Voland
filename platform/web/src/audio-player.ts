/**
 * The consumer of the audio ring (§14), one block at a time, on plain arrays:
 * the worklet is a shell around it and Node tests it.
 *
 * It is silent until the ring holds SETPOINT_FRAMES (43 ms), then plays at
 * nextRate's ratio, through the cubic that core/audio/audio_dsp.c uses. Where
 * more has piled up than that, as before the page may play sound, it starts
 * with the newest. When the ring runs dry the rest of the block is silent and
 * it waits for SETPOINT_FRAMES again; that is an underrun if the program is
 * still playing. What a program leaves behind when it stops is played however
 * short it is. It never waits.
 */
import {
  AUDIO_RING_ACTIVE_WORD,
  AUDIO_RING_CAPACITY_FRAMES,
  AUDIO_RING_CHANNELS,
  AUDIO_RING_READ_WORD,
  AUDIO_RING_UNDERRUNS_WORD,
  audioRingFill,
  type AudioRingViews,
} from "../bindings/audio_ring.ts";
import { INITIAL_RATE, nextRate, SETPOINT_FRAMES, type RateState } from "./audio-rate.ts";

const HISTORY_FRAMES = 4;

/** Catmull-Rom: from b to c, `t` of the way. */
function interpolate(a: number, b: number, c: number, d: number, t: number): number {
  return b + 0.5 * t * (c - a + t * (2 * a - 5 * b + 4 * c - d + t * (3 * (b - c) + d - a)));
}

export class AudioPlayer {
  readonly #views: AudioRingViews;
  /* The last HISTORY_FRAMES frames taken, oldest first, interleaved. */
  readonly #history = new Float32Array(HISTORY_FRAMES * AUDIO_RING_CHANNELS);
  #position = 0; /* between the two frames in the middle, 0 to 1 */
  #rate: RateState = INITIAL_RATE;
  #playing = false;

  constructor(views: AudioRingViews) {
    this.#views = views;
  }

  /** Fills both arrays, which are of one length. */
  render(left: Float32Array, right: Float32Array): void {
    const fill = audioRingFill(this.#views);
    const available = this.#playing ? fill : this.#start(fill);
    const played = this.#playing ? this.#play(left, right, available) : 0;
    left.fill(0, played);
    right.fill(0, played);
  }

  #isActive(): boolean {
    return Atomics.load(this.#views.words, AUDIO_RING_ACTIVE_WORD) !== 0;
  }

  /** Starts if there is enough. The frames there are to play. */
  #start(fill: number): number {
    if (fill < SETPOINT_FRAMES && (fill === 0 || this.#isActive())) return 0;
    const skipped = Math.max(0, fill - SETPOINT_FRAMES);
    Atomics.add(this.#views.words, AUDIO_RING_READ_WORD, skipped);
    this.#history.fill(0);
    this.#position = 0;
    this.#playing = true;
    return fill - skipped;
  }

  /** The number of frames made; fewer than asked for once it ran dry. */
  #play(left: Float32Array, right: Float32Array, available: number): number {
    const { words, samples } = this.#views;
    const h = this.#history;
    const first = Atomics.load(words, AUDIO_RING_READ_WORD);
    this.#rate = nextRate(this.#rate, available);
    let taken = 0;
    let made = 0;
    while (made < left.length) {
      const next = this.#position + this.#rate.ratio;
      const steps = Math.floor(next);
      if (taken + steps > available) break;
      for (let step = 0; step < steps; step += 1) {
        const slot = ((first + taken) & (AUDIO_RING_CAPACITY_FRAMES - 1)) * AUDIO_RING_CHANNELS;
        h.copyWithin(0, AUDIO_RING_CHANNELS);
        h[6] = samples[slot] ?? 0;
        h[7] = samples[slot + 1] ?? 0;
        taken += 1;
      }
      this.#position = next - steps;
      left[made] = interpolate(h[0] ?? 0, h[2] ?? 0, h[4] ?? 0, h[6] ?? 0, this.#position);
      right[made] = interpolate(h[1] ?? 0, h[3] ?? 0, h[5] ?? 0, h[7] ?? 0, this.#position);
      made += 1;
    }
    Atomics.add(words, AUDIO_RING_READ_WORD, taken); /* only now may the core write there */
    if (made < left.length) {
      this.#playing = false;
      if (this.#isActive()) Atomics.add(words, AUDIO_RING_UNDERRUNS_WORD, 1);
    }
    return made;
  }
}
