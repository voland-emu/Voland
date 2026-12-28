/**
 * §14's rate control. The host's sound clock and the guest's virtual time are
 * two clocks, so at a fixed rate the ring would run full or dry sooner or
 * later. The player takes slightly more or fewer frames than it plays, by a
 * ratio that a PI controller keeps such that the ring stays half full. Pure.
 */
import { AUDIO_RING_CAPACITY_FRAMES } from "../bindings/audio_ring.ts";

export const SETPOINT_FRAMES = AUDIO_RING_CAPACITY_FRAMES / 2;

/* The change of pitch nobody hears. */
const MAX_DEVIATION = 0.01;
/* Per block of 128 frames, with the error as a share of the setpoint. These
 * two damp the loop critically, with a time constant of about 9 s: the fill
 * jumps by a tick or more whenever the core runs, and must not be heard. */
const PROPORTIONAL_GAIN = 0.01;
const INTEGRAL_GAIN = 1.56e-6;

export interface RateState {
  /** What the controller has learned about the two clocks. */
  readonly integral: number;
  /** Frames to take from the ring for each frame played. */
  readonly ratio: number;
}

export const INITIAL_RATE: RateState = { integral: 0, ratio: 1 };

const limit = (value: number): number => Math.min(MAX_DEVIATION, Math.max(-MAX_DEVIATION, value));

/** The next ratio, 0.99 to 1.01, from the fill's distance to SETPOINT_FRAMES. */
export function nextRate(state: RateState, fillFrames: number): RateState {
  const error = (fillFrames - SETPOINT_FRAMES) / SETPOINT_FRAMES;
  const integral = limit(state.integral + INTEGRAL_GAIN * error);
  return { integral, ratio: 1 + limit(PROPORTIONAL_GAIN * error + integral) };
}
