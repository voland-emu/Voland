/**
 * Framebuffer slot tests (§6 "Frame handoff"): the publish/consume
 * protocol, its wire offsets (platform/web/bindings/frame_slots.ts reads
 * the same bytes), counter wraparound, and a two-thread stress proving the
 * consumer never sees a frame the producer is writing.
 */
#define CHECK_NAME "frame_slots_test"
#include "check.h"

#include <string.h>

#if !defined(_WIN32)
#include <pthread.h>
#include <sched.h>
#define HAVE_PTHREADS 1
#endif

#include "common/layout.h"
#include "gpu/frame_slots.h"

#define TEST_WIDTH 4u
#define TEST_HEIGHT 3u
#define TEST_BYTES (TEST_WIDTH * TEST_HEIGHT * FRAME_SLOT_BYTES_PER_PIXEL)

static const Frame_Info g_info = {TEST_WIDTH, TEST_HEIGHT, FRAME_FORMAT_RGBA8};

static uint8_t* region(void) { return (uint8_t*)(uintptr_t)layout_get()->framebuffer_slot_base; }

static uint32_t word(uint32_t offset) {
  uint32_t value;
  memcpy(&value, region() + offset, sizeof value);
  return value;
}

static void set_counters(uint32_t value) {
  memcpy(region() + FRAME_SLOTS_PUBLISH_OFFSET, &value, sizeof value);
  memcpy(region() + FRAME_SLOTS_CONSUME_OFFSET, &value, sizeof value);
}

static void check_counters(uint32_t publish, uint32_t consume) {
  CHECK(word(FRAME_SLOTS_PUBLISH_OFFSET) == publish);
  CHECK(word(FRAME_SLOTS_CONSUME_OFFSET) == consume);
}

static uint8_t* begin(void) {
  uint8_t* pixels = NULL;
  CHECK_OK(frame_slots_begin(&pixels));
  return pixels;
}

/* Publishes a TEST_WIDTH x TEST_HEIGHT frame of `fill`; returns its slot. */
static uint8_t* publish(uint8_t fill) {
  uint8_t* pixels = begin();
  CHECK(pixels != NULL);
  memset(pixels, fill, TEST_BYTES);
  CHECK_OK(frame_slots_publish(&g_info));
  return pixels;
}

static Frame_View acquire(void) {
  Frame_View view;
  bool available = false;
  CHECK_OK(frame_slots_acquire_newest(&view, &available));
  CHECK(available);
  return view;
}

static void check_none_available(void) {
  Frame_View view;
  bool available = true;
  CHECK_OK(frame_slots_acquire_newest(&view, &available));
  CHECK(!available);
}

static void test_fresh_layout(void) {
  for (uint32_t offset = 0; offset < FRAME_SLOTS_PIXELS_OFFSET; offset++) CHECK(region()[offset] == 0);
  check_none_available();
  CHECK_CODE(frame_slots_release(0), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(frame_slots_release(1), RESULT_INVALID_ARGUMENT);
}

static void test_recreated_layout(void) {
  publish(1);
  layout_destroy();
  CHECK_OK(layout_create());
  test_fresh_layout();
}

static void test_round_trip(void) {
  set_counters(0);
  uint8_t* slots[FRAME_SLOT_COUNT];
  for (uint32_t frame = 0; frame < 4u; frame++) {
    uint8_t* pixels = begin();
    CHECK(pixels != NULL);
    for (uint32_t i = 0; i < TEST_BYTES; i++) pixels[i] = (uint8_t)(frame * 64u + i);
    const Frame_Info info = {TEST_WIDTH, TEST_HEIGHT, FRAME_FORMAT_RGBA8};
    CHECK_OK(frame_slots_publish(&info));

    const Frame_View view = acquire();
    CHECK(view.info.width == TEST_WIDTH && view.info.height == TEST_HEIGHT);
    CHECK(view.info.format == FRAME_FORMAT_RGBA8);
    CHECK(view.sequence == frame + 1u);
    CHECK(view.pixels == pixels);
    for (uint32_t i = 0; i < TEST_BYTES; i++) CHECK(view.pixels[i] == (uint8_t)(frame * 64u + i));

    if (frame < FRAME_SLOT_COUNT) slots[frame] = pixels;
    CHECK(pixels == slots[frame % FRAME_SLOT_COUNT]);
    CHECK_OK(frame_slots_release(view.sequence));
    check_none_available();
  }
  CHECK(slots[0] != slots[1]);
}

static void test_largest_frame_stays_in_its_slot(void) {
  set_counters(0);
  const Frame_Info largest = {FRAME_SLOT_MAX_WIDTH, FRAME_SLOT_MAX_HEIGHT, FRAME_FORMAT_RGBA8};
  for (uint32_t frame = 0; frame < FRAME_SLOT_COUNT; frame++) {
    uint8_t* pixels = begin();
    CHECK(pixels != NULL);
    memset(pixels, (int)(frame + 1u), (size_t)LAYOUT_FRAMEBUFFER_SLOT_BYTES);
    CHECK_OK(frame_slots_publish(&largest));
  }
  check_counters(2, 0);
  const uint8_t* first = region() + FRAME_SLOTS_PIXELS_OFFSET;
  const uint8_t* second = first + LAYOUT_FRAMEBUFFER_SLOT_BYTES;
  CHECK(first[0] == 1 && first[LAYOUT_FRAMEBUFFER_SLOT_BYTES - 1u] == 1);
  CHECK(second[0] == 2 && second[LAYOUT_FRAMEBUFFER_SLOT_BYTES - 1u] == 2);
}

/* `start` is the counters' value beforehand; near 2^32 they wrap. */
static void check_backpressure_and_newest_wins(uint32_t start) {
  set_counters(start);
  uint8_t* oldest = publish(1);
  uint8_t* newest = publish(2);
  CHECK(oldest != newest);
  CHECK(begin() == NULL);
  CHECK_CODE(frame_slots_publish(&g_info), RESULT_INVALID_ARGUMENT);
  check_counters(start + 2u, start);

  const Frame_View view = acquire();
  CHECK(view.pixels == newest && view.pixels[0] == 2);
  CHECK(view.sequence == start + 2u);
  CHECK(begin() == NULL); /* acquiring frees nothing */

  /* Not yet published, and already consumed. */
  CHECK_CODE(frame_slots_release(start + 3u), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(frame_slots_release(start), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(frame_slots_release(start - 1u), RESULT_INVALID_ARGUMENT);
  check_counters(start + 2u, start);

  CHECK_OK(frame_slots_release(view.sequence));
  check_counters(start + 2u, start + 2u);
  check_none_available();
  CHECK_CODE(frame_slots_release(view.sequence), RESULT_INVALID_ARGUMENT);

  /* Both slots are free again. */
  CHECK(publish(3) == oldest);
  CHECK(publish(4) == newest);
}

static void test_publish_while_a_frame_is_held(void) {
  set_counters(0);
  uint8_t* held = publish(1);
  const Frame_View view = acquire();
  uint8_t* next = publish(2);
  CHECK(next != held);
  CHECK(begin() == NULL); /* the only other slot is the held one */
  CHECK(view.pixels[0] == 1);

  /* Releasing the held frame keeps the newer one. */
  CHECK_OK(frame_slots_release(view.sequence));
  check_counters(2, 1);
  CHECK(begin() == held);
  CHECK(acquire().pixels == next);
}

static void test_abandoned_frame(void) {
  set_counters(0);
  uint8_t* pixels = begin();
  CHECK(pixels != NULL);
  CHECK(begin() == pixels);
  check_counters(0, 0);
  check_none_available();
}

static void test_wire_offsets(void) {
  set_counters(0);
  publish(0x11);
  const Frame_Info second = {5, 6, FRAME_FORMAT_RGBA8};
  uint8_t* pixels = begin();
  CHECK(pixels != NULL);
  pixels[0] = 0x22;
  CHECK_OK(frame_slots_publish(&second));

  /* Literal offsets on purpose: frame_slots.test.ts asserts the same ones. */
  CHECK(word(0) == 2 && word(4) == 0);
  CHECK(word(8) == TEST_WIDTH && word(12) == TEST_HEIGHT && word(16) == 1 && word(20) == 0);
  CHECK(word(24) == 5 && word(28) == 6 && word(32) == 1 && word(36) == 0);
  CHECK(region()[128] == 0x11);
  CHECK(region()[128u + 1920u * 1080u * 4u] == 0x22);
}

static void test_rejected_input(void) {
  set_counters(0);
  static const Frame_Info bad[] = {
      {0, TEST_HEIGHT, FRAME_FORMAT_RGBA8},
      {TEST_WIDTH, 0, FRAME_FORMAT_RGBA8},
      {FRAME_SLOT_MAX_WIDTH + 1u, TEST_HEIGHT, FRAME_FORMAT_RGBA8},
      {TEST_WIDTH, FRAME_SLOT_MAX_HEIGHT + 1u, FRAME_FORMAT_RGBA8},
      {TEST_WIDTH, TEST_HEIGHT, FRAME_FORMAT_INVALID},
      {TEST_WIDTH, TEST_HEIGHT, (Frame_Format)2},
  };
  for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
    CHECK_CODE(frame_slots_publish(&bad[i]), RESULT_INVALID_ARGUMENT);
  }
  Frame_View view;
  bool available;
  CHECK_CODE(frame_slots_begin(NULL), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(frame_slots_publish(NULL), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(frame_slots_acquire_newest(NULL, &available), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(frame_slots_acquire_newest(&view, NULL), RESULT_INVALID_ARGUMENT);
  check_counters(0, 0);
}

static void test_no_live_layout(void) {
  uint8_t* pixels;
  Frame_View view;
  bool available;
  CHECK_CODE(frame_slots_begin(&pixels), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(frame_slots_publish(&g_info), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(frame_slots_acquire_newest(&view, &available), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(frame_slots_release(1), RESULT_INVALID_ARGUMENT);
}

#if defined(HAVE_PTHREADS)
#define STRESS_FRAMES 20000u
#define STRESS_WIDTH 64u
#define STRESS_MAX_HEIGHT 16u

/* The height varies with the frame, so stale metadata shows up too. */
static uint32_t stress_height(uint32_t frame) { return 1u + frame % STRESS_MAX_HEIGHT; }

static void* stress_producer(void* arg) {
  (void)arg;
  for (uint32_t frame = 1; frame <= STRESS_FRAMES; frame++) {
    uint8_t* pixels = begin();
    while (!pixels) {
      sched_yield();
      pixels = begin();
    }
    const Frame_Info info = {STRESS_WIDTH, stress_height(frame), FRAME_FORMAT_RGBA8};
    for (uint32_t i = 0; i < info.width * info.height; i++) {
      memcpy(pixels + i * sizeof frame, &frame, sizeof frame);
    }
    CHECK_OK(frame_slots_publish(&info));
  }
  return NULL;
}

static void test_concurrent_stress(void) {
  set_counters(0);
  pthread_t producer;
  CHECK(pthread_create(&producer, NULL, stress_producer, NULL) == 0);
  uint32_t last = 0;
  while (last < STRESS_FRAMES) {
    Frame_View view;
    bool available;
    CHECK_OK(frame_slots_acquire_newest(&view, &available));
    if (!available) {
      sched_yield();
      continue;
    }
    CHECK(view.sequence > last);
    CHECK(view.info.width == STRESS_WIDTH && view.info.height == stress_height(view.sequence));
    for (uint32_t i = 0; i < view.info.width * view.info.height; i++) {
      uint32_t pixel;
      memcpy(&pixel, view.pixels + i * sizeof pixel, sizeof pixel);
      CHECK(pixel == view.sequence);
    }
    last = view.sequence;
    CHECK_OK(frame_slots_release(view.sequence));
  }
  CHECK(pthread_join(producer, NULL) == 0);
}
#endif

int main(void) {
  CHECK_OK(layout_create());
  test_fresh_layout();
  test_recreated_layout();
  test_round_trip();
  test_largest_frame_stays_in_its_slot();
  check_backpressure_and_newest_wins(0);
  check_backpressure_and_newest_wins(UINT32_MAX - 1u); /* publish wraps to 0 */
  check_backpressure_and_newest_wins(UINT32_MAX);
  test_publish_while_a_frame_is_held();
  test_abandoned_frame();
  test_wire_offsets();
  test_rejected_input();
#if defined(HAVE_PTHREADS)
  test_concurrent_stress();
#endif
  layout_destroy();
  test_no_live_layout();
  printf("[frame_slots_test] OK\n");
  return 0;
}
