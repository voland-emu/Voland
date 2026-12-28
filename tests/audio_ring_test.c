/**
 * Tests for core/audio/audio_ring.{h,c} (docs/DESIGN.md §14): the region's
 * bytes as bindings/audio_ring.ts reads them, order across the wrap of the
 * ring and of the 32-bit indices, a full ring, an index that makes no sense,
 * and a producer thread against a consumer.
 */
#define CHECK_NAME "audio_ring_test"
#include "check.h"

#include <string.h>

#include "audio/audio_ring.h"

#if !defined(_WIN32)
#include <pthread.h>
#include <sched.h>
#endif

#define CAPACITY 4096u

static uint8_t *region(void) { return (uint8_t *)(uintptr_t)layout_get()->audio_ring_base; }

static uint32_t word_at(uint32_t offset) {
  uint32_t word;
  memcpy(&word, region() + offset, sizeof word);
  return word;
}
static void set_word(uint32_t offset, uint32_t value) {
  memcpy(region() + offset, &value, sizeof value);
}
static float sample_at(uint32_t slot, uint32_t channel) {
  float sample;
  memcpy(&sample, region() + 64 + slot * 8 + channel * 4, sizeof sample);
  return sample;
}

static void clear(uint32_t index) {
  memset(region(), 0, 64);
  set_word(0, index);
  set_word(4, index);
}

/* Frame n is (n, -n), counted from `first`. */
static uint32_t write_frames(uint32_t first, uint32_t count) {
  static float samples[2 * (CAPACITY + 100)];
  CHECK(count <= CAPACITY + 100);
  for (uint32_t i = 0; i < count; i++) {
    samples[2 * i] = (float)(first + i);
    samples[2 * i + 1] = -(float)(first + i);
  }
  return audio_ring_write(samples, count);
}

static void expect_frames(uint32_t first, uint32_t count) {
  static float samples[2 * CAPACITY];
  CHECK(audio_ring_read(samples, count) == count);
  for (uint32_t i = 0; i < count; i++) {
    CHECK(samples[2 * i] == (float)(first + i) && samples[2 * i + 1] == -(float)(first + i));
  }
}

static void test_no_layout(void) {
  float samples[2] = {1, 1};
  CHECK(audio_ring_write(samples, 1) == 0 && audio_ring_read(samples, 1) == 0);
  audio_ring_set_active(true);
  const Audio_Ring_Status status = audio_ring_status();
  CHECK(status.fill_frames == 0 && !status.active);
}

/* Offsets are literals on purpose: they restate the wire format. */
static void test_wire_layout(void) {
  for (uint32_t i = 0; i < 64; i += 4) CHECK(word_at(i) == 0);
  CHECK(write_frames(1, 2) == 2);
  CHECK(word_at(0) == 2 && word_at(4) == 0);
  CHECK(sample_at(0, 0) == 1 && sample_at(0, 1) == -1 && sample_at(1, 0) == 2);
  audio_ring_set_active(true);
  CHECK(word_at(8) == 1 && audio_ring_status().active);
  audio_ring_set_active(false);
  CHECK(word_at(8) == 0);
  expect_frames(1, 1);
  CHECK(word_at(4) == 1 && audio_ring_status().fill_frames == 1);
  set_word(16, 7);
  CHECK(audio_ring_status().underruns == 7);
}

static void test_wraps(uint32_t start) {
  clear(start);
  uint32_t written = 0, read = 0;
  for (uint32_t round = 0; round < 40; round++) {
    CHECK(write_frames(written, 1000) == 1000);
    written += 1000;
    if (round < 3) continue;
    expect_frames(read, 1000);
    read += 1000;
    CHECK(audio_ring_status().fill_frames == 3000);
  }
  CHECK(word_at(0) == start + written && word_at(12) == 0);
}

static void test_full(void) {
  clear(UINT32_MAX - 10);
  CHECK(write_frames(0, CAPACITY - 1) == CAPACITY - 1);
  CHECK(write_frames(CAPACITY - 1, 5) == 1); /* the new frames are lost */
  CHECK(write_frames(0, 3) == 0);
  CHECK(word_at(12) == 7 && audio_ring_status().dropped_frames == 7);
  CHECK(audio_ring_status().fill_frames == CAPACITY);
  expect_frames(0, CAPACITY);
  float none[2];
  CHECK(audio_ring_read(none, 1) == 0);
  CHECK(write_frames(0, CAPACITY + 100) == CAPACITY);
  CHECK(word_at(12) == 107);
}

static void test_bad_index(void) {
  static const uint32_t k_bad[] = {1, 0x7FFFFFFF, 0x80000000, UINT32_MAX};
  uint8_t before[64], after[64];
  uint8_t *end = region() + 64 + CAPACITY * 8;
  memcpy(before, end, sizeof before);
  for (size_t i = 0; i < sizeof k_bad / sizeof k_bad[0]; i++) {
    clear(0);
    set_word(4, k_bad[i]); /* ahead of the write index */
    const uint32_t fill = 0u - k_bad[i];
    const uint32_t room = fill < CAPACITY ? CAPACITY - fill : 0;
    CHECK(write_frames(0, CAPACITY) == room);
    CHECK(audio_ring_status().fill_frames <= CAPACITY);
  }
  memcpy(after, end, sizeof after);
  CHECK(memcmp(before, after, sizeof before) == 0);
}

#if !defined(_WIN32)
#define STRESS_FRAMES 2000000u /* below 2^24: exact as float */

static void *producer(void *arg) {
  (void)arg;
  uint32_t next = 0;
  while (next < STRESS_FRAMES) {
    const uint32_t left = STRESS_FRAMES - next;
    const uint32_t written = write_frames(next, left < 240 ? left : 240);
    if (written == 0) sched_yield();
    next += written;
  }
  return NULL;
}

static void test_concurrent(void) {
  clear(UINT32_MAX - 5000);
  pthread_t thread;
  CHECK(pthread_create(&thread, NULL, producer, NULL) == 0);
  uint32_t next = 0;
  while (next < STRESS_FRAMES) {
    float samples[2 * 128];
    const uint32_t count = audio_ring_read(samples, 128);
    if (count == 0) sched_yield();
    for (uint32_t i = 0; i < count; i++, next++) {
      CHECK(samples[2 * i] == (float)next && samples[2 * i + 1] == -(float)next);
    }
  }
  CHECK(pthread_join(thread, NULL) == 0);
}
#endif

int main(void) {
  test_no_layout();
  CHECK_OK(layout_create());
  test_wire_layout();
  test_wraps(0);
  test_wraps(UINT32_MAX - 20000);
  test_full();
  test_bad_index();
#if !defined(_WIN32)
  test_concurrent();
#endif
  layout_destroy();
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
