/**
 * audren:u through the SVC path (docs/DESIGN.md §12 item 10, §14): what
 * libnx's audren and auddev send, and the ticks that play it.
 * audio_renderer_test.c has what an update means.
 */
#define CHECK_NAME "audren_test"
#include "check.h"

#include <math.h>

#include "audio/audio_ring.h"
#include "audren_client.h"
#include "vi_client.h"

#define TICK 5100000u
#define TICK_FRAMES 240u
#define SVC_RESET_SIGNAL 0x17u

#define NOT_FOUND 0x299u
#define OPERATION_FAILED 0x499u
#define INVALID_SAMPLE_RATE 0x699u
#define INSUFFICIENT_BUFFER 0x899u
#define OUT_OF_RESOURCE 0xA99u
#define INVALID_UPDATE_INFO 0x5299u
#define NOT_SUPPORTED 0x40299u

#define NAMES_GVA (g_scratch + 0xC000u)

static uint32_t g_manager, g_session, g_ready;
static uint64_t g_now;
static float g_heard[2 * AUDIO_RING_CAPACITY_FRAMES];

static void restart(void) {
  emulator_unload_program(&emu);
  load_program();
  g_now = 0;
  while (audio_ring_read(g_heard, AUDIO_RING_CAPACITY_FRAMES) > 0) continue;
  client_reset();
  client_write_ramp();
  g_manager = get_service("audren:u");
}

static uint32_t work_buffer_size(const Audren_Parameter *config, uint64_t *out) {
  const Message m = {.command = 1, .data = config, .data_size = sizeof *config};
  Fixture_Libnx_Response view;
  return vi_command(g_manager, &m, out, 2, &view);
}

/* _audrenOpenAudioRenderer. */
static uint32_t open_renderer(const Audren_Parameter *config, uint64_t work_size, uint32_t *out) {
  uint8_t in[0x48] = {0};
  memcpy(in, config, 0x34);
  memcpy(in + 0x38, &work_size, 8);
  const Message m = {.data = in, .data_size = sizeof in, .send_pid = true, .handle_count = 2,
                     .handles = {0xFFFF8001u, 0xFFFF8001u}};
  Fixture_Libnx_Response view;
  const uint32_t result = vi_command(g_manager, &m, NULL, 0, &view);
  CHECK(view.num_move_handles == (result == 0 ? 1u : 0u));
  if (result == 0) *out = view.move_handles[0];
  return result;
}

static void open_default(void) {
  const Audren_Parameter config = client_config(48000);
  uint64_t size = 0;
  CHECK(work_buffer_size(&config, &size) == 0);
  CHECK(open_renderer(&config, size, &g_session) == 0);
  CHECK(get_event(g_session, 7, NULL, 0, &g_ready) == 0);
}

static uint32_t request_update(uint32_t command, bool as_pointers) {
  write_guest(UPDATE_GVA, &g_update, sizeof g_update);
  const Message m = {.command = command, .in_count = 1, .out_count = 2,
                     .plain_in = command == 4, .as_pointers = as_pointers,
                     .in = {{UPDATE_GVA, sizeof g_update}},
                     .out = {{REPLY_GVA, sizeof g_reply}, {0, 0}}};
  Fixture_Libnx_Response view;
  const uint32_t result = vi_command(g_session, &m, NULL, 0, &view);
  if (result == 0) client_sent();
  return result;
}

static uint32_t get_word(uint32_t session, uint32_t command) {
  const Message m = {.command = command};
  Fixture_Libnx_Response view;
  uint32_t value = 0xFFFFFFFFu;
  CHECK(vi_command(session, &m, &value, 1, &view) == 0);
  return value;
}

static bool signaled(uint32_t event) {
  const uint32_t result = wait_handle(event, 0);
  CHECK(result == 0 || result == KERNEL_TIMED_OUT);
  return result == 0;
}
static void reset_event(uint32_t event) {
  regs()->x[0] = event;
  CHECK(svc(SVC_RESET_SIGNAL) == 0);
}

static void tick(void) {
  g_now += TICK;
  audio_output_update(emu.audio_output, g_now);
  CHECK(audio_ring_read(g_heard, AUDIO_RING_CAPACITY_FRAMES) == TICK_FRAMES);
}
static int32_t heard(uint32_t frame, uint32_t channel) {
  return (int32_t)(g_heard[2 * frame + channel] * 32768.0f);
}

static void test_open(void) {
  restart();
  Audren_Parameter config = client_config(48000);
  uint64_t size = 0;
  CHECK(work_buffer_size(&config, &size) == 0 && size > 0 && size % 0x1000 == 0);
  uint32_t session[3];
  CHECK(open_renderer(&config, size - 1, &session[0]) == INSUFFICIENT_BUFFER);
  config.revision += 1u << 24;
  CHECK(work_buffer_size(&config, &size) == NOT_SUPPORTED);
  CHECK(open_renderer(&config, size, &session[0]) == NOT_SUPPORTED);
  config = client_config(48000);
  config.sample_rate = 44100;
  CHECK(open_renderer(&config, size, &session[0]) == INVALID_SAMPLE_RATE);
  config = client_config(32000);
  CHECK(open_renderer(&config, size, &session[0]) == 0);
  CHECK(open_renderer(&config, size, &session[1]) == 0);
  CHECK(open_renderer(&config, size, &session[2]) == OUT_OF_RESOURCE);
  CHECK(close_handle(session[0]) == 0);
  config = client_config(48000);
  CHECK(open_renderer(&config, size, &session[2]) == 0);
  CHECK(get_word(session[1], 0) == 32000 && get_word(session[1], 1) == 160);
  CHECK(get_word(session[2], 0) == 48000 && get_word(session[2], 1) == 240);
  CHECK(get_word(session[2], 2) == 8);
  /* Manual execution, and anything unknown. */
  CHECK(vi_simple(g_manager, 3, NULL, 0) != 0 && vi_simple(session[2], 99, NULL, 0) != 0);
  CHECK(vi_simple(g_manager, 1, NULL, 0) != 0 && vi_simple(g_manager, 0, NULL, 0) != 0);
}

static void test_playback(void) {
  restart();
  open_default();
  CHECK(get_word(g_session, 3) == 1);
  client_wave_buffer(client_voice(0, 1, 48000), 0, 0, 0, 1000);
  CHECK(request_update(10, false) == 0);
  CHECK(g_reply.header.total_size == sizeof g_reply);
  CHECK(audio_output_next_deadline(emu.audio_output, g_now) == SCHEDULER_NO_DEADLINE);
  CHECK(vi_simple(g_session, 5, NULL, 0) == 0 && get_word(g_session, 3) == 0);
  CHECK(!signaled(g_ready));
  tick();
  CHECK(heard(2, 0) == 1 && heard(239, 0) == 238 && heard(239, 1) == 0);
  CHECK(signaled(g_ready));
  reset_event(g_ready);
  tick();
  CHECK(heard(0, 0) == 239 && signaled(g_ready));

  /* The other ways to send an update. */
  CHECK(request_update(4, false) == 0 && g_reply.voices[0].played_samples == 480);
  g_update.header.total_size = 0;
  CHECK(request_update(10, false) == INVALID_UPDATE_INFO);
  CHECK(request_update(4, false) == INVALID_UPDATE_INFO);
  CHECK(vi_simple(g_session, 10, NULL, 0) != 0 && vi_simple(g_session, 4, NULL, 0) != 0);

  reset_event(g_ready);
  CHECK(vi_simple(g_session, 6, NULL, 0) == 0 && get_word(g_session, 3) == 1);
  CHECK(audio_output_next_deadline(emu.audio_output, g_now) == SCHEDULER_NO_DEADLINE);
  g_now += TICK;
  audio_output_update(emu.audio_output, g_now);
  CHECK(!signaled(g_ready) && audio_ring_status().fill_frames == 0);
  CHECK(vi_simple(g_session, 5, NULL, 0) == 0);
  tick(); /* where it left off */
  CHECK(heard(0, 0) == 479);
  CHECK(close_handle(g_session) == 0);
  CHECK(audio_output_next_deadline(emu.audio_output, g_now) == SCHEDULER_NO_DEADLINE);
}

/* An update small enough for the pointer buffer may come and go through it. */
static void test_pointers(void) {
  restart();
  Audren_Parameter config = client_config(48000);
  config.voice_count = 1;
  config.submix_count = 0;
  config.sink_count = 1;
  uint64_t size = 0;
  CHECK(work_buffer_size(&config, &size) == 0 && open_renderer(&config, size, &g_session) == 0);
  Audren_Update_Header header = g_update.header;
  header.memory_pools_size = 4 * 0x20;
  header.channels_size = 0x70;
  header.voices_size = 0x170;
  header.mixes_size = 0x930;
  header.sinks_size = 0x140;
  header.total_size = 0x40 + 0x10 + 4 * 0x20 + 0x70 + 0x170 + 0x930 + 0x140 + 0x10;
  static const uint8_t k_zero[0x1000];
  write_guest(UPDATE_GVA, k_zero, sizeof k_zero);
  write_guest(UPDATE_GVA, &header, sizeof header);
  const Message m = {.command = 10, .in_count = 1, .out_count = 2, .as_pointers = true,
                     .in = {{UPDATE_GVA, header.total_size}},
                     .out = {{REPLY_GVA, 0x800}, {0, 0}}};
  Fixture_Libnx_Response view;
  CHECK(vi_command(g_session, &m, NULL, 0, &view) == 0);
  read_guest(REPLY_GVA, &header, sizeof header);
  CHECK(header.total_size == 0x40 + 4 * 0x10 + 0x10 + 0x20 + 0x10 + 0xB0);
}

static void test_settings(void) {
  restart();
  open_default();
  CHECK(get_word(g_session, 9) == 100);
  uint32_t percent = 70;
  CHECK(vi_simple(g_session, 8, &percent, 4) == 0 && get_word(g_session, 9) == 70);
  percent = 101;
  CHECK(vi_simple(g_session, 8, &percent, 4) == OPERATION_FAILED);
  CHECK(get_word(g_session, 9) == 70);
  const float drop = 1.5f;
  CHECK(vi_simple(g_session, 12, &drop, 4) == 0);
  const uint32_t bits = get_word(g_session, 13);
  CHECK(memcmp(&bits, &drop, 4) == 0);
}

static uint32_t set_volume(uint32_t device, uint32_t command, const char *name, float volume) {
  char padded[0x100] = {0};
  memcpy(padded, name, strlen(name));
  write_guest(NAMES_GVA, padded, sizeof padded);
  const Message m = {.command = command, .data = &volume, .data_size = 4, .in_count = 1,
                     .in = {{NAMES_GVA, 0x100}}, .plain_in = command == 1};
  Fixture_Libnx_Response view;
  return vi_command(device, &m, NULL, 0, &view);
}
static float get_volume(uint32_t device, uint32_t command, const char *name) {
  char padded[0x100] = {0};
  memcpy(padded, name, strlen(name));
  write_guest(NAMES_GVA, padded, sizeof padded);
  const Message m = {.command = command, .in_count = 1, .in = {{NAMES_GVA, 0x100}},
                     .plain_in = command == 2};
  Fixture_Libnx_Response view;
  float volume = -1.0f;
  CHECK(vi_command(device, &m, &volume, 1, &view) == 0);
  return volume;
}

static void test_devices(void) {
  static const char *const k_names[3] = {"AudioStereoJackOutput", "AudioBuiltInSpeakerOutput",
                                         "AudioTvOutput"};
  restart();
  const uint64_t user = 0;
  uint32_t device = 0;
  CHECK(get_session(g_manager, 4, &user, 8, &device) == 0 && close_handle(device) == 0);
  CHECK(get_session(g_manager, 2, &user, 8, &device) == 0);
  char names[3][0x100];
  Fixture_Libnx_Response view;
  uint32_t count = 0;
  static const uint32_t k_list[] = {0, 6};
  static const uint32_t k_active[] = {3, 10};
  for (uint32_t i = 0; i < 2; i++) {
    const Message list = {.command = k_list[i], .out_count = 1, .out = {{NAMES_GVA, 0x400}}};
    CHECK(vi_command(device, &list, &count, 1, &view) == 0 && count == 3);
    read_guest(NAMES_GVA, names, sizeof names);
    for (uint32_t k = 0; k < 3; k++) CHECK(strcmp(names[k], k_names[k]) == 0);
    const Message active = {.command = k_active[i], .out_count = 1, .out = {{NAMES_GVA, 0x100}}};
    CHECK(vi_command(device, &active, NULL, 0, &view) == 0);
    read_guest(NAMES_GVA, names, 0x100);
    CHECK(strcmp(names[0], k_names[1]) == 0);
  }
  const Message few = {.command = 6, .out_count = 1, .out = {{NAMES_GVA, 0x2FF}}};
  CHECK(vi_command(device, &few, &count, 1, &view) == 0 && count == 2);
  const Message none = {.command = 6, .out_count = 1, .out = {{NAMES_GVA, 0x10}}};
  CHECK(vi_command(device, &none, &count, 1, &view) == 0 && count == 0);

  CHECK(get_volume(device, 8, k_names[0]) == 1.0f);
  CHECK(set_volume(device, 7, k_names[0], 0.5f) == 0 && get_volume(device, 2, k_names[0]) == 0.5f);
  CHECK(set_volume(device, 7, "Radio", 0.5f) == NOT_FOUND);
  CHECK(set_volume(device, 7, k_names[1], NAN) == OPERATION_FAILED);
  CHECK(get_word(device, 5) == 2);
  static const uint32_t k_events[] = {4, 11, 12};
  for (uint32_t i = 0; i < 3; i++) {
    uint32_t event = 0;
    CHECK(get_event(device, k_events[i], NULL, 0, &event) == 0 && !signaled(event));
  }

  /* Only the active device's volume is heard. */
  open_default();
  client_wave_buffer(client_voice(0, 1, 48000), 0, 0, 0, 1000);
  CHECK(request_update(10, false) == 0 && vi_simple(g_session, 5, NULL, 0) == 0);
  tick();
  CHECK(heard(101, 0) == 100);
  CHECK(set_volume(device, 1, k_names[1], 0.5f) == 0);
  tick();
  CHECK(heard(1, 0) == 120);
}

static void test_two_and_unload(void) {
  restart();
  open_default();
  client_wave_buffer(client_voice(0, 1, 48000), 0, 0, 0, 1000);
  CHECK(request_update(10, false) == 0 && vi_simple(g_session, 5, NULL, 0) == 0);
  const uint32_t first = g_ready;
  open_default();
  client_reset();
  client_wave_buffer(client_voice(0, 1, 48000), 0, 0, 0, 1000);
  CHECK(request_update(10, false) == 0 && vi_simple(g_session, 5, NULL, 0) == 0);
  tick();
  CHECK(heard(100, 0) == 2 * 99 && signaled(first) && signaled(g_ready));

  emulator_unload_program(&emu);
  CHECK(audio_output_next_deadline(emu.audio_output, 0) == SCHEDULER_NO_DEADLINE);
  restart();
  open_default();
  CHECK(get_word(g_session, 3) == 1);
  CHECK(vi_simple(g_session, 5, NULL, 0) == 0);
  tick();
  CHECK(heard(100, 0) == 0); /* nothing of the program before */
}

int main(void) {
  CHECK_OK(emulator_create(&emu));
  load_program();
  test_open();
  test_playback();
  test_pointers();
  test_settings();
  test_devices();
  test_two_and_unload();
  emulator_destroy(&emu);
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
