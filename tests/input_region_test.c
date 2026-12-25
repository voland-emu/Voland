/**
 * Seqlock and input/output region tests (§18). Wire offsets are asserted
 * against the DESIGN.md diagram, round trips cover every slot, torn reads
 * are forced by hand, and a native two-thread stress proves a reader never
 * accepts a mixed snapshot.
 */
#define CHECK_NAME "input_region_test"
#include "check.h"

#include <stddef.h>
#include <string.h>

#if !defined(_WIN32)
#include <pthread.h>
#define HAVE_PTHREADS 1
#endif

#include "common/layout.h"
#include "common/seqlock.h"
#include "hle/services/hid/input_region.h"

static void test_regions_start_zeroed(void) {
  /* Fresh layout: every sequence word even (zero), so the first read works. */
  Input_Pad pad;
  Input_Touch touch;
  Output_Pad out;
  bool ok = false;
  CHECK_OK(input_read_pad(0, &pad, &ok));
  CHECK(ok && pad.buttons == 0 && pad.flags == 0);
  CHECK_OK(input_read_touch(&touch, &ok));
  CHECK(ok && touch.count == 0);
  CHECK_OK(output_read_pad(INPUT_SLOT_COUNT - 1, &out, &ok));
  CHECK(ok && out.leds == 0);
}

static void test_wire_offsets(void) {
  CHECK(INPUT_SLOT_BYTES == 64u);
  CHECK(INPUT_PAD_BUTTONS_OFFSET == 4u && INPUT_PAD_AXES_OFFSET == 8u);
  CHECK(INPUT_PAD_FLAGS_OFFSET == 24u && INPUT_PAD_MOTION_SAMPLE_OFFSET == 28u);
  CHECK(INPUT_PAD_ACCEL_OFFSET == 32u && INPUT_PAD_GYRO_OFFSET == 44u);
  CHECK(INPUT_TOUCH_COUNT_OFFSET == 4u && INPUT_TOUCH_POINTS_OFFSET == 8u);
  CHECK(INPUT_TOUCH_BYTES == 128u);
  CHECK(OUTPUT_SLOT_BYTES == 32u);
  CHECK(OUTPUT_LOW_BAND_OFFSET == 4u && OUTPUT_HIGH_BAND_OFFSET == 12u && OUTPUT_LEDS_OFFSET == 20u);
  CHECK(LAYOUT_INPUT_REGION_SIZE == 8u * 64u + 128u);
  CHECK(LAYOUT_OUTPUT_REGION_SIZE == 8u * 32u);
}

static Input_Pad make_pad(uint32_t slot) {
  Input_Pad pad;
  memset(&pad, 0, sizeof pad);
  pad.buttons = 0xA5000000u | slot;
  for (uint32_t i = 0; i < INPUT_AXIS_COUNT; i++) pad.axes[i] = (int16_t)(-1000 * (int)slot + (int)i);
  pad.flags = INPUT_FLAG_CONNECTED | (slot << 8);
  pad.motion_sample = 100u + slot;
  for (uint32_t i = 0; i < 3; i++) {
    pad.accel[i] = 0.5f * (float)(slot + 1u) + (float)i;
    pad.gyro[i] = -0.25f * (float)(slot + 1u) - (float)i;
  }
  return pad;
}

static void test_pad_round_trip_every_slot(void) {
  for (uint32_t slot = 0; slot < INPUT_SLOT_COUNT; slot++) {
    const Input_Pad in = make_pad(slot);
    CHECK_OK(input_write_pad(slot, &in));
  }
  for (uint32_t slot = 0; slot < INPUT_SLOT_COUNT; slot++) {
    const Input_Pad want = make_pad(slot);
    Input_Pad got;
    bool ok = false;
    CHECK_OK(input_read_pad(slot, &got, &ok));
    CHECK(ok);
    CHECK(got.buttons == want.buttons && got.flags == want.flags);
    CHECK(got.motion_sample == want.motion_sample);
    CHECK(memcmp(got.axes, want.axes, sizeof want.axes) == 0);
    CHECK(memcmp(got.accel, want.accel, sizeof want.accel) == 0);
    CHECK(memcmp(got.gyro, want.gyro, sizeof want.gyro) == 0);
  }
}

static void test_pad_bytes_on_the_wire(void) {
  Input_Pad in = make_pad(3);
  in.buttons = 0x11223344u;
  CHECK_OK(input_write_pad(3, &in));
  const uint8_t* slot = (const uint8_t*)(uintptr_t)(layout_get()->input_region_base + 3u * 64u);
  uint32_t buttons;
  memcpy(&buttons, slot + 4, 4);
  CHECK(buttons == 0x11223344u);
  int16_t axis0;
  memcpy(&axis0, slot + 8, 2);
  CHECK(axis0 == in.axes[0]);
  float accel0;
  memcpy(&accel0, slot + 32, 4);
  CHECK(accel0 == in.accel[0]);
}

static void test_sequence_parity(void) {
  const Input_Pad in = make_pad(0);
  const Seqlock_Word* seq = (const Seqlock_Word*)(uintptr_t)layout_get()->input_region_base;
  const uint32_t before = atomic_load(seq);
  CHECK((before & 1u) == 0u);
  CHECK_OK(input_write_pad(0, &in));
  CHECK(atomic_load(seq) == before + 2u);
}

static void test_torn_read_rejected(void) {
  const Input_Pad in = make_pad(1);
  CHECK_OK(input_write_pad(1, &in));
  Seqlock_Word* seq = (Seqlock_Word*)(uintptr_t)(layout_get()->input_region_base + 64u);
  seqlock_write_begin(seq); /* writer stuck mid-update: sequence is odd */

  Input_Pad out;
  memset(&out, 0x5A, sizeof out);
  const Input_Pad sentinel = out;
  bool ok = true;
  CHECK_OK(input_read_pad(1, &out, &ok));
  CHECK(!ok);
  CHECK(memcmp(&out, &sentinel, sizeof out) == 0);

  seqlock_write_end(seq);
  CHECK_OK(input_read_pad(1, &out, &ok));
  CHECK(ok && out.buttons == in.buttons);
}

static void test_touch_round_trip_and_clamp(void) {
  Input_Touch in;
  memset(&in, 0, sizeof in);
  in.count = INPUT_TOUCH_MAX_POINTS;
  for (uint32_t i = 0; i < in.count; i++) {
    in.points[i] = (Input_TouchPoint){.id = 7u + i, .x = 10.5f * (float)i, .y = 720.0f - (float)i};
  }
  CHECK_OK(input_write_touch(&in));
  Input_Touch got;
  bool ok = false;
  CHECK_OK(input_read_touch(&got, &ok));
  CHECK(ok && got.count == in.count);
  CHECK(memcmp(got.points, in.points, sizeof in.points) == 0);

  Input_Touch bad = in;
  bad.count = INPUT_TOUCH_MAX_POINTS + 1u;
  CHECK_CODE(input_write_touch(&bad), RESULT_INVALID_ARGUMENT);

  /* A hostile writer scribbles an oversized count straight into the region. */
  uint8_t* block = (uint8_t*)(uintptr_t)(layout_get()->input_region_base + 8u * 64u);
  Seqlock_Word* seq = (Seqlock_Word*)block;
  seqlock_write_begin(seq);
  const uint32_t huge = 0xFFFFFFFFu;
  memcpy(block + INPUT_TOUCH_COUNT_OFFSET, &huge, 4);
  seqlock_write_end(seq);
  CHECK_OK(input_read_touch(&got, &ok));
  CHECK(ok && got.count == INPUT_TOUCH_MAX_POINTS);
}

static void test_output_round_trip(void) {
  for (uint32_t slot = 0; slot < INPUT_SLOT_COUNT; slot++) {
    const Output_Pad in = {.low = {0.1f * (float)slot, 160.0f},
                           .high = {0.2f * (float)slot, 320.0f},
                           .leds = 1u << slot};
    CHECK_OK(output_write_pad(slot, &in));
  }
  for (uint32_t slot = 0; slot < INPUT_SLOT_COUNT; slot++) {
    Output_Pad got;
    bool ok = false;
    CHECK_OK(output_read_pad(slot, &got, &ok));
    CHECK(ok && got.leds == (1u << slot));
    CHECK(got.low.amplitude == 0.1f * (float)slot && got.high.frequency_hz == 320.0f);
  }
}

/* The same literals as in platform/web/tests/unit/input_region.test.ts. */
static void test_button_axis_and_style_values(void) {
  static const uint32_t k_buttons[16] = {
      INPUT_BUTTON_A,    INPUT_BUTTON_B,     INPUT_BUTTON_X,    INPUT_BUTTON_Y,
      INPUT_BUTTON_STICK_L, INPUT_BUTTON_STICK_R, INPUT_BUTTON_L, INPUT_BUTTON_R,
      INPUT_BUTTON_ZL,   INPUT_BUTTON_ZR,    INPUT_BUTTON_PLUS, INPUT_BUTTON_MINUS,
      INPUT_BUTTON_LEFT, INPUT_BUTTON_UP,    INPUT_BUTTON_RIGHT, INPUT_BUTTON_DOWN,
  };
  for (uint32_t bit = 0; bit < 16; bit++) CHECK(k_buttons[bit] == 1u << bit);
  CHECK(INPUT_AXIS_LEFT_X == 0 && INPUT_AXIS_LEFT_Y == 1);
  CHECK(INPUT_AXIS_RIGHT_X == 2 && INPUT_AXIS_RIGHT_Y == 3);
  CHECK(INPUT_STYLE_AUTO == 0 && INPUT_STYLE_PRO == 1 && INPUT_STYLE_HANDHELD == 2);
  CHECK(INPUT_STYLE_JOY_DUAL == 3 && INPUT_STYLE_JOY_LEFT == 4 && INPUT_STYLE_JOY_RIGHT == 5);
  CHECK((INPUT_FLAG_CONNECTED | (uint32_t)INPUT_STYLE_JOY_RIGHT << INPUT_FLAG_STYLE_SHIFT) == 0xBu);
  CHECK(INPUT_FLAG_STYLE_MASK == 0xEu && INPUT_FLAG_PROFILE_SHIFT == 8);
}

static void test_bounds_and_arguments(void) {
  Input_Pad pad = make_pad(0);
  bool ok;
  CHECK_CODE(input_write_pad(INPUT_SLOT_COUNT, &pad), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(input_read_pad(INPUT_SLOT_COUNT, &pad, &ok), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(input_read_pad(0, NULL, &ok), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(input_read_pad(0, &pad, NULL), RESULT_INVALID_ARGUMENT);
  Output_Pad out;
  CHECK_CODE(output_read_pad(INPUT_SLOT_COUNT, &out, &ok), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(output_write_pad(INPUT_SLOT_COUNT, &out), RESULT_INVALID_ARGUMENT);
}

static void test_slots_do_not_bleed(void) {
  Input_Pad a = make_pad(2), b = make_pad(4);
  CHECK_OK(input_write_pad(2, &a));
  CHECK_OK(input_write_pad(4, &b));
  a.buttons = 0xDEADBEEFu;
  CHECK_OK(input_write_pad(2, &a));
  Input_Pad got;
  bool ok;
  CHECK_OK(input_read_pad(4, &got, &ok));
  CHECK(ok && got.buttons == b.buttons);
}

#if defined(HAVE_PTHREADS)
#define STRESS_ITERATIONS 1000000u

static volatile int g_writer_done;

static void* stress_writer(void* arg) {
  (void)arg;
  Input_Pad pad;
  memset(&pad, 0, sizeof pad);
  for (uint32_t n = 1; n <= STRESS_ITERATIONS; n++) {
    /* Every field is derived from n: a mixed snapshot cannot agree. */
    pad.buttons = n;
    pad.flags = n;
    pad.motion_sample = n;
    for (uint32_t i = 0; i < INPUT_AXIS_COUNT; i++) pad.axes[i] = (int16_t)(n & 0x7FFF);
    for (uint32_t i = 0; i < 3; i++) pad.accel[i] = pad.gyro[i] = (float)(n & 0xFFFFu);
    if (input_write_pad(0, &pad).code != RESULT_OK) exit(2);
  }
  g_writer_done = 1;
  return NULL;
}

static void test_concurrent_stress(void) {
  /* Slot 0 still holds an earlier test's pad; seed it self-consistent so
   * reads before the writer's first update satisfy the n-derived invariant. */
  const Input_Pad zero = {0};
  CHECK_OK(input_write_pad(0, &zero));
  pthread_t writer;
  CHECK(pthread_create(&writer, NULL, stress_writer, NULL) == 0);
  uint32_t accepted = 0, last = 0;
  while (!g_writer_done) {
    Input_Pad got;
    bool ok;
    CHECK_OK(input_read_pad(0, &got, &ok));
    if (!ok) continue;
    accepted++;
    CHECK(got.flags == got.buttons && got.motion_sample == got.buttons);
    for (uint32_t i = 0; i < INPUT_AXIS_COUNT; i++) CHECK(got.axes[i] == (int16_t)(got.buttons & 0x7FFF));
    for (uint32_t i = 0; i < 3; i++) {
      CHECK(got.accel[i] == (float)(got.buttons & 0xFFFFu) && got.gyro[i] == got.accel[i]);
    }
    CHECK(got.buttons >= last); /* snapshots never go backwards */
    last = got.buttons;
  }
  CHECK(pthread_join(writer, NULL) == 0);
  CHECK(accepted > 0);
}
#endif

int main(void) {
  CHECK_OK(layout_create());
  test_regions_start_zeroed();
  test_wire_offsets();
  test_pad_round_trip_every_slot();
  test_pad_bytes_on_the_wire();
  test_sequence_parity();
  test_torn_read_rejected();
  test_touch_round_trip_and_clamp();
  test_output_round_trip();
  test_button_axis_and_style_values();
  test_bounds_and_arguments();
  test_slots_do_not_bleed();
#if defined(HAVE_PTHREADS)
  test_concurrent_stress();
#endif
  layout_destroy();
  CHECK_CODE(input_write_pad(0, &(Input_Pad){0}), RESULT_INVALID_ARGUMENT); /* no live layout */
  printf("[input_region_test] OK\n");
  return 0;
}
