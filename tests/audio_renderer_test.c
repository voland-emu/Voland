/**
 * core/hle/services/audio/audio_renderer.h: updates in, ticks of sound out,
 * without the service around it (audren_test.c has that).
 */
#define CHECK_NAME "audio_renderer_test"
#include "check.h"

#include <math.h>
#include <stddef.h>

#include "audren_client.h"

#define TICK_FRAMES 240u
#define ONE 32768
#define DELAY 2u /* the resampler's, in samples */

#define NOT_SUPPORTED 0x40299u /* 2153-0513 */
#define INVALID_SAMPLE_RATE 0x699u
#define OUT_OF_RESOURCE 0xA99u
#define INSUFFICIENT_BUFFER 0x899u
#define INVALID_UPDATE_INFO 0x5299u

static Audio_Renderer g_renderer;
static int32_t g_mix[2 * TICK_FRAMES];

static uint32_t update_sized(uint64_t in_size, uint64_t out_size) {
  const IPC_Request req = {.context = &emu.hle};
  const IPC_Buffer in = {UPDATE_GVA, in_size};
  const IPC_Buffer out = {REPLY_GVA, out_size};
  write_guest(UPDATE_GVA, &g_update, sizeof g_update);
  return audio_renderer_request_update(&g_renderer, &req, &in, &out);
}
static void update(void) {
  CHECK(update_sized(sizeof g_update, sizeof g_reply) == 0);
  client_sent();
}

static void tick_with(int32_t gain) {
  memset(g_mix, 0, sizeof g_mix);
  audio_renderer_render(&g_renderer, emu.vmm, gain, g_mix);
}
static void tick(void) { tick_with(ONE); }

static int32_t left(uint32_t frame) { return g_mix[2 * frame]; }
static int32_t right(uint32_t frame) { return g_mix[2 * frame + 1]; }
static bool is_silent(void) {
  for (uint32_t i = 0; i < 2 * TICK_FRAMES; i++) {
    if (g_mix[i] != 0) return false;
  }
  return true;
}
/* The left channel is first, first + step, ... from `from` to `to`. */
static bool is_ramp(uint32_t from, uint32_t to, int32_t first, int32_t step) {
  for (uint32_t i = from; i < to; i++) {
    if (left(i) != first + (int32_t)(i - from) * step) return false;
  }
  return true;
}

static void start(uint32_t rate) {
  const Audren_Parameter config = client_config(rate);
  CHECK(audio_renderer_check(&config) == 0);
  audio_renderer_init(&g_renderer, &config);
  client_reset();
}
static uint32_t consumed(uint32_t voice) { return g_reply.voices[voice].wave_buffers_consumed; }
static uint64_t played(uint32_t voice) { return g_reply.voices[voice].played_samples; }

/* Where libnx 846b36e's audren.h has the fields. */
static void test_layout(void) {
  CHECK(offsetof(Audren_Parameter, voice_drop_enabled) == 0x20);
  CHECK(offsetof(Audren_Parameter, splitter_count) == 0x24);
  CHECK(offsetof(Audren_Parameter, revision) == 0x30);
  CHECK(offsetof(Audren_Update_Header, channels_size) == 0x10);
  CHECK(offsetof(Audren_Update_Header, total_size) == 0x3C);
  CHECK(offsetof(Audren_Pool_In, state) == 0x10);
  CHECK(offsetof(Audren_Channel_In, in_use) == 0x64);
  CHECK(offsetof(Audren_Voice_In, play_state) == 0x0A);
  CHECK(offsetof(Audren_Voice_In, sample_rate) == 0x0C);
  CHECK(offsetof(Audren_Voice_In, pitch) == 0x1C);
  CHECK(offsetof(Audren_Voice_In, biquads) == 0x24);
  CHECK(offsetof(Audren_Voice_In, wave_buffer_count) == 0x3C);
  CHECK(offsetof(Audren_Voice_In, parameters_address) == 0x48);
  CHECK(offsetof(Audren_Voice_In, mix_id) == 0x58);
  CHECK(offsetof(Audren_Voice_In, wave_buffers) == 0x60);
  CHECK(offsetof(Audren_Voice_In, channel_ids) == 0x140);
  CHECK(offsetof(Audren_Wave_Buffer_In, start_sample) == 0x10);
  CHECK(offsetof(Audren_Wave_Buffer_In, looping) == 0x18);
  CHECK(offsetof(Audren_Wave_Buffer_In, context_address) == 0x20);
  CHECK(offsetof(Audren_Mix_In, mix_id) == 0x10);
  CHECK(offsetof(Audren_Mix_In, mix) == 0x24);
  CHECK(offsetof(Audren_Mix_In, destination_mix_id) == 0x924);
  CHECK(offsetof(Audren_Sink_In, device_name) == 0x20);
  CHECK(offsetof(Audren_Sink_In, input_count) == 0x120);
  CHECK(sizeof(Client_Update) == 0x40 + 0x10 + POOLS * 0x20 + VOICES * (0x70 + 0x170) +
                                     MIXES * 0x930 + SINKS * 0x140 + 0x10);
  CHECK(sizeof(Client_Reply) ==
        0x40 + POOLS * 0x10 + VOICES * 0x10 + SINKS * 0x20 + 0x10 + 0xB0);
}

static void test_check(void) {
  Audren_Parameter good = client_config(48000);
  for (uint32_t revision = 0; revision < 7; revision++) {
    Audren_Parameter c = good;
    c.revision = 0x30564552u + (revision << 24);
    CHECK(audio_renderer_check(&c) == (revision >= 1 && revision <= 4 ? 0u : NOT_SUPPORTED));
  }
  static const struct {
    size_t field;
    uint32_t value, result;
  } k_cases[] = {
#define FIELD(name) offsetof(Audren_Parameter, name)
      {FIELD(revision), 0x34564553u, NOT_SUPPORTED},
      {FIELD(revision), 0, NOT_SUPPORTED},
      {FIELD(execution_mode), 1, NOT_SUPPORTED},
      {FIELD(sample_rate), 44100, INVALID_SAMPLE_RATE},
      {FIELD(sample_rate), 32000, INVALID_SAMPLE_RATE}, /* with 240 samples */
      {FIELD(sample_count), 480, INVALID_SAMPLE_RATE},
      {FIELD(voice_count), 0, OUT_OF_RESOURCE},
      {FIELD(voice_count), 256, 0},
      {FIELD(voice_count), 257, OUT_OF_RESOURCE},
      {FIELD(mix_buffer_count), 0, OUT_OF_RESOURCE},
      {FIELD(mix_buffer_count), 128, 0},
      {FIELD(mix_buffer_count), 129, OUT_OF_RESOURCE},
      {FIELD(submix_count), 0, 0},
      {FIELD(submix_count), 32, 0},
      {FIELD(submix_count), 33, OUT_OF_RESOURCE},
      {FIELD(submix_count), UINT32_MAX, OUT_OF_RESOURCE},
      {FIELD(sink_count), 0, OUT_OF_RESOURCE},
      {FIELD(sink_count), 9, OUT_OF_RESOURCE},
      {FIELD(effect_count), 256, 0},
      {FIELD(effect_count), 257, OUT_OF_RESOURCE},
#undef FIELD
  };
  for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
    Audren_Parameter c = good;
    memcpy((uint8_t *)&c + k_cases[i].field, &k_cases[i].value, 4);
    CHECK(audio_renderer_check(&c) == k_cases[i].result);
  }
}

/* At its own rate and gain 1 a voice comes out as it went in. */
static void test_copy(void) {
  start(48000);
  tick();
  CHECK(is_silent()); /* before the first update */
  Audren_Voice_In *voice = client_voice(0, 1, 48000);
  client_wave_buffer(voice, 0, 0, 0, 1000);
  update();
  CHECK(consumed(0) == 0 && played(0) == 0);
  tick();
  CHECK(left(0) == 0 && left(1) == 0 && is_ramp(DELAY, TICK_FRAMES, 1, 1));
  CHECK(right(100) == 0);
  tick();
  CHECK(is_ramp(0, TICK_FRAMES, 239, 1));
  update();
  CHECK(played(0) == 480 && consumed(0) == 0);
  /* The device's volume. */
  tick_with(ONE / 2);
  CHECK(left(1) == 240);

  /* Stereo, and the sink may swap the buffers. */
  start(48000);
  voice = client_voice(0, 2, 48000);
  client_wave_buffer(voice, 0, 0, 0, 1000);
  update();
  tick();
  CHECK(is_ramp(DELAY, TICK_FRAMES, 1, 2) && right(DELAY) == 2 && right(100) == left(100) + 1);
  g_update.sinks[0].inputs[0] = 1;
  g_update.sinks[0].inputs[1] = 0;
  update();
  tick();
  CHECK(left(100) == right(100) + 1);
  /* An input the mix does not have is silent, a mono sink on both sides. */
  g_update.sinks[0].inputs[0] = 200;
  update();
  tick();
  CHECK(left(50) == 0 && right(50) != 0);
  g_update.sinks[0].input_count = 1;
  g_update.sinks[0].inputs[0] = 0;
  update();
  tick();
  CHECK(left(50) == right(50) && left(50) != 0);
  g_update.sinks[0].in_use = 0;
  update();
  tick();
  CHECK(is_silent());
}

static void write_level(int16_t level) {
  static int16_t samples[8192];
  for (uint32_t i = 0; i < 8192; i++) samples[i] = level;
  write_guest(SAMPLES_GVA, samples, sizeof samples);
}

static void test_gains(void) {
  start(48000);
  write_level(16000);
  Audren_Voice_In *voice = client_voice(0, 1, 48000);
  voice->volume = 0.5f;
  g_update.channels[0].mix[0] = 0.5f;
  g_update.channels[0].mix[1] = -1.0f;
  client_wave_buffer(voice, 0, 0, 0, 100)->looping = 1;
  update();
  tick(); /* no ramp at a voice's start */
  CHECK(left(DELAY) == 4000 && right(DELAY) == -8000);
  voice->volume = 1.0f;
  update();
  tick(); /* one tick from the old gain to the new */
  CHECK(left(0) > 4000 && left(0) < 4100 && left(120) > 5900 && left(120) < 6100);
  CHECK(left(TICK_FRAMES - 1) == 8000 && right(TICK_FRAMES - 1) == -16000);
  tick();
  CHECK(left(0) == 8000 && left(TICK_FRAMES - 1) == 8000);
  g_update.mixes[0].volume = 0.25f;
  update();
  tick();
  CHECK(left(0) < 8000 && left(0) > 7900 && left(TICK_FRAMES - 1) == 2000);
  tick();
  CHECK(left(0) == 2000);
  voice->volume = NAN;
  update();
  tick();
  tick();
  CHECK(is_silent());

  /* Two voices add up. */
  start(48000);
  for (uint32_t i = 0; i < 2; i++) client_wave_buffer(client_voice(i, 1, 48000), 0, 0, 0, 4000);
  update();
  tick();
  CHECK(left(DELAY) == 32000);
  /* One that is gone from the update stops. */
  g_update.voices[1].in_use = 0;
  update();
  CHECK(played(1) == 0);
  tick();
  CHECK(left(0) == 16000);
  client_write_ramp();
}

static void test_rates(void) {
  start(48000);
  Audren_Voice_In *voice = client_voice(0, 1, 24000);
  client_wave_buffer(voice, 0, 0, 0, 8000);
  update();
  tick();
  CHECK(left(5) == 1 && left(7) == 2 && left(199) == 98);
  update();
  CHECK(played(0) == 120);
  voice->pitch = 4.0f; /* twice as fast as recorded for 48 kHz */
  update();
  tick();
  CHECK(is_ramp(10, TICK_FRAMES, left(10), 2));
  update();
  CHECK(played(0) == 600);
  /* Faster than one read of samples holds. */
  voice->pitch = 20.0f;
  update();
  tick();
  CHECK(is_ramp(10, TICK_FRAMES, left(10), 10));
  update();
  CHECK(played(0) == 3000);
  /* None of these is a speed; the first two stand still. */
  static const float k_pitches[] = {0.0f, NAN, -1.0f, INFINITY, 1e30f};
  for (uint32_t i = 0; i < 5; i++) {
    voice->pitch = k_pitches[i];
    update();
    tick();
    update();
    CHECK(i > 2 || played(0) == 3000);
  }
  CHECK(played(0) == 8000 && consumed(0) == 1);

  /* A 32 kHz renderer: 160 samples in, 240 out. */
  start(32000);
  client_wave_buffer(client_voice(0, 1, 32000), 0, 0, 0, 8000);
  update();
  for (uint32_t i = 0; i < 4; i++) tick();
  update();
  CHECK(played(0) == 640);
  for (uint32_t i = 3; i < TICK_FRAMES; i += 3) CHECK(left(i) - left(i - 3) == 2);
  const int32_t last = left(TICK_FRAMES - 1);
  tick();
  CHECK(left(2) - last == 2); /* and the ticks join */
}

static void test_wave_buffers(void) {
  start(48000);
  Audren_Voice_In *voice = client_voice(0, 1, 48000);
  client_wave_buffer(voice, 0, 0, 0, 100);
  client_wave_buffer(voice, 1, 2000, 10, 60); /* samples 1011 to 1060 */
  client_wave_buffer(voice, 2, 4000, 0, 200);
  update();
  tick();
  CHECK(is_ramp(DELAY, 102, 1, 1) && is_ramp(102, 152, 1011, 1) && is_ramp(152, 240, 2001, 1));
  update();
  CHECK(consumed(0) == 2 && played(0) == 240);
  /* Slots 3 and 0 follow; 0 is taken again. */
  client_wave_buffer(voice, 3, 0, 0, 20);
  client_wave_buffer(voice, 0, 6000, 0, 20);
  update();
  tick();
  CHECK(is_ramp(112, 132, 1, 1) && is_ramp(132, 152, 3001, 1) && left(152) == 0);
  update();
  CHECK(consumed(0) == 5 && played(0) == 390);
  tick();
  CHECK(is_silent());

  /* The next one is slot 1. It repeats until the voice stops. */
  client_wave_buffer(voice, 1, 0, 0, 50)->looping = 1;
  client_wave_buffer(voice, 2, 0, 0, 50);
  update();
  tick();
  CHECK(is_ramp(2, 52, 1, 1) && is_ramp(52, 102, 1, 1) && is_ramp(202, 240, 1, 1));
  update();
  CHECK(consumed(0) == 5);
  voice->play_state = 1;
  update();
  CHECK(consumed(0) == 7);
  tick();
  CHECK(is_silent());

  /* Buffers without samples are passed over. */
  start(48000);
  voice = client_voice(0, 1, 48000);
  client_wave_buffer(voice, 0, 0, 5, 5);
  client_wave_buffer(voice, 1, 0, 0, 100)->size = 199;
  client_wave_buffer(voice, 2, 0, -1, 100)->looping = 1;
  client_wave_buffer(voice, 3, 0, 0, 300);
  update();
  tick();
  CHECK(is_ramp(DELAY, TICK_FRAMES, 1, 1));
  update();
  CHECK(consumed(0) == 3 && played(0) == 240);
  /* Memory that is not there is silence, and takes its time. */
  client_wave_buffer(voice, 0, 0, 0, 100)->address = 0x1000;
  client_wave_buffer(voice, 1, 0, 0, 500)->address = UINT64_MAX - 100;
  update();
  tick();
  CHECK(is_ramp(0, 62, 239, 1) && left(62) == 0 && left(239) == 0);
  update();
  CHECK(consumed(0) == 5);
}

static void test_play_states(void) {
  start(48000);
  Audren_Voice_In *voice = client_voice(0, 1, 48000);
  client_wave_buffer(voice, 0, 0, 0, 1000);
  update();
  tick();
  voice->play_state = 2; /* paused */
  update();
  tick();
  CHECK(is_silent());
  voice->play_state = 0;
  update();
  tick();
  CHECK(is_ramp(0, TICK_FRAMES, 239, 1));
  /* audrvVoiceStop: new again, with nothing queued and the counts at 0. */
  voice->play_state = 1;
  voice->is_new = 1;
  update();
  CHECK(consumed(0) == 0 && played(0) == 0);
  /* Queued while stopped, played once started, from the slot at the head. */
  voice->wave_buffer_head = 2;
  voice->is_new = 1;
  client_wave_buffer(voice, 2, 0, 0, 100);
  update();
  tick();
  CHECK(is_silent());
  voice->play_state = 0;
  update();
  tick();
  CHECK(is_ramp(DELAY, 102, 1, 1) && left(102) == 0);
  update();
  CHECK(consumed(0) == 1);
}

static void test_filters(void) {
  start(48000);
  write_level(1000);
  Audren_Voice_In *voice = client_voice(0, 1, 48000);
  client_wave_buffer(voice, 0, 0, 0, 4000);
  /* Half, plus half of the sample before. Then twice that. */
  voice->biquads[0] = (Audren_Biquad_In){.enabled = 1, .numerator = {8192, 8192, 0}};
  voice->biquads[1] = (Audren_Biquad_In){.enabled = 0, .numerator = {32767, 0, 0}};
  update();
  tick();
  CHECK(left(DELAY) == 500 && left(DELAY + 1) == 1000);
  voice->biquads[1].enabled = 1;
  update();
  tick();
  CHECK(left(0) == 1999); /* 32767 is not quite 2 */
  client_write_ramp();
}

/* The first three frames of audio_dsp_test's stream, same expected values. */
static void test_adpcm(void) {
  static const int16_t k_coefficients[16] = {0,     0, 2048,  0,     3900, -1900, 1000, -500,
                                             -2048, 0, 32767, 32767, -300, 900,   4096, -2048};
  static const uint8_t k_frames[24] = {0x08, 0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC, 0xDE,
                                       0x26, 0xF1, 0x2E, 0x70, 0x81, 0x35, 0x00, 0x9C,
                                       0x3B, 0x77, 0x88, 0x10, 0xFF, 0x4D, 0xA2, 0x61};
  static const int16_t k_second[14] = {-326, -82,  274,  470,  1089, 1638, 1597,
                                       1586, 1731, 2145, 2479, 2731, 2453, 1882};
  const uint64_t coefficients = 0x100, context = 0x200;
  const int16_t history[3] = {0x26, -512, -768}; /* as after the first frame */
  write_guest(SAMPLES_GVA, k_frames, sizeof k_frames);
  write_guest(SAMPLES_GVA + coefficients, k_coefficients, sizeof k_coefficients);
  write_guest(SAMPLES_GVA + context, history, sizeof history);

  start(48000);
  Audren_Voice_In *voice = client_voice(0, 1, 48000);
  voice->sample_format = 6;
  voice->parameters_address = SAMPLES_GVA + coefficients;
  voice->parameters_size = sizeof k_coefficients;
  client_wave_buffer(voice, 0, 0, 0, 14)->size = 8;
  client_wave_buffer(voice, 1, 8, 0, 20)->size = 12; /* a cut second frame */
  Audren_Wave_Buffer_In *with_context = client_wave_buffer(voice, 2, 8, 0, 14);
  with_context->size = 8;
  with_context->context_address = SAMPLES_GVA + context;
  with_context->context_size = 0x40;
  with_context->looping = 1;
  update();
  tick();
  CHECK(left(DELAY) == 256 && left(DELAY + 7) == -2048 && left(DELAY + 13) == -512);
  for (uint32_t i = 0; i < 14; i++) {
    CHECK(left(DELAY + 14 + i) == k_second[i]);     /* on from the first buffer */
    CHECK(left(DELAY + 34 + i) == k_second[i]);     /* from its context */
    CHECK(left(DELAY + 34 + 14 + i) == k_second[i]); /* and again */
  }
  CHECK(left(DELAY + 28) == 14656 && left(DELAY + 33) == 2305);

  /* A frame split over two ticks: 232 samples in is the middle of one. */
  start(48000);
  voice = client_voice(0, 1, 48000);
  voice->sample_format = 6;
  voice->parameters_address = SAMPLES_GVA + coefficients;
  client_wave_buffer(voice, 0, 0, 0, 28)->size = 16;
  voice->wave_buffers[0].looping = 1;
  update();
  tick();
  int32_t joined[2 * TICK_FRAMES];
  for (uint32_t i = 0; i < TICK_FRAMES; i++) joined[i] = left(i);
  tick();
  for (uint32_t i = 0; i < TICK_FRAMES; i++) joined[TICK_FRAMES + i] = left(i);
  for (uint32_t i = DELAY + 28; i < 2 * TICK_FRAMES; i++) CHECK(joined[i] == joined[i - 28]);
  CHECK(joined[DELAY + 14] == k_second[0]);

  /* Several channels, or a buffer cut before its last sample: not played. */
  start(48000);
  voice = client_voice(0, 1, 48000);
  voice->sample_format = 6;
  client_wave_buffer(voice, 0, 0, 0, 20)->size = 11;
  update();
  tick();
  update();
  CHECK(is_silent() && consumed(0) == 1);
  voice = client_voice(0, 2, 48000);
  voice->sample_format = 6;
  client_wave_buffer(voice, 0, 0, 0, 14);
  update();
  tick();
  update();
  CHECK(is_silent() && consumed(0) == 1);
  client_write_ramp();
}

static void set_submix(uint32_t id, uint32_t destination, float volume) {
  Audren_Mix_In *mix = &g_update.mixes[id];
  *mix = (Audren_Mix_In){.volume = volume, .buffer_count = 2, .in_use = 1, .mix_id = id,
                         .destination_mix_id = destination,
                         .destination_splitter_id = NO_SPLITTER};
  mix->mix[0][0] = 1.0f;
}

static void test_submixes(void) {
  start(48000);
  write_level(8000);
  Audren_Voice_In *voice = client_voice(0, 1, 48000);
  client_wave_buffer(voice, 0, 0, 0, 100)->looping = 1;
  voice->mix_id = 1;
  /* 1 -> 3 -> 2 -> final: by number would be the wrong order. */
  set_submix(1, 3, 0.5f);
  set_submix(3, 2, 1.0f);
  set_submix(2, 0, 0.5f);
  g_update.mixes[2].mix[0][1] = -1.0f; /* crosses to the right as well */
  update();
  tick();
  CHECK(left(DELAY) == 2000 && right(DELAY) == -2000);
  g_update.mixes[1].volume = 1.0f;
  update();
  tick();
  CHECK(left(0) > 2000 && left(0) < 2050 && left(TICK_FRAMES - 1) == 4000);

  /* A submix that goes nowhere, or to a mix that is not there. */
  g_update.mixes[3].destination_mix_id = NO_MIX;
  update();
  tick();
  CHECK(is_silent());
  g_update.mixes[3].destination_mix_id = 2;
  g_update.mixes[2].in_use = 0;
  update();
  tick();
  CHECK(is_silent());

  /* A circle is silent; what is outside of it is heard. */
  set_submix(2, 3, 1.0f);
  set_submix(1, 0, 1.0f);
  Audren_Voice_In *other = client_voice(1, 1, 48000);
  client_wave_buffer(other, 0, 0, 0, 100)->looping = 1;
  other->mix_id = 2;
  update();
  tick();
  tick();
  CHECK(left(10) == 8000);
  client_write_ramp();
}

/* What Voland does not do is silent, or left out, and noted once. */
static void test_deviations(void) {
  start(48000);
  Audren_Voice_In *voice = client_voice(0, 1, 48000);
  client_wave_buffer(voice, 0, 0, 0, 480);
  voice->mix_id = NO_MIX;
  voice->splitter_id = 0;
  update();
  tick();
  CHECK(is_silent());
  const uint32_t logged = g_renderer.logged;
  CHECK(logged != 0);
  tick();
  update();
  CHECK(is_silent() && g_renderer.logged == logged && consumed(0) == 1); /* time passes */
  /* An unknown format. */
  voice = client_voice(0, 1, 48000);
  voice->sample_format = 5;
  client_wave_buffer(voice, 0, 0, 0, 480);
  update();
  tick();
  update();
  CHECK(is_silent() && consumed(0) == 1 && g_renderer.logged != logged);
  /* A circular buffer sink before the device's. */
  g_update.sinks[1] = g_update.sinks[0];
  g_update.sinks[0].type = 2;
  voice = client_voice(0, 1, 48000);
  client_wave_buffer(voice, 0, 0, 0, 480);
  update();
  tick();
  CHECK(is_ramp(DELAY, TICK_FRAMES, 1, 1));
}

/* Effects are answered with an empty status each, and sound goes through. */
static void test_effects(void) {
  Audren_Parameter config = client_config(48000);
  config.voice_count = 1;
  config.effect_count = 2;
  config.submix_count = 0;
  config.sink_count = 1;
  CHECK(audio_renderer_check(&config) == 0);
  audio_renderer_init(&g_renderer, &config);
  client_reset();
  client_wave_buffer(client_voice(0, 1, 48000), 0, 0, 0, 480);

  static const uint8_t k_effects[2 * 0xC0 + 0x20]; /* and a splitter section */
  Audren_Update_Header header = g_update.header;
  header.memory_pools_size = 6 * 0x20;
  header.channels_size = 0x70;
  header.voices_size = 0x170;
  header.effects_size = 2 * 0xC0;
  header.mixes_size = 0x930;
  header.sinks_size = 0x140;
  uint64_t at = UPDATE_GVA + sizeof header;
  const struct {
    const void *data;
    uint64_t size;
  } parts[] = {{&g_update.behavior, 0x10}, {g_update.pools, 6 * 0x20}, {g_update.channels, 0x70},
               {g_update.voices, 0x170},   {k_effects, sizeof k_effects}, {g_update.mixes, 0x930},
               {g_update.sinks, 0x140},    {g_update.performance, 0x10}};
  for (size_t i = 0; i < sizeof parts / sizeof parts[0]; i++) {
    write_guest(at, parts[i].data, parts[i].size);
    at += parts[i].size;
  }
  header.total_size = (uint32_t)(at - UPDATE_GVA);
  write_guest(UPDATE_GVA, &header, sizeof header);
  const IPC_Request req = {.context = &emu.hle};
  const IPC_Buffer in = {UPDATE_GVA, header.total_size};
  const IPC_Buffer out = {REPLY_GVA, 0x1000};
  CHECK(audio_renderer_request_update(&g_renderer, &req, &in, &out) == 0);
  read_guest(REPLY_GVA, &header, sizeof header);
  CHECK(header.memory_pools_size == 6 * 0x10 && header.effects_size == 2 * 0x10);
  CHECK(header.total_size == 0x40 + 6 * 0x10 + 0x10 + 2 * 0x10 + 0x20 + 0x10 + 0xB0);
  tick();
  CHECK(is_ramp(DELAY, TICK_FRAMES, 1, 1));
}

static void test_reply(void) {
  start(48000);
  static const uint32_t k_states[7][2] = {{0, 0}, {1, 0}, {2, 3}, {3, 0}, {4, 5}, {5, 0}, {6, 0}};
  for (uint32_t i = 0; i < 7; i++) g_update.pools[i].state = k_states[i][0];
  Client_Reply filler;
  memset(&filler, 0xEE, sizeof filler);
  write_guest(REPLY_GVA, &filler, sizeof filler);
  update();
  for (uint32_t i = 0; i < 7; i++) CHECK(g_reply.pools[i].state == k_states[i][1]);
  CHECK(g_reply.header.revision == REV4 && g_reply.header.total_size == sizeof g_reply);
  CHECK(g_reply.header.memory_pools_size == sizeof g_reply.pools);
  CHECK(g_reply.header.voices_size == sizeof g_reply.voices);
  CHECK(g_reply.header.sinks_size == sizeof g_reply.sinks && g_reply.header.mixes_size == 0);
  CHECK(g_reply.header.effects_size == 0 && g_reply.header.performance_size == 0x10);
  CHECK(g_reply.header.behavior_size == 0xB0 && g_reply.behavior[0xAF] == 0);
}

/* A bad update is refused whole. */
static void refused(uint32_t result) {
  static Audio_Renderer before;
  before = g_renderer;
  CHECK(update_sized(sizeof g_update, sizeof g_reply) == result);
  CHECK(memcmp(&before, &g_renderer, sizeof before) == 0);
}

static void test_malformed(void) {
  start(48000);
  Audren_Voice_In *voice = client_voice(0, 1, 48000);
  client_wave_buffer(voice, 0, 0, 0, 8000);
  update();
  tick();
  const Client_Update good = g_update;
  uint32_t *header = (uint32_t *)&g_update.header;
  static const uint32_t k_words[] = {0, 1, 2, 3, 4, 6, 7, 15};
  for (uint32_t i = 0; i < sizeof k_words / sizeof k_words[0]; i++) {
    static const uint32_t k_values[] = {0, 0x10000, UINT32_MAX};
    for (uint32_t k = 0; k < 3; k++) {
      header[k_words[i]] = k_values[k];
      refused(INVALID_UPDATE_INFO);
      g_update = good;
    }
  }
  header[5] = UINT32_MAX; /* effects and performance leave the buffer */
  refused(INVALID_UPDATE_INFO);
  g_update = good;
  header[8] = UINT32_MAX;
  refused(INVALID_UPDATE_INFO);
  g_update = good;

#define REFUSED(change)           \
  do {                            \
    change;                       \
    refused(INVALID_UPDATE_INFO); \
    g_update = good;              \
  } while (0)
  REFUSED(g_update.channels[0].id = VOICES);
  REFUSED((g_update.channels[1].in_use = 1, g_update.channels[1].id = 0));
  REFUSED(g_update.voices[0].id = VOICES);
  REFUSED(g_update.voices[1] = g_update.voices[0]);
  REFUSED(g_update.voices[0].channel_count = 0);
  REFUSED(g_update.voices[0].channel_count = 7);
  REFUSED(g_update.voices[0].channel_ids[0] = VOICES);
  REFUSED(g_update.voices[0].mix_id = MIXES);
  REFUSED(g_update.mixes[0].mix_id = MIXES);
  REFUSED(g_update.mixes[1] = g_update.mixes[0]);
  REFUSED(g_update.mixes[0].buffer_count = 25);
  REFUSED(g_update.mixes[0].buffer_count = 9); /* eight in all */
  REFUSED(g_update.mixes[0].destination_mix_id = MIXES);
  REFUSED(g_update.sinks[0].input_count = 0);
  REFUSED(g_update.sinks[0].input_count = 7);
#undef REFUSED

  CHECK(update_sized(sizeof g_update - 1, sizeof g_reply) == INVALID_UPDATE_INFO);
  CHECK(update_sized(0x20, sizeof g_reply) != 0);
  CHECK(update_sized(sizeof g_update, sizeof g_reply - 1) == INSUFFICIENT_BUFFER);
  const IPC_Request req = {.context = &emu.hle};
  const IPC_Buffer in = {UPDATE_GVA, sizeof g_update};
  const IPC_Buffer nowhere = {0x1000, sizeof g_reply};
  static Audio_Renderer before;
  before = g_renderer;
  CHECK(audio_renderer_request_update(&g_renderer, &req, &in, &nowhere) != 0);
  CHECK(memcmp(&before, &g_renderer, sizeof before) == 0);
  tick(); /* and it plays on */
  CHECK(is_ramp(0, TICK_FRAMES, 239, 1));
}

int main(void) {
  CHECK_OK(emulator_create(&emu));
  load_program();
  client_write_ramp();
  test_layout();
  test_check();
  test_copy();
  test_gains();
  test_rates();
  test_wave_buffers();
  test_play_states();
  test_filters();
  test_adpcm();
  test_submixes();
  test_deviations();
  test_effects();
  test_reply();
  test_malformed();
  emulator_destroy(&emu);
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
