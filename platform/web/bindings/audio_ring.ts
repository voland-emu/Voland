/**
 * JS side of the audio ring (§14): the offsets of core/audio/audio_ring.h and
 * views on the region. The core writes frames, the audio worklet takes them.
 */

export const AUDIO_RING_SAMPLE_RATE_HZ = 48_000;
export const AUDIO_RING_CHANNELS = 2;
/** A power of two: frame n is in slot n % capacity. */
export const AUDIO_RING_CAPACITY_FRAMES = 4096;

/* Int32Array indices of the header's words. */
export const AUDIO_RING_WRITE_WORD = 0;
export const AUDIO_RING_READ_WORD = 1;
export const AUDIO_RING_ACTIVE_WORD = 2;
export const AUDIO_RING_DROPPED_WORD = 3;
export const AUDIO_RING_UNDERRUNS_WORD = 4;
/** Where the samples begin. */
export const AUDIO_RING_DATA_OFFSET = 64;

export interface AudioRingViews {
  /** The header, for Atomics. */
  readonly words: Int32Array;
  /** Interleaved L R, AUDIO_RING_CAPACITY_FRAMES frames. */
  readonly samples: Float32Array;
}

export function audioRingViews(buffer: ArrayBufferLike, base: number): AudioRingViews {
  return {
    words: new Int32Array(buffer, base, AUDIO_RING_DATA_OFFSET / Int32Array.BYTES_PER_ELEMENT),
    samples: new Float32Array(buffer, base + AUDIO_RING_DATA_OFFSET, AUDIO_RING_CAPACITY_FRAMES * AUDIO_RING_CHANNELS),
  };
}

/** Frames that wait to be played, 0 to the capacity. The indices count up and
 * wrap at 2^32. */
export function audioRingFill(views: AudioRingViews): number {
  const read = Atomics.load(views.words, AUDIO_RING_READ_WORD);
  const fill = (Atomics.load(views.words, AUDIO_RING_WRITE_WORD) - read) >>> 0;
  return Math.min(fill, AUDIO_RING_CAPACITY_FRAMES);
}

export interface AudioRingStatus {
  /** Both wrap at 2^32. */
  readonly written: number;
  readonly read: number;
  readonly active: boolean;
  readonly dropped: number;
  readonly underruns: number;
}

export function audioRingStatus(views: AudioRingViews): AudioRingStatus {
  const word = (index: number): number => Atomics.load(views.words, index) >>> 0;
  return {
    written: word(AUDIO_RING_WRITE_WORD),
    read: word(AUDIO_RING_READ_WORD),
    active: word(AUDIO_RING_ACTIVE_WORD) !== 0,
    dropped: word(AUDIO_RING_DROPPED_WORD),
    underruns: word(AUDIO_RING_UNDERRUNS_WORD),
  };
}
