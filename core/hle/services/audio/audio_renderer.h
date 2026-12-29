/**
 * One audio renderer: the state a program describes with RequestUpdate, and
 * the 5 ms of sound made from it at every tick (DESIGN.md §14).
 *
 * Per tick, in order:
 *   1. The mix buffers are cleared.
 *   2. Every used, started voice: samples from its wave buffers, decoded
 *      (16-bit PCM of 1 to 6 interleaved channels, or mono ADPCM), resampled
 *      from its rate times its pitch, filtered by its enabled biquads, and
 *      added to the buffers of its mix with its channels' gains.
 *   3. Every submix into its destination, sources first, then the final mix's
 *      volume.
 *   4. The device sink picks its inputs from the final mix; a 32 kHz renderer
 *      is resampled to 48 kHz; the result goes into the output's stereo mix.
 * Gains move over one tick from the old value to the new (audio_dsp.h). A
 * voice's first tick starts at its gain.
 *
 * Wave buffers. A voice has a ring of four. An update adds those marked as
 * not sent; the renderer plays them in turn, without gaps, and counts what it
 * has finished. A looping one repeats until the voice stops. Samples are read
 * through vmm at the tick that needs them. An ADPCM one starts from the header
 * and history it names; without them the first one of a voice, and each
 * repeat, starts from silence, and a later one goes on from the one before.
 *
 * Play states. PAUSED keeps the position. Going to STOPPED gives up the
 * queued wave buffers, which count as consumed. A voice marked new starts
 * from nothing.
 *
 * Updates are checked whole before anything changes: section sizes against
 * the configuration, ids against the counts. A bad one changes nothing.
 *
 * Deviations, each logged once per renderer:
 *   - Effects do nothing: sound passes through unchanged.
 *   - A voice or mix that goes to a splitter, a voice of any other sample
 *     format, and a mix that is part of a cycle are silent.
 *   - Circular buffer sinks are ignored. The first device sink in use is the
 *     only one; its downmix coefficients are not used (audio_add_as_stereo).
 *   - Samples that cannot be read, or an empty or impossible wave buffer,
 *     count as played, silently.
 *   - Memory pools are answered, not enforced: a program whose samples lie
 *     outside its pools is heard here and may not be on a console.
 *   - A wave buffer's end-of-stream mark has no effect.
 *   - There is no audio processor to overload, so no voice is ever dropped,
 *     and performance data is zero.
 */
#ifndef SWITCH_HLE_SERVICES_AUDIO_AUDIO_RENDERER_H
#define SWITCH_HLE_SERVICES_AUDIO_AUDIO_RENDERER_H

#include <stdbool.h>
#include <stdint.h>

#include "audio/audio_dsp.h"
#include "audio/audio_output.h"
#include "hle/kernel/ipc.h"
#include "hle/services/audio/audren_wire.h"

/* Voland's own limits; more is OUT_OF_RESOURCE. Pools follow from the client
 * rule of four per voice and one per effect. */
#define AUDIO_RENDERER_MAX_VOICES 256u
#define AUDIO_RENDERER_MAX_MIXES 33u /* the final mix and 32 submixes */
#define AUDIO_RENDERER_MAX_MIX_BUFFERS 128u
#define AUDIO_RENDERER_MAX_SINKS 8u
#define AUDIO_RENDERER_MAX_EFFECTS 256u

typedef struct Audio_Renderer_Wave_Buffer {
  Audren_Wave_Buffer_In wire;
  bool queued;
} Audio_Renderer_Wave_Buffer;

typedef struct Audio_Renderer_Voice_Channel {
  Audio_Resampler resampler;
  Audio_Biquad_State biquads[AUDREN_WIRE_BIQUADS];
  int32_t last_gains[AUDREN_WIRE_MIX_BUFFERS];
} Audio_Renderer_Voice_Channel;

typedef struct Audio_Renderer_Voice {
  Audren_Voice_In wire; /* as last sent; its wave buffers are below */
  Audio_Renderer_Wave_Buffer wave_buffers[AUDREN_WIRE_WAVE_BUFFERS];
  uint32_t current;     /* wave buffer being played */
  uint32_t position;    /* samples of it already read */
  Audio_Adpcm_State adpcm;
  int16_t adpcm_coefficients[AUDIO_ADPCM_COEFFICIENTS];
  Audio_Renderer_Voice_Channel channels[AUDREN_WIRE_VOICE_CHANNELS];
  bool has_last_gains;
  uint64_t played_samples;
  uint32_t consumed;
} Audio_Renderer_Voice;

typedef struct Audio_Renderer_Channel {
  int32_t gains[AUDREN_WIRE_MIX_BUFFERS]; /* Q15 */
} Audio_Renderer_Channel;

typedef struct Audio_Renderer_Mix {
  bool in_use;
  uint32_t destination;  /* mix id; AUDREN_UNUSED_MIX_ID: none */
  uint32_t first_buffer; /* into the mix buffers */
  uint32_t buffer_count;
  int32_t volume, last_volume;
  int32_t gains[AUDREN_WIRE_MIX_BUFFERS][AUDREN_WIRE_MIX_BUFFERS];
  int32_t last_gains[AUDREN_WIRE_MIX_BUFFERS][AUDREN_WIRE_MIX_BUFFERS];
} Audio_Renderer_Mix;

typedef struct Audio_Renderer {
  Audren_Parameter config;
  Audio_Renderer_Voice voices[AUDIO_RENDERER_MAX_VOICES];
  Audio_Renderer_Channel channels[AUDIO_RENDERER_MAX_VOICES];
  Audio_Renderer_Mix mixes[AUDIO_RENDERER_MAX_MIXES];
  uint32_t mix_order[AUDIO_RENDERER_MAX_MIXES]; /* sources before destinations */
  uint32_t mix_order_count;
  Audren_Sink_In sink; /* the device sink in use; type INVALID: none */
  Audio_Resampler sink_resamplers[AUDREN_WIRE_VOICE_CHANNELS]; /* 32 kHz only */
  int32_t mix_buffers[AUDIO_RENDERER_MAX_MIX_BUFFERS][AUDIO_TICK_FRAMES];
  uint32_t logged; /* deviations already reported, one bit each */
} Audio_Renderer;

/* Success, or why this configuration cannot be opened:
 *   AUDIO_RESULT_NOT_SUPPORTED        revision, or manual execution
 *   AUDIO_RESULT_INVALID_SAMPLE_RATE  rate, or a sample count that is not 5 ms
 *   AUDIO_RESULT_OUT_OF_RESOURCE      zero voices, mix buffers or sinks, or
 *                                     more than the limits above */
HLE_Service_Result audio_renderer_check(const Audren_Parameter *config);

/* A renderer with nothing in it. `config` has passed the check. */
void audio_renderer_init(Audio_Renderer *renderer, const Audren_Parameter *config);

/* RequestUpdate: takes `in`, then writes the reply to `out`.
 *   AUDIO_RESULT_INVALID_UPDATE_INFO  a section size or an id does not fit
 *                                     the configuration
 *   AUDIO_RESULT_INSUFFICIENT_BUFFER  `out` cannot hold the reply
 *   ipc_buffer_read's and _write's results */
HLE_Service_Result audio_renderer_request_update(Audio_Renderer *renderer, const IPC_Request *req,
                                                 const IPC_Buffer *in, const IPC_Buffer *out);

/* Adds one tick, scaled by `gain` (the device's volume, Q15), to `mix`. */
void audio_renderer_render(Audio_Renderer *renderer, VMM_Context *vmm, int32_t gain,
                           int32_t mix[AUDIO_OUTPUT_MIX_SAMPLES]);

#endif /* SWITCH_HLE_SERVICES_AUDIO_AUDIO_RENDERER_H */
