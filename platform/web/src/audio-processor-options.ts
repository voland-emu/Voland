/** What the page and its audio worklet agree on. */
export const AUDIO_PROCESSOR_NAME = "voland-audio-output";

export interface AudioProcessorOptions {
  /** The one memory's buffer (§4). */
  readonly buffer: ArrayBufferLike;
  readonly audioRingBase: number;
}
