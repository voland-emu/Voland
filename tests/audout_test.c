/**
 * audout:u through the SVC path (docs/DESIGN.md §12 item 10, §14): what
 * libnx's audout sends, and the ticks of core/audio/audio_output.h that play
 * the buffers. What comes out is read from the audio ring.
 */
#define CHECK_NAME "audout_test"
#include "check.h"

#include <math.h>

#include "audio/audio_ring.h"
#include "vi_client.h"

#define TICK 5100000u
#define TICK_FRAMES 240u
#define SVC_RESET_SIGNAL 0x17u

#define NOT_FOUND 0x299u /* 2153-0001 and so on, as programs see them */
#define OPERATION_FAILED 0x499u
#define INVALID_SAMPLE_RATE 0x699u
#define OUT_OF_RESOURCE 0xA99u
#define TOO_MANY_BUFFERS 0x1099u
#define INVALID_CHANNEL_COUNT 0x1499u

#define NAME_IN_GVA (g_scratch + 0x3000u)
#define NAME_OUT_GVA (g_scratch + 0x3200u)
#define WIRE_GVA (g_scratch + 0x3400u)
#define TAGS_GVA (g_scratch + 0x3500u)
#define SAMPLES_GVA (g_scratch + 0x10000u)
#define SAMPLES_BYTES 0x20000u

static uint32_t g_manager, g_out, g_event;
static uint64_t g_now; /* virtual time */
static float g_heard[2 * AUDIO_RING_CAPACITY_FRAMES];

/* A new program with the manager open and nothing in the ring. */
static void restart(void) {
  emulator_unload_program(&emu);
  load_program();
  g_now = 0;
  while (audio_ring_read(g_heard, AUDIO_RING_CAPACITY_FRAMES) > 0) continue;
  g_manager = get_service("audout:u");
}

typedef struct Opened {
  uint32_t rate, channels, format, state;
} Opened;

/* audoutOpenAudioOut. */
static uint32_t open_out(uint32_t command, const char *name, uint32_t rate, uint32_t channels,
                         Opened *opened, uint32_t *out) {
  char padded[0x100] = {0};
  memcpy(padded, name, strlen(name));
  write_guest(NAME_IN_GVA, padded, sizeof padded);
  const uint32_t in[4] = {rate, channels, 0, 0};
  const Message m = {.command = command, .data = in, .data_size = 16, .send_pid = true,
                     .handle_count = 1, .handles = {0xFFFF8001u}, .in_count = 1, .out_count = 1,
                     .in = {{NAME_IN_GVA, 0x100}}, .out = {{NAME_OUT_GVA, 0x100}},
                     .plain_in = command == 1};
  Fixture_Libnx_Response view;
  const uint32_t result = vi_command(g_manager, &m, opened, 4, &view);
  if (result == 0) {
    CHECK(view.num_move_handles == 1);
    *out = view.move_handles[0];
  }
  return result;
}

static void start_with(uint32_t channels) {
  Opened opened;
  restart();
  CHECK(open_out(3, "", 48000, channels | 0xCAFE0000u, &opened, &g_out) == 0);
  CHECK(get_event(g_out, 4, NULL, 0, &g_event) == 0);
}

static uint32_t get_u32(uint32_t command) {
  const Message m = {.command = command};
  Fixture_Libnx_Response view;
  uint32_t value = 0xFFFFFFFFu;
  CHECK(vi_command(g_out, &m, &value, 1, &view) == 0);
  return value;
}

static uint32_t append_wire(uint32_t command, uint64_t tag, const uint64_t wire[5]) {
  write_guest(WIRE_GVA, wire, 40);
  const Message m = {.command = command, .data = &tag, .data_size = 8, .in_count = 1,
                     .in = {{WIRE_GVA, 40}}, .plain_in = command == 3};
  Fixture_Libnx_Response view;
  return vi_command(g_out, &m, NULL, 0, &view);
}
/* `size` bytes at `offset` of the samples. */
static uint32_t append(uint64_t tag, uint64_t offset, uint64_t size) {
  const uint64_t wire[5] = {0, SAMPLES_GVA, SAMPLES_BYTES, size, offset};
  return append_wire(7, tag, wire);
}

/* Up to `room` tags; what is not written stays 0. */
static uint32_t released(uint32_t command, uint64_t *tags, uint32_t room) {
  static const uint64_t k_none[40];
  write_guest(TAGS_GVA, k_none, sizeof k_none);
  const Message m = {.command = command, .out_count = 1, .out = {{TAGS_GVA, room * 8}}};
  Fixture_Libnx_Response view;
  uint32_t count = 0;
  CHECK(vi_command(g_out, &m, &count, 1, &view) == 0);
  read_guest(TAGS_GVA, tags, (uint64_t)room * 8);
  return count;
}

static bool contains(uint64_t tag) {
  const Message m = {.command = 6, .data = &tag, .data_size = 8};
  Fixture_Libnx_Response view;
  uint32_t found = 0;
  CHECK(vi_command(g_out, &m, &found, 1, &view) == 0);
  return (found & 0xFF) != 0;
}

static bool signaled(void) {
  const uint32_t result = wait_handle(g_event, 0);
  CHECK(result == 0 || result == KERNEL_TIMED_OUT);
  return result == 0;
}
static void reset_event(void) {
  regs()->x[0] = g_event;
  CHECK(svc(SVC_RESET_SIGNAL) == 0);
}

/* The next tick; its samples are in g_heard. */
static void tick(void) {
  g_now += TICK;
  audio_output_update(emu.audio_output, g_now);
  CHECK(audio_ring_read(g_heard, AUDIO_RING_CAPACITY_FRAMES) == TICK_FRAMES);
}
static int32_t heard(uint32_t frame, uint32_t channel) {
  return (int32_t)(g_heard[2 * frame + channel] * 32768.0f);
}
static bool heard_all(uint32_t from, uint32_t to, int32_t value) {
  for (uint32_t i = from; i < to; i++) {
    if (heard(i, 0) != value || heard(i, 1) != value) return false;
  }
  return true;
}

/* Sample i is i + 1, from the start of the samples. */
static void write_ramp(void) {
  static int16_t samples[8192];
  for (uint32_t i = 0; i < 8192; i++) samples[i] = (int16_t)(i + 1);
  write_guest(SAMPLES_GVA, samples, sizeof samples);
}

static void test_list(void) {
  restart();
  for (uint32_t command = 0; command <= 2; command += 2) {
    const uint8_t filler[0x200] = {0};
    write_guest(NAME_OUT_GVA, filler, sizeof filler);
    const Message m = {.command = command, .out_count = 1, .out = {{NAME_OUT_GVA, 0x200}}};
    Fixture_Libnx_Response view;
    uint32_t count = 0;
    CHECK(vi_command(g_manager, &m, &count, 1, &view) == 0 && count == 1);
    char name[0x100];
    read_guest(NAME_OUT_GVA, name, sizeof name);
    CHECK(strcmp(name, "DeviceOut") == 0);
  }
  const Message small = {.command = 2, .out_count = 1, .out = {{NAME_OUT_GVA, 0xFF}}};
  Fixture_Libnx_Response view;
  uint32_t count = 9;
  CHECK(vi_command(g_manager, &small, &count, 1, &view) == 0 && count == 0);
}

static void test_open(void) {
  static const struct {
    const char *name;
    uint32_t rate, channels, result, got_channels;
  } k_cases[] = {
      {"", 0, 0, 0, 2},
      {"DeviceOut", 48000, 0xCAFE0002u, 0, 2},
      {"", 48000, 1, 0, 1},
      {"", 48000, 6, 0, 6},
      {"Speaker", 48000, 2, NOT_FOUND, 0},
      {"DeviceOutX", 48000, 2, NOT_FOUND, 0},
      {"", 44100, 2, INVALID_SAMPLE_RATE, 0},
      {"", 1, 2, INVALID_SAMPLE_RATE, 0},
      {"", 48000, 3, INVALID_CHANNEL_COUNT, 0},
      {"", 48000, 7, INVALID_CHANNEL_COUNT, 0},
  };
  restart();
  for (uint32_t command = 1; command <= 3; command += 2) {
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
      Opened opened;
      uint32_t out = 0;
      CHECK(open_out(command, k_cases[i].name, k_cases[i].rate, k_cases[i].channels, &opened,
                     &out) == k_cases[i].result);
      if (k_cases[i].result != 0) continue;
      CHECK(opened.rate == 48000 && opened.channels == k_cases[i].got_channels);
      CHECK(opened.format == 2 && opened.state == 1);
      char name[0x100];
      read_guest(NAME_OUT_GVA, name, sizeof name);
      CHECK(strcmp(name, "DeviceOut") == 0);
      CHECK(close_handle(out) == 0);
    }
  }
  /* Four at a time; one that is closed makes room. */
  Opened opened;
  uint32_t out[5];
  for (uint32_t i = 0; i < 4; i++) CHECK(open_out(3, "", 0, 2, &opened, &out[i]) == 0);
  CHECK(open_out(3, "", 0, 2, &opened, &out[4]) == OUT_OF_RESOURCE);
  CHECK(close_handle(out[1]) == 0);
  CHECK(open_out(3, "", 0, 2, &opened, &out[4]) == 0);
}

static void test_state(void) {
  start_with(2);
  CHECK(get_u32(0) == 1);
  CHECK(audio_output_next_deadline(emu.audio_output, g_now) == SCHEDULER_NO_DEADLINE);
  CHECK(vi_simple(g_out, 1, NULL, 0) == 0 && get_u32(0) == 0);
  CHECK(vi_simple(g_out, 1, NULL, 0) == OPERATION_FAILED);
  CHECK(audio_output_next_deadline(emu.audio_output, g_now) == TICK);
  tick(); /* started without buffers: silence, on time */
  CHECK(heard_all(0, TICK_FRAMES, 0) && !signaled());
  CHECK(vi_simple(g_out, 2, NULL, 0) == 0 && get_u32(0) == 1);
  CHECK(vi_simple(g_out, 2, NULL, 0) == 0); /* again: nothing to do */
  CHECK(vi_simple(g_out, 99, NULL, 0) != 0);
}

static void test_playback(void) {
  start_with(2);
  write_ramp();
  /* 100 frames at an offset of 40 bytes, 300 frames, and none at all. */
  CHECK(append(0xA1, 40, 400) == 0 && append(0xA2, 800, 1200) == 0 && append(0xA3, 0, 0) == 0);
  CHECK(get_u32(9) == 3 && contains(0xA1) && contains(0xA3) && !contains(0xA4));
  g_now += TICK;
  audio_output_update(emu.audio_output, g_now); /* not started: nothing is played */
  CHECK(audio_ring_status().fill_frames == 0 && get_u32(9) == 3);

  CHECK(vi_simple(g_out, 1, NULL, 0) == 0);
  tick(); /* all of the first and 140 frames of the second */
  for (uint32_t i = 0; i < TICK_FRAMES; i++) {
    const int32_t first = i < 100 ? 21 + 2 * (int32_t)i : 401 + 2 * (int32_t)(i - 100);
    CHECK(heard(i, 0) == first && heard(i, 1) == first + 1);
  }
  CHECK(signaled() && get_u32(9) == 2);
  reset_event();
  uint64_t tags[4];
  CHECK(contains(0xA1));
  CHECK(released(8, tags, 4) == 1 && tags[0] == 0xA1 && tags[1] == 0 && !contains(0xA1));
  CHECK(released(8, tags, 4) == 0);

  tick(); /* the other 160, then the empty one, then silence */
  CHECK(heard(0, 0) == 681 && heard(159, 1) == 1000 && heard_all(160, TICK_FRAMES, 0));
  CHECK(signaled() && get_u32(9) == 0);
  CHECK(released(5, tags, 1) == 1 && tags[0] == 0xA2); /* one at a time */
  CHECK(released(5, tags, 1) == 1 && tags[0] == 0xA3);

  uint64_t played = 0;
  const Message count = {.command = 10};
  Fixture_Libnx_Response view;
  CHECK(vi_command(g_out, &count, &played, 2, &view) == 0 && played == 400);
}

/* The program may write its samples until the tick that plays them. */
static void test_reads_late(void) {
  start_with(1);
  int16_t samples[2 * TICK_FRAMES];
  for (uint32_t i = 0; i < 2 * TICK_FRAMES; i++) samples[i] = 5;
  write_guest(SAMPLES_GVA, samples, sizeof samples);
  CHECK(append(1, 0, sizeof samples) == 0 && vi_simple(g_out, 1, NULL, 0) == 0);
  tick();
  CHECK(heard_all(0, TICK_FRAMES, 5));
  samples[2 * TICK_FRAMES - 1] = 9;
  write_guest(SAMPLES_GVA, samples, sizeof samples);
  tick();
  CHECK(heard_all(0, TICK_FRAMES - 1, 5) && heard(TICK_FRAMES - 1, 0) == 9);
}

static void test_surround(void) {
  start_with(6);
  int16_t samples[6 * TICK_FRAMES] = {0};
  for (uint32_t i = 0; i < TICK_FRAMES; i++) {
    samples[6 * i] = 100;      /* FL */
    samples[6 * i + 3] = 9999; /* LFE: left out */
    samples[6 * i + 5] = 1000; /* RR */
  }
  write_guest(SAMPLES_GVA, samples, sizeof samples);
  CHECK(append(1, 0, sizeof samples) == 0 && vi_simple(g_out, 1, NULL, 0) == 0);
  tick();
  CHECK(heard(0, 0) == 100 && heard(0, 1) == 707 && heard(TICK_FRAMES - 1, 1) == 707);
  CHECK(signaled());
}

static void test_queue_limit(void) {
  start_with(2);
  for (uint32_t i = 0; i < 32; i++) CHECK(append(i + 1, 0, 4 * TICK_FRAMES) == 0);
  CHECK(append(33, 0, 960) == TOO_MANY_BUFFERS && get_u32(9) == 32);
  CHECK(vi_simple(g_out, 1, NULL, 0) == 0);
  tick();
  CHECK(append(33, 0, 960) == TOO_MANY_BUFFERS); /* until its tag is taken back */
  uint64_t tags[32];
  /* Round the ring of buffers more than once. */
  for (uint32_t i = 0; i < 40; i++) {
    CHECK(released(8, tags, 32) == 1 && tags[0] == i + 1);
    CHECK(append(i + 33, 0, 960) == 0);
    tick();
  }
  /* Stop gives back the rest, in order; so does Flush. */
  reset_event();
  CHECK(vi_simple(g_out, 2, NULL, 0) == 0 && signaled() && get_u32(9) == 0);
  CHECK(released(8, tags, 32) == 32 && tags[0] == 41 && tags[31] == 72);
  reset_event();
  CHECK((get_u32(11) & 0xFF) == 0 && !signaled());
  CHECK(append(1, 0, 960) == 0 && append(2, 0, 960) == 0);
  CHECK((get_u32(11) & 0xFF) == 1 && signaled());
  CHECK(released(8, tags, 32) == 2 && tags[1] == 2);
}

static void test_volume(void) {
  start_with(2);
  int16_t samples[2 * TICK_FRAMES];
  for (uint32_t i = 0; i < 2 * TICK_FRAMES; i++) samples[i] = 24000;
  write_guest(SAMPLES_GVA, samples, sizeof samples);
  for (uint32_t i = 0; i < 4; i++) CHECK(append(i, 0, sizeof samples) == 0);
  CHECK(vi_simple(g_out, 1, NULL, 0) == 0);
  float volume = 0.5f;
  CHECK(vi_simple(g_out, 12, &volume, 4) == 0);
  const uint32_t bits = get_u32(13);
  CHECK(memcmp(&bits, &volume, 4) == 0);
  tick(); /* from full to half without a step */
  CHECK(heard(0, 0) > 23900 && heard(TICK_FRAMES - 1, 1) == 12000);
  tick();
  CHECK(heard_all(0, TICK_FRAMES, 12000));
  volume = 4.0f;
  CHECK(vi_simple(g_out, 12, &volume, 4) == 0);
  tick();
  tick();
  CHECK(heard_all(0, TICK_FRAMES, 32767));
  volume = NAN;
  CHECK(vi_simple(g_out, 12, &volume, 4) == OPERATION_FAILED);
  volume = INFINITY;
  CHECK(vi_simple(g_out, 12, &volume, 4) == OPERATION_FAILED);
}

/* Samples that are not there are silence and still take their time. */
static void test_unreadable(void) {
  start_with(2);
  write_ramp();
  const uint64_t nowhere[5] = {0, 0x10, 960, 960, 0};
  const uint64_t endless[5] = {0, UINT64_MAX - 100, UINT64_MAX, UINT64_MAX, UINT64_MAX};
  CHECK(append_wire(3, 1, nowhere) == 0 && append(2, 0, 960) == 0);
  CHECK(append_wire(7, 3, endless) == 0 && vi_simple(g_out, 1, NULL, 0) == 0);
  tick();
  CHECK(heard_all(0, TICK_FRAMES, 0) && signaled());
  tick();
  CHECK(heard(0, 0) == 1);
  tick();
  CHECK(heard_all(0, TICK_FRAMES, 0) && get_u32(9) == 1);
  /* An unreadable description is an error, and nothing is queued. */
  const uint64_t tag = 4;
  const Message m = {.command = 7, .data = &tag, .data_size = 8, .in_count = 1, .in = {{0x10, 40}}};
  Fixture_Libnx_Response view;
  CHECK(vi_command(g_out, &m, NULL, 0, &view) != 0 && get_u32(9) == 1);
}

static void test_two_outputs(void) {
  start_with(2);
  write_ramp();
  CHECK(append(1, 0, 960) == 0 && vi_simple(g_out, 1, NULL, 0) == 0);
  const uint32_t first = g_out;
  Opened opened;
  CHECK(open_out(3, "", 0, 2, &opened, &g_out) == 0);
  CHECK(append(2, 0, 960) == 0 && vi_simple(g_out, 1, NULL, 0) == 0);
  /* Released before there was an event: it is signaled from the start. */
  tick();
  CHECK(heard(0, 0) == 2 && heard(100, 0) == 402);
  CHECK(get_event(g_out, 4, NULL, 0, &g_event) == 0 && signaled());
  /* The last handle closes the output, playing or not. */
  CHECK(close_handle(g_out) == 0);
  CHECK(audio_output_next_deadline(emu.audio_output, g_now) != SCHEDULER_NO_DEADLINE);
  CHECK(close_handle(first) == 0);
  CHECK(audio_output_next_deadline(emu.audio_output, g_now) == SCHEDULER_NO_DEADLINE);
}

static void test_unload(void) {
  start_with(2);
  CHECK(append(1, 0, 9600) == 0 && vi_simple(g_out, 1, NULL, 0) == 0);
  tick();
  CHECK(audio_ring_status().active);
  emulator_unload_program(&emu);
  CHECK(!audio_ring_status().active);
  CHECK(audio_output_next_deadline(emu.audio_output, 0) == SCHEDULER_NO_DEADLINE);
  start_with(2); /* the same emulator plays the next program */
  write_ramp();
  CHECK(get_u32(9) == 0 && append(1, 0, 960) == 0 && vi_simple(g_out, 1, NULL, 0) == 0);
  tick();
  CHECK(heard(0, 0) == 1);
}

int main(void) {
  CHECK_OK(emulator_create(&emu));
  load_program();
  test_list();
  test_open();
  test_state();
  test_playback();
  test_reads_late();
  test_surround();
  test_queue_limit();
  test_volume();
  test_unreadable();
  test_two_outputs();
  test_unload();
  emulator_destroy(&emu);
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
