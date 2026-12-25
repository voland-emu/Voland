/**
 * Tests for core/gpu/framebuffer.{h,c} (docs/DESIGN.md §6 "Frame handoff"):
 * the region's byte layout as bindings/framebuffer.ts reads it, slot
 * alternation, backpressure, the newest-frame rule, counter wraparound,
 * rejected frames, and a producer thread against a consumer.
 */
#define CHECK_NAME "framebuffer_test"
#include "check.h"

#include <stdatomic.h>
#include <string.h>

#include "common/layout.h"
#include "gpu/framebuffer.h"

#if !defined(_WIN32)
#include <pthread.h>
#include <sched.h>
#endif

static const Framebuffer_Info INFO = {
    .width = 1280, .height = 720, .format = FRAMEBUFFER_FORMAT_RGBA8, .guest_va = 0x7100001000u};

static uint8_t *region(void) { return (uint8_t *)(uintptr_t)layout_get()->framebuffer_slot_base; }

static uint32_t word_at(uint32_t offset) {
  uint32_t word;
  memcpy(&word, region() + offset, sizeof word);
  return word;
}

static void set_counters(uint32_t value) {
  memcpy(region(), &value, sizeof value);
  memcpy(region() + 4, &value, sizeof value);
}

static void publish_byte(uint8_t byte) {
  uint8_t *pixels = framebuffer_begin();
  CHECK(pixels != NULL);
  pixels[0] = byte;
  CHECK_OK(framebuffer_publish(&INFO));
}

/* Offsets are literals on purpose: they restate the wire format. */
static void test_wire_layout(void) {
  CHECK(word_at(0) == 0 && word_at(4) == 0);
  uint8_t *first = framebuffer_begin();
  CHECK(first == region() + 128);
  CHECK(framebuffer_begin() == first); /* not advanced until published */
  CHECK_OK(framebuffer_publish(&INFO));
  CHECK(word_at(0) == 1 && word_at(4) == 0);
  CHECK(word_at(8) == 1280 && word_at(12) == 720 && word_at(16) == 1);
  uint64_t guest_va;
  memcpy(&guest_va, region() + 24, sizeof guest_va);
  CHECK(guest_va == 0x7100001000u);

  Framebuffer_Info small = INFO;
  small.width = 640;
  CHECK(framebuffer_begin() == region() + 128 + 1920 * 1080 * 4);
  CHECK_OK(framebuffer_publish(&small));
  CHECK(word_at(0) == 2 && word_at(32) == 640 && word_at(8) == 1280);
}

static void test_backpressure_and_newest(void) {
  Framebuffer_Info info;
  const uint8_t *pixels = NULL;
  uint32_t ticket = 0;
  set_counters(0);
  CHECK(!framebuffer_acquire(&info, &pixels, &ticket));

  publish_byte(0xA1);
  publish_byte(0xA2);
  CHECK(framebuffer_begin() == NULL);
  CHECK_CODE(framebuffer_publish(&INFO), RESULT_INVALID_ARGUMENT);
  CHECK(word_at(0) == 2);

  /* The newest frame, and consuming it frees both slots. */
  CHECK(framebuffer_acquire(&info, &pixels, &ticket));
  CHECK(ticket == 2 && pixels[0] == 0xA2 && info.width == 1280);
  CHECK(framebuffer_begin() == NULL); /* still being read */
  framebuffer_consume(ticket);
  CHECK(!framebuffer_acquire(&info, &pixels, &ticket));
  publish_byte(0xA3);

  /* A frame published while the consumer reads goes to the other slot. */
  CHECK(framebuffer_acquire(&info, &pixels, &ticket));
  const uint8_t *reading = pixels;
  publish_byte(0xA4);
  CHECK(reading[0] == 0xA3);
  CHECK(framebuffer_begin() == NULL);
  framebuffer_consume(ticket);
  CHECK(framebuffer_begin() == reading);
  CHECK(framebuffer_acquire(&info, &pixels, &ticket) && pixels[0] == 0xA4);
  framebuffer_consume(ticket);
}

static void test_wraparound(void) {
  Framebuffer_Info info;
  const uint8_t *pixels = NULL;
  uint32_t ticket = 0;
  set_counters(UINT32_MAX - 1u);
  for (uint8_t i = 0; i < 4; i++) {
    publish_byte(i);
    CHECK(framebuffer_acquire(&info, &pixels, &ticket));
    CHECK(pixels[0] == i);
    framebuffer_consume(ticket);
  }
  CHECK(word_at(0) == 2 && word_at(4) == 2);
  CHECK(framebuffer_published_count() == 2);
  set_counters(UINT32_MAX);
  publish_byte(1); /* publish wraps to 0 */
  publish_byte(2);
  CHECK(framebuffer_begin() == NULL);
  CHECK(framebuffer_acquire(&info, &pixels, &ticket) && ticket == 1 && pixels[0] == 2);
  framebuffer_consume(ticket);
}

static void test_publish_test_frame(void) {
  set_counters(0);
  CHECK(framebuffer_published_count() == 0);
  CHECK_OK(framebuffer_publish_test_frame());
  CHECK(framebuffer_published_count() == 1);
  Framebuffer_Info info;
  const uint8_t *pixels = NULL;
  uint32_t ticket = 0;
  CHECK(framebuffer_acquire(&info, &pixels, &ticket));
  CHECK(info.width == FRAMEBUFFER_TEST_FRAME_WIDTH && info.height == FRAMEBUFFER_TEST_FRAME_HEIGHT);
  CHECK_OK(framebuffer_publish_test_frame());
  CHECK(!error_is_ok(framebuffer_publish_test_frame())); /* both slots taken */
  CHECK(framebuffer_published_count() == 2);
}

static void check_rejected(Framebuffer_Info info) {
  const uint32_t before = word_at(0);
  CHECK_CODE(framebuffer_publish(&info), RESULT_INVALID_ARGUMENT);
  CHECK(word_at(0) == before);
}

static void test_rejects(void) {
  set_counters(0);
  CHECK_CODE(framebuffer_publish(NULL), RESULT_INVALID_ARGUMENT);
  Framebuffer_Info bad = INFO;
  bad.width = 0;
  check_rejected(bad);
  bad.width = 1921;
  check_rejected(bad);
  bad = INFO;
  bad.height = 0;
  check_rejected(bad);
  bad.height = 1081;
  check_rejected(bad);
  bad = INFO;
  bad.format = FRAMEBUFFER_FORMAT_NONE;
  check_rejected(bad);
  bad.format = 2;
  check_rejected(bad);
  Framebuffer_Info largest = INFO;
  largest.width = 1920;
  largest.height = 1080;
  CHECK_OK(framebuffer_publish(&largest));
}

#if !defined(_WIN32)
/* The consumer must never see a frame whose first and last words differ. */
#define STRESS_FRAMES 20000u
#define STRESS_WORDS 256u

static void *producer(void *arg) {
  (void)arg;
  for (uint32_t frame = 1; frame <= STRESS_FRAMES; frame++) {
    uint8_t *pixels;
    while ((pixels = framebuffer_begin()) == NULL) sched_yield();
    for (uint32_t i = 0; i < STRESS_WORDS; i++) memcpy(pixels + 4 * i, &frame, sizeof frame);
    Framebuffer_Info info = INFO;
    info.guest_va = frame;
    CHECK_OK(framebuffer_publish(&info));
  }
  return NULL;
}

static void test_concurrent(void) {
  set_counters(0);
  pthread_t thread;
  CHECK(pthread_create(&thread, NULL, producer, NULL) == 0);
  uint32_t last = 0;
  while (last != STRESS_FRAMES) {
    Framebuffer_Info info;
    const uint8_t *pixels = NULL;
    uint32_t ticket = 0;
    if (!framebuffer_acquire(&info, &pixels, &ticket)) {
      sched_yield();
      continue;
    }
    for (uint32_t i = 0; i < STRESS_WORDS; i++) {
      uint32_t word;
      memcpy(&word, pixels + 4 * i, sizeof word);
      CHECK(word == ticket);
    }
    CHECK(info.guest_va == ticket);
    CHECK(ticket > last);
    last = ticket;
    framebuffer_consume(ticket);
  }
  CHECK(pthread_join(thread, NULL) == 0);
}
#endif

int main(void) {
  Framebuffer_Info info;
  const uint8_t *pixels = NULL;
  uint32_t ticket = 0;
  CHECK(framebuffer_begin() == NULL);
  CHECK_CODE(framebuffer_publish(&INFO), RESULT_INVALID_ARGUMENT);
  CHECK(!framebuffer_acquire(&info, &pixels, &ticket));
  framebuffer_consume(0);
  CHECK(framebuffer_published_count() == 0);
  CHECK_CODE(framebuffer_publish_test_frame(), RESULT_INVALID_ARGUMENT);

  CHECK_OK(layout_create());
  test_wire_layout();
  test_backpressure_and_newest();
  test_wraparound();
  test_publish_test_frame();
  test_rejects();
#if !defined(_WIN32)
  test_concurrent();
#endif
  /* A new layout starts with no frame pending, whatever the memory held. */
  layout_destroy();
  CHECK_OK(layout_create());
  CHECK(word_at(0) == 0 && word_at(4) == 0);
  layout_destroy();
  printf("[framebuffer_test] ok\n");
  return 0;
}
