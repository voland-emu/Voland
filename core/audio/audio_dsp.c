#include "audio/audio_dsp.h"

#include <math.h>

#define Q15_BITS 15
#define Q15_MASK (AUDIO_RESAMPLE_STEP_ONE - 1u)
#define BIQUAD_BITS 14
#define ADPCM_BITS 11
#define ADPCM_ONE (1 << ADPCM_BITS)
#define GAIN_MINUS_3_DB 23170 /* 2^15 / sqrt(2) */

/* A right shift of a negative value rounds toward minus infinity on every
 * compiler Voland supports; C11 leaves it to them. */
_Static_assert((-3 >> 1) == -2, "arithmetic right shift");

static int32_t saturate_i32(int64_t value) {
  if (value > INT32_MAX) return INT32_MAX;
  if (value < INT32_MIN) return INT32_MIN;
  return (int32_t)value;
}

int32_t audio_gain_from_float(float gain) {
  if (isnan(gain)) return 0;
  const float limit = (float)(AUDIO_GAIN_MAX / AUDIO_GAIN_ONE);
  if (gain >= limit) return AUDIO_GAIN_MAX;
  if (gain <= -limit) return -AUDIO_GAIN_MAX;
  /* Exact in double, so the rounding is the only one. The cast rounds toward
   * zero; on a value made positive that is down, as floor() would, without
   * making the core need libm. */
  const double positive = (double)gain * AUDIO_GAIN_ONE + 0.5 + AUDIO_GAIN_MAX;
  return (int32_t)positive - AUDIO_GAIN_MAX;
}

static int32_t add_scaled(int32_t sum, int32_t sample, int32_t gain) {
  return saturate_i32((int64_t)sum + (((int64_t)sample * gain) >> Q15_BITS));
}

void audio_mix_ramp(int32_t *out, const int32_t *in, uint32_t count, int32_t from, int32_t to) {
  if (from == to) {
    if (to == 0) return;
    for (uint32_t i = 0; i < count; i++) out[i] = add_scaled(out[i], in[i], to);
    return;
  }
  const int64_t change = (int64_t)to - from;
  for (uint32_t i = 0; i < count; i++) {
    const int32_t gain = (int32_t)(from + change * (int64_t)(i + 1u) / (int64_t)count);
    out[i] = add_scaled(out[i], in[i], gain);
  }
}

uint32_t audio_resample_input_count(const Audio_Resampler *state, uint32_t step,
                                    uint32_t out_count) {
  return (uint32_t)((state->fraction + (uint64_t)step * out_count) >> Q15_BITS);
}

/* The cubic between h[1] and h[2], `t` (Q15) of the way. */
static int32_t interpolate(const int32_t h[AUDIO_RESAMPLE_HISTORY], int64_t t) {
  if (t == 0) return h[1];
  const int64_t h0 = h[0], h1 = h[1], h2 = h[2], h3 = h[3];
  int64_t value = ((3 * (h1 - h2) + h3 - h0) * t) >> Q15_BITS;
  value = ((value + 2 * h0 - 5 * h1 + 4 * h2 - h3) * t) >> Q15_BITS;
  value = ((value + h2 - h0) * t) >> (Q15_BITS + 1);
  return saturate_i32(h1 + value);
}

void audio_resample(Audio_Resampler *state, uint32_t step, const int32_t *in, int32_t *out,
                    uint32_t out_count) {
  int32_t *h = state->history;
  for (uint32_t i = 0; i < out_count; i++) {
    const uint64_t position = (uint64_t)state->fraction + step;
    for (uint64_t taken = position >> Q15_BITS; taken > 0; taken--) {
      h[0] = h[1];
      h[1] = h[2];
      h[2] = h[3];
      h[3] = *in++;
    }
    state->fraction = (uint32_t)position & Q15_MASK;
    out[i] = interpolate(h, state->fraction);
  }
}

void audio_biquad(Audio_Biquad_State *state, const Audio_Biquad *filter, int32_t *samples,
                  uint32_t count) {
  int32_t *in = state->in;
  int32_t *out = state->out;
  for (uint32_t i = 0; i < count; i++) {
    const int64_t sum = (int64_t)filter->numerator[0] * samples[i] +
                        (int64_t)filter->numerator[1] * in[0] +
                        (int64_t)filter->numerator[2] * in[1] -
                        (int64_t)filter->denominator[0] * out[0] -
                        (int64_t)filter->denominator[1] * out[1];
    in[1] = in[0];
    in[0] = samples[i];
    out[1] = out[0];
    out[0] = saturate_i32(sum >> BIQUAD_BITS);
    samples[i] = out[0];
  }
}

void audio_adpcm_decode(Audio_Adpcm_State *state,
                        const int16_t coefficients[AUDIO_ADPCM_COEFFICIENTS],
                        const uint8_t frame[AUDIO_ADPCM_FRAME_BYTES],
                        int16_t out[AUDIO_ADPCM_FRAME_SAMPLES]) {
  const uint32_t pair = (uint32_t)(frame[0] >> 4) & (AUDIO_ADPCM_COEFFICIENTS / 2u - 1u);
  const int32_t scale = 1 << (frame[0] & 0xFu);
  const int64_t c0 = coefficients[2u * pair];
  const int64_t c1 = coefficients[2u * pair + 1u];
  for (uint32_t i = 0; i < AUDIO_ADPCM_FRAME_SAMPLES; i++) {
    const uint8_t byte = frame[1u + i / 2u];
    const int32_t nibble = i % 2u == 0 ? byte >> 4 : byte & 0xF;
    const int32_t delta = (nibble ^ 8) - 8; /* signed */
    const int64_t sum = (int64_t)delta * scale * ADPCM_ONE + ADPCM_ONE / 2 +
                        c0 * state->history[0] + c1 * state->history[1];
    const int64_t sample = sum >> ADPCM_BITS;
    out[i] = (int16_t)(sample > INT16_MAX ? INT16_MAX : sample < INT16_MIN ? INT16_MIN : sample);
    state->history[1] = state->history[0];
    state->history[0] = out[i];
  }
}

void audio_add_as_stereo(int32_t *stereo, const int32_t *in, uint32_t channels, uint32_t frames) {
  for (uint32_t i = 0; i < frames; i++) {
    int64_t left = in[0];
    int64_t right = in[channels > 1u ? 1 : 0];
    if (channels == AUDIO_SURROUND_CHANNELS) {
      left += (((int64_t)in[2] + in[4]) * GAIN_MINUS_3_DB) >> Q15_BITS;
      right += (((int64_t)in[2] + in[5]) * GAIN_MINUS_3_DB) >> Q15_BITS;
    }
    stereo[0] = saturate_i32(stereo[0] + left);
    stereo[1] = saturate_i32(stereo[1] + right);
    stereo += 2;
    in += channels;
  }
}
