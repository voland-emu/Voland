/**
 * Opens the page's sound output on the audio ring (§14, §16). The samples go
 * from linear memory to the worklet; this side only starts and stops it.
 */
import { AUDIO_RING_CHANNELS, AUDIO_RING_SAMPLE_RATE_HZ } from "@bindings/audio_ring";
import type { MemoryLayout } from "@bindings/layout";
import workletUrl from "../worklets/audio-output.worklet.ts?worker&url";
import { AUDIO_PROCESSOR_NAME, type AudioProcessorOptions } from "./audio-processor-options";
import { appendLogLine } from "./log";

export interface AudioOutput {
  suspend(): void;
  resume(): void;
}

/* Browsers allow sound only once the user has done something with the page.
 * The listeners stay: a browser may also interrupt the output later. */
const USER_ACTIONS = ["pointerup", "keydown", "touchend"] as const;

/** Opens a 48 kHz context on the ring. It also starts on the first click, key
 * or touch, before which browsers keep it silent. A browser that refuses gets
 * a log line, and the program runs silently. */
export async function startAudio(buffer: ArrayBufferLike, layout: MemoryLayout): Promise<AudioOutput | null> {
  try {
    const context = new AudioContext({ sampleRate: AUDIO_RING_SAMPLE_RATE_HZ, latencyHint: "interactive" });
    await context.audioWorklet.addModule(workletUrl);
    const processorOptions: AudioProcessorOptions = { buffer, audioRingBase: layout.audioRingBase };
    const node = new AudioWorkletNode(context, AUDIO_PROCESSOR_NAME, {
      numberOfInputs: 0,
      outputChannelCount: [AUDIO_RING_CHANNELS],
      processorOptions,
    });
    node.addEventListener("processorerror", () => appendLogLine("error", "sound output stopped: the worklet failed"));
    node.connect(context.destination);

    let wanted = !document.hidden;
    const start = (): void => {
      /* Refused until the user acts; the next action tries again. */
      if (wanted && context.state !== "running") context.resume().catch(() => undefined);
    };
    for (const action of USER_ACTIONS) window.addEventListener(action, start, { capture: true, passive: true });
    return {
      suspend: () => {
        wanted = false;
        context.suspend().catch(() => undefined);
      },
      resume: () => {
        wanted = true;
        start();
      },
    };
  } catch (e) {
    appendLogLine("warn", `no sound: ${(e as Error).message}`);
    return null;
  }
}
