/**
 * Sample arithmetic shared by the audio services (DESIGN.md §14).
 *
 * All of it is integer. A sample is an int32_t in 16-bit scale (32767 is full
 * scale), so sums have room before the final clamp, and a gain is Q15. The
 * console's audio processor works in fixed point too, and integers make a
 * program's sound the same bytes on every host and compiler: float code would
 * not be, since a compiler may fuse a multiply and an add on one CPU and not
 * on another. Guest floats become Q15 once, when a command brings them.
 *
 * Pure: no state but what the caller passes, no guest memory.
 */
#ifndef SWITCH_AUDIO_AUDIO_DSP_H
#define SWITCH_AUDIO_AUDIO_DSP_H

#include <stdbool.h>
#include <stdint.h>

/* One tick of sound: 5 ms, the console's renderer period. */
#define AUDIO_TICK_HZ 200u
#define AUDIO_TICK_FRAMES 240u /* at 48 kHz */

#define AUDIO_GAIN_ONE ((int32_t)1 << 15)
#define AUDIO_GAIN_MAX ((int32_t)128 << 15)

/* Q15, rounded to nearest, limited to +-AUDIO_GAIN_MAX. NaN becomes 0. */
int32_t audio_gain_from_float(float gain);

/* out[i] += in[i] * gain, the gain going from `from` to `to` in equal steps
 * and reaching `to` at the last sample, so a change makes no click. The
 * product is rounded toward minus infinity. Sums saturate at 32 bits. */
void audio_mix_ramp(int32_t *out, const int32_t *in, uint32_t count, int32_t from, int32_t to);

/* ------------------------------------------------------------------ */
/* Sample rate conversion.                                             */
/* ------------------------------------------------------------------ */

#define AUDIO_RESAMPLE_HISTORY 4u /* input samples a result depends on */
#define AUDIO_RESAMPLE_STEP_ONE ((uint32_t)1 << 15)

/* Per channel. All zero: silence before the first sample. */
typedef struct Audio_Resampler {
  int32_t history[AUDIO_RESAMPLE_HISTORY]; /* oldest first */
  uint32_t fraction;                       /* Q15 position in the middle interval */
} Audio_Resampler;

/* Input samples needed for `out_count` results at `step` input samples per
 * result (Q15). */
uint32_t audio_resample_input_count(const Audio_Resampler *state, uint32_t step,
                                    uint32_t out_count);
/* Makes `out_count` samples from exactly that many input samples, by a cubic
 * through four neighbors (Catmull-Rom). At AUDIO_RESAMPLE_STEP_ONE from a
 * zero fraction it is a copy, two samples late. There is no low-pass filter:
 * playing much faster than recorded aliases. The console uses filter tables
 * from its firmware, which Voland neither has nor ships. */
void audio_resample(Audio_Resampler *state, uint32_t step, const int32_t *in, int32_t *out,
                    uint32_t out_count);

/* ------------------------------------------------------------------ */
/* Biquad filter.                                                      */
/* ------------------------------------------------------------------ */

typedef struct Audio_Biquad {
  int16_t numerator[3];   /* Q14 */
  int16_t denominator[2]; /* Q14, of y[n-1] and y[n-2], a0 being 1 */
} Audio_Biquad;

typedef struct Audio_Biquad_State {
  int32_t in[2], out[2]; /* newest first */
} Audio_Biquad_State;

/* In place; y = (b0 x0 + b1 x1 + b2 x2 - a1 y1 - a2 y2) >> 14, saturated. */
void audio_biquad(Audio_Biquad_State *state, const Audio_Biquad *filter, int32_t *samples,
                  uint32_t count);

/* ------------------------------------------------------------------ */
/* ADPCM: 8-byte frames of 14 samples, a header byte (coefficient pair, */
/* scale) and 14 signed 4-bit values.                                   */
/* ------------------------------------------------------------------ */

#define AUDIO_ADPCM_FRAME_BYTES 8u
#define AUDIO_ADPCM_FRAME_SAMPLES 14u
#define AUDIO_ADPCM_COEFFICIENTS 16u /* 8 pairs, Q11 */

typedef struct Audio_Adpcm_State {
  int16_t history[2]; /* newest first */
} Audio_Adpcm_State;

/* Decodes one frame. */
void audio_adpcm_decode(Audio_Adpcm_State *state,
                        const int16_t coefficients[AUDIO_ADPCM_COEFFICIENTS],
                        const uint8_t frame[AUDIO_ADPCM_FRAME_BYTES],
                        int16_t out[AUDIO_ADPCM_FRAME_SAMPLES]);

/* ------------------------------------------------------------------ */
/* Channels.                                                           */
/* ------------------------------------------------------------------ */

#define AUDIO_SURROUND_CHANNELS 6u /* FL FR FC LFE RL RR */

/* Adds `frames` interleaved frames of 1, 2 or 6 channels to a stereo mix.
 * Mono goes to both sides. Of 5.1, the center and the rear add at -3 dB and
 * the LFE channel is left out. */
void audio_add_as_stereo(int32_t *stereo, const int32_t *in, uint32_t channels, uint32_t frames);

#endif /* SWITCH_AUDIO_AUDIO_DSP_H */
