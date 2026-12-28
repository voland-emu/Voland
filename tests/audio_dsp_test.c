/**
 * Tests for core/audio/audio_dsp.{h,c} (docs/DESIGN.md §14). The resampler's
 * results come from a model in Python, whose integers do not overflow.
 */
#define CHECK_NAME "audio_dsp_test"
#include "check.h"

#include <math.h>
#include <string.h>

#include "audio/audio_dsp.h"
#include "common/result.h"

#define COUNT(array) (sizeof(array) / sizeof((array)[0]))

static void test_gain(void) {
  static const struct {
    float in;
    int32_t out;
  } k_cases[] = {
      {0.0f, 0},          {1.0f, 32768},      {-1.0f, -32768},     {0.5f, 16384},
      {1.0f / 65536, 1},  {0.7071068f, 23170}, {127.99997f, 4194303}, {128.0f, 4194304},
      {1e30f, 4194304},   {-1e30f, -4194304}, {INFINITY, 4194304}, {-INFINITY, -4194304},
      {NAN, 0},           {1e-30f, 0},
  };
  for (size_t i = 0; i < COUNT(k_cases); i++) {
    CHECK(audio_gain_from_float(k_cases[i].in) == k_cases[i].out);
  }
}

static void test_mix(void) {
  const int32_t in[4] = {32767, -32768, 3, -3};
  int32_t out[4] = {1, 1, 1, 1};
  audio_mix_ramp(out, in, 4, 32768, 32768);
  CHECK(out[0] == 32768 && out[1] == -32767 && out[2] == 4 && out[3] == -2);
  memset(out, 0, sizeof out);
  audio_mix_ramp(out, in, 4, 16384, 16384); /* rounds down */
  CHECK(out[0] == 16383 && out[1] == -16384 && out[2] == 1 && out[3] == -2);
  audio_mix_ramp(out, in, 4, 0, 0);
  CHECK(out[0] == 16383);

  const int32_t level[4] = {32768, 32768, 32768, 32768};
  memset(out, 0, sizeof out);
  audio_mix_ramp(out, level, 4, 0, 32768);
  CHECK(out[0] == 8192 && out[1] == 16384 && out[2] == 24576 && out[3] == 32768);
  memset(out, 0, sizeof out);
  audio_mix_ramp(out, level, 3, 100, 0); /* the last sample is at the target */
  CHECK(out[0] == 67 && out[1] == 34 && out[2] == 0);

  const int32_t loud[2] = {INT32_MAX, INT32_MIN};
  int32_t sum[2] = {INT32_MAX, INT32_MIN};
  audio_mix_ramp(sum, loud, 2, AUDIO_GAIN_MAX, AUDIO_GAIN_MAX);
  CHECK(sum[0] == INT32_MAX && sum[1] == INT32_MIN);
}

static const int32_t k_input[24] = {1000,  -2000, 30000, -32768, 32767, 5,      -7,    12345,
                                    -12345, 400,  0,     100,    -100,  7,      9,     11,
                                    -20000, 20000, 1,    2,      3,     4,      5,     6};

typedef struct Resample_Case {
  uint32_t step;
  uint32_t used, fraction;
  uint32_t count;
  int32_t out[16];
} Resample_Case;
static const Resample_Case k_resample[] = {
    {16384, 8, 0, 16,
     {0, 0, -63, 0, 687, 1000, -2438, -2000, 17735, 30000, -3480, -32768, -1876, 32767, 20482, 5}},
    {30106, 14, 22944, 16, /* 44.1 kHz at 48 kHz */
     {0, -58, 1012, -3475, 22073, -4619, -8249, 27260, -2679, 2074, 11102, -12468, -43, 136, 88,
      -54}},
    {49152, 18, 0, 12, {-63, 1000, 17735, -32768, 20482, -7, -25, 400, 37, -100, 14, 11}},
    {98304, 24, 0, 8, {1000, -32768, -7, 400, -100, 11, 1, 4}},
    /* A copy, two samples late. */
    {32768, 8, 0, 8, {0, 0, 1000, -2000, 30000, -32768, 32767, 5}},
};

static void test_resample(void) {
  for (size_t i = 0; i < COUNT(k_resample); i++) {
    const Resample_Case *c = &k_resample[i];
    Audio_Resampler state = {{0}, 0};
    int32_t out[16];
    CHECK(audio_resample_input_count(&state, c->step, c->count) == c->used);
    audio_resample(&state, c->step, k_input, out, c->count);
    CHECK(memcmp(out, c->out, c->count * sizeof out[0]) == 0 && state.fraction == c->fraction);

    /* In two calls the result is the same. */
    memset(&state, 0, sizeof state);
    const uint32_t first = audio_resample_input_count(&state, c->step, 3);
    audio_resample(&state, c->step, k_input, out, 3);
    CHECK(audio_resample_input_count(&state, c->step, c->count - 3) == c->used - first);
    audio_resample(&state, c->step, k_input + first, out + 3, c->count - 3);
    CHECK(memcmp(out, c->out, c->count * sizeof out[0]) == 0);
  }
  /* Extremes stay in range. */
  const int32_t loud[4] = {INT32_MIN, INT32_MAX, INT32_MAX, INT32_MIN};
  Audio_Resampler state = {{0}, 16384};
  int32_t out[4];
  audio_resample(&state, AUDIO_RESAMPLE_STEP_ONE, loud, out, 4);
  CHECK(out[3] == INT32_MAX);
}

typedef struct Biquad_Case {
  Audio_Biquad filter;
  int32_t out[16];
} Biquad_Case;
static const Biquad_Case k_biquads[] = {
    {{{1200, 2400, 1200}, {-18000, 6500}},
     {73, 80, 2036, 4053, 3442, 4573, 6058, 5744, 4810, 2130, -414, -1264, -1218, -844, -450,
      -157}},
    {{{-32768, 32767, 16384}, {16384, -8192}},
     {-2000, 7999, -71999, 199532, -336600, 469120, -604630, 814491, -1067434, 1461535, -2006798,
      2737765, -3740765, 5109533, -6980020, 9534789}},
};

static void test_biquad(void) {
  for (size_t i = 0; i < COUNT(k_biquads); i++) {
    const Biquad_Case *c = &k_biquads[i];
    Audio_Biquad_State state = {{0}, {0}};
    int32_t samples[16];
    memcpy(samples, k_input, sizeof samples);
    /* The state carries over from call to call. */
    audio_biquad(&state, &c->filter, samples, 5);
    audio_biquad(&state, &c->filter, samples + 5, 11);
    CHECK(memcmp(samples, c->out, sizeof samples) == 0);
  }
  /* One that grows without end stays at the largest value. */
  const Audio_Biquad growing = {{16384, 0, 0}, {-32768, 0}};
  Audio_Biquad_State state = {{0}, {0}};
  int32_t samples[20];
  for (uint32_t i = 0; i < 20; i++) samples[i] = 30000;
  audio_biquad(&state, &growing, samples, 20);
  CHECK(samples[19] == INT32_MAX);
}

/* One stream: each frame goes on from the one before. */
static const int16_t k_coefficients[16] = {0,     0, 2048,  0,     3900, -1900, 1000, -500,
                                           -2048, 0, 32767, 32767, -300, 900,   4096, -2048};
typedef struct Adpcm_Frame {
  uint8_t bytes[8];
  int16_t out[14];
} Adpcm_Frame;
static const Adpcm_Frame k_adpcm[] = {
    {{0x08, 0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC, 0xDE},
     {256, 512, 768, 1024, 1280, 1536, 1792, -2048, -1792, -1536, -1280, -1024, -768, -512}},
    {{0x26, 0xF1, 0x2E, 0x70, 0x81, 0x35, 0x00, 0x9C},
     {-326, -82, 274, 470, 1089, 1638, 1597, 1586, 1731, 2145, 2479, 2731, 2453, 1882}},
    {{0x3B, 0x77, 0x88, 0x10, 0xFF, 0x4D, 0xA2, 0x61},
     {14656, 21033, -9692, -26251, -8404, 2305, 1129, -2059, 6911, -2267, -15082, -2715, 14644,
      9861}},
    /* Coefficients that run away: at the limit. The top bit of the header is
     * not part of the pair. */
    {{0xDF, 0x78, 0x87, 0x11, 0x00, 0xF0, 0x0F, 0x3C},
     {32767, 32767, 32767, 32767, 32767, 32767, 32767, 32767, 32767, 32767, 32767, 32767, 32767,
      32767}},
};

static void test_adpcm(void) {
  Audio_Adpcm_State state = {{0, 0}};
  for (size_t i = 0; i < COUNT(k_adpcm); i++) {
    int16_t out[AUDIO_ADPCM_FRAME_SAMPLES];
    audio_adpcm_decode(&state, k_coefficients, k_adpcm[i].bytes, out);
    CHECK(memcmp(out, k_adpcm[i].out, sizeof out) == 0);
    CHECK(state.history[0] == out[13] && state.history[1] == out[12]);
  }
}

static void test_channels(void) {
  const int32_t mono[2] = {100, -200};
  int32_t stereo[4] = {1, 2, 3, 4};
  audio_add_as_stereo(stereo, mono, 1, 2);
  CHECK(stereo[0] == 101 && stereo[1] == 102 && stereo[2] == -197 && stereo[3] == -196);
  const int32_t pair[4] = {10, 20, 30, 40};
  memset(stereo, 0, sizeof stereo);
  audio_add_as_stereo(stereo, pair, 2, 2);
  CHECK(memcmp(stereo, pair, sizeof stereo) == 0);
  /* FL FR FC LFE RL RR: 1000 * 23170 / 32768 = 707. */
  static const int32_t k_expected[6][2] = {{1000, 0}, {0, 1000}, {707, 707}, {0, 0}, {707, 0}, {0, 707}};
  for (uint32_t channel = 0; channel < 6; channel++) {
    int32_t surround[6] = {0};
    surround[channel] = 1000;
    int32_t out[2] = {0, 0};
    audio_add_as_stereo(out, surround, 6, 1);
    CHECK(out[0] == k_expected[channel][0] && out[1] == k_expected[channel][1]);
  }
}

int main(void) {
  test_gain();
  test_mix();
  test_resample();
  test_biquad();
  test_adpcm();
  test_channels();
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
