/**
 * The page's sound output (§14): an AudioWorkletProcessor on the browser's
 * audio thread that takes frames straight from the audio ring. All it does is
 * in src/audio-player.ts.
 */
import { audioRingViews } from "../bindings/audio_ring.ts";
import { AudioPlayer } from "../src/audio-player.ts";
import { AUDIO_PROCESSOR_NAME, type AudioProcessorOptions } from "../src/audio-processor-options.ts";

/* AudioWorkletGlobalScope, which TypeScript's libraries leave out. */
declare class AudioWorkletProcessor {
  readonly port: MessagePort;
}
declare function registerProcessor(
  name: string,
  processor: new (options: { readonly processorOptions: AudioProcessorOptions }) => AudioWorkletProcessor,
): void;

class AudioOutputProcessor extends AudioWorkletProcessor {
  readonly #player: AudioPlayer;

  constructor(options: { readonly processorOptions: AudioProcessorOptions }) {
    super();
    const { buffer, audioRingBase } = options.processorOptions;
    this.#player = new AudioPlayer(audioRingViews(buffer, audioRingBase));
  }

  process(_inputs: readonly (readonly Float32Array[])[], outputs: readonly (readonly Float32Array[])[]): boolean {
    const [left, right] = outputs[0] ?? [];
    if (left && right) this.#player.render(left, right);
    return true; /* for as long as the page lives */
  }
}

registerProcessor(AUDIO_PROCESSOR_NAME, AudioOutputProcessor);
