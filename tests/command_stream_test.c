/**
 * core/gpu/command_stream unit test: the ring's layout, padding, limits,
 * index wraparound, refusal of a ring the consumer cannot trust, and a
 * producer thread. Offsets and sizes are literals: they are the format
 * (docs/GPU_COMMAND_STREAM.md).
 */
#define CHECK_NAME "command_stream_test"
#include "check.h"

#include "common/layout.h"
#include "gpu/command_stream.h"

#include <stddef.h>
#include <string.h>
#if !defined(_WIN32)
#include <pthread.h>
#include <sched.h>
#endif

#define CAPACITY 0x400000u

static uint32_t *word_at(uint32_t offset) {
  return (uint32_t *)(uintptr_t)(layout_get()->gpu_ring_base + offset);
}

static void set_indices(uint32_t value) {
  gpu_ring_reset();
  *word_at(0) = value;
  *word_at(4) = value;
}

/* A record of `bytes` with `value` in its last word. */
static bool push(uint32_t bytes, uint32_t value) {
  uint8_t *record = gpu_ring_reserve(GPU_COMMAND_SYNCPOINT, bytes);
  if (!record) return false;
  memcpy(record + bytes - 4u, &value, 4);
  gpu_ring_commit();
  return true;
}

static bool pop(uint32_t bytes, uint32_t value) {
  const Gpu_Command_Header *header = gpu_ring_peek();
  if (!header) return false;
  CHECK(header == gpu_ring_peek()); /* looking does not consume */
  CHECK(header->type == 1 && header->size == bytes);
  CHECK(memcmp((const uint8_t *)header + bytes - 4u, &value, 4) == 0);
  gpu_ring_consume();
  return true;
}

static void test_format(void) {
  CHECK(GPU_COMMAND_STREAM_VERSION == 5);
  CHECK(offsetof(Gpu_Command_Syncpoint, value) == 12);
  CHECK(offsetof(Gpu_Command_Semaphore, timestamp) == 16);
  CHECK(offsetof(Gpu_Command_Semaphore, with_timestamp) == 28);
  CHECK(offsetof(Gpu_Command_Write, rect) == 40);
  CHECK(offsetof(Gpu_Command_Copy, destination) == 40 &&
        offsetof(Gpu_Command_Copy, destination_rect) == 80);
  CHECK(offsetof(Gpu_Command_Clear_Color, format) == 40 &&
        offsetof(Gpu_Command_Clear_Color, height) == 76);
  CHECK(offsetof(Gpu_Command_Draw, format) == 40 && offsetof(Gpu_Command_Draw, color_mask) == 52 &&
        offsetof(Gpu_Command_Draw, viewport_scale) == 56 &&
        offsetof(Gpu_Command_Draw, scissor_x) == 80 && offsetof(Gpu_Command_Draw, topology) == 100 &&
        offsetof(Gpu_Command_Draw, first) == 116 && offsetof(Gpu_Command_Draw, indices) == 140 &&
        offsetof(Gpu_Command_Draw, programs) == 152 &&
        offsetof(Gpu_Command_Draw, constant_count) == 176 && offsetof(Gpu_Command_Draw, depth) == 192 &&
        offsetof(Gpu_Draw_Depth, format) == 32 && offsetof(Gpu_Command_Draw, blend) == 240 &&
        offsetof(Gpu_Draw_Blend, alpha) == 12 && offsetof(Gpu_Draw_Blend, constant) == 24 &&
        offsetof(Gpu_Command_Draw, textures) == 280 && sizeof(Gpu_Command_Draw) == 320);
  CHECK(offsetof(Gpu_Command_Map, gpu_va) == 8 && offsetof(Gpu_Command_Map, space) == 24 &&
        offsetof(Gpu_Command_Map, range_count) == 28 && sizeof(Gpu_Command_Map) == 32);
  CHECK(offsetof(Gpu_Draw_Textures, header_last) == 16 && offsetof(Gpu_Draw_Textures, space) == 24 &&
        offsetof(Gpu_Draw_Textures, sampler_is_header) == 32);
  CHECK(offsetof(Gpu_Memory, size) == 8 && offsetof(Gpu_Draw_Constant, memory) == 8 &&
        offsetof(Gpu_Draw_Stream, memory) == 8 && offsetof(Gpu_Draw_Attribute, value) == 4);
  CHECK(offsetof(Gpu_Surface, pitch) == 12 && offsetof(Gpu_Surface, block_height_log2) == 24);
}

static void test_layout_and_order(void) {
  gpu_ring_reset();
  CHECK(*word_at(0) == 0 && *word_at(4) == 0 && *word_at(8) == 5 && !gpu_ring_peek());
  gpu_ring_consume(); /* nothing there */
  CHECK(*word_at(4) == 0);

  Gpu_Command_Syncpoint *record = gpu_ring_reserve(GPU_COMMAND_SYNCPOINT, sizeof *record);
  record->syncpoint_id = 9;
  record->value = 0x1234;
  CHECK(*word_at(0) == 0 && !gpu_ring_peek()); /* not visible yet */
  gpu_ring_commit();
  gpu_ring_commit(); /* once only */
  CHECK(*word_at(0) == 16 && *word_at(64) == 1 && *word_at(68) == 16 && *word_at(72) == 9 &&
        *word_at(76) == 0x1234);
  /* Sizes round up, and what the producer leaves alone is 0. */
  memset(word_at(80), 0xEE, 64);
  CHECK(gpu_ring_reserve(GPU_COMMAND_WRITE, 33)); /* given up */
  CHECK(gpu_ring_reserve(GPU_COMMAND_SEMAPHORE, 17));
  gpu_ring_commit();
  CHECK(*word_at(0) == 40 && *word_at(80) == 2 && *word_at(84) == 24 && *word_at(88) == 0 &&
        *word_at(100) == 0);
  CHECK(gpu_ring_peek()->type == 1);
  gpu_ring_consume();
  CHECK(*word_at(4) == 16 && gpu_ring_peek()->type == 2);
  gpu_ring_consume();
  CHECK(*word_at(4) == 40 && !gpu_ring_peek());

  CHECK(!gpu_ring_reserve(GPU_COMMAND_WRITE, 7) && !gpu_ring_reserve(GPU_COMMAND_WRITE, 0x40001) &&
        !gpu_ring_reserve(GPU_COMMAND_WRITE, UINT32_MAX));
  gpu_ring_commit(); /* nothing reserved */
  CHECK(*word_at(0) == 40);
  CHECK(!gpu_ring_has_room(1, 7) && !gpu_ring_has_room(1, 0x40001));
}

/* The largest records around the end of the ring, from every start that
 * leaves a different rest, and across 2^32. */
static void test_padding(uint32_t start) {
  for (uint32_t rest = 0; rest <= 32; rest += 8) {
    set_indices(start + CAPACITY - rest);
    CHECK(push(24, 5));
    const uint32_t pad = rest < 24 ? rest : 0;
    CHECK(*word_at(0) == start + CAPACITY - rest + pad + 24);
    if (pad) CHECK(*word_at(64 + CAPACITY - rest) == 0 && *word_at(68 + CAPACITY - rest) == rest);
    CHECK(pop(24, 5) && !gpu_ring_peek() && *word_at(4) == *word_at(0));
  }
  set_indices(start + CAPACITY - 0x3FFF8);
  CHECK(push(0x40000, 6) && *word_at(0) == start + CAPACITY + 0x40000);
  CHECK(pop(0x40000, 6) && !gpu_ring_peek());
}

static void test_full(uint32_t start) {
  set_indices(start);
  const uint32_t count = CAPACITY / 0x40000u;
  for (uint32_t i = 0; i < count; i++) {
    CHECK(gpu_ring_has_room(count - i, 0x40000) && !gpu_ring_has_room(count - i + 1u, 0x40000));
    CHECK(push(0x40000, i));
  }
  CHECK(*word_at(0) == start + CAPACITY && !push(8, 0) && !gpu_ring_has_room(1, 8));
  CHECK(gpu_ring_has_room(0, 8));
  CHECK(pop(0x40000, 0) && push(0x40000, count) && !push(8, 0));
  for (uint32_t i = 1; i <= count; i++) CHECK(pop(0x40000, i));
  CHECK(!gpu_ring_peek());

  /* Free space in two parts: a record must fit one of them. 40 bytes are
   * left before the end and 16 after it. */
  start &= ~(CAPACITY - 1u);
  set_indices(start + CAPACITY - 40);
  *word_at(4) = start + 16;
  CHECK(!gpu_ring_has_room(1, 48) && !push(48, 0));
  CHECK(!gpu_ring_has_room(2, 24) && gpu_ring_has_room(3, 16));
  CHECK(gpu_ring_has_room(1, 40) && !gpu_ring_has_room(4, 16));
  CHECK(push(16, 1) && push(16, 2) && push(16, 3) && !push(8, 4));
}

static void expect_stopped(void) {
  CHECK(!gpu_ring_peek());
  *word_at(0) = *word_at(4); /* even once the ring looks fine again */
  *word_at(8) = 2;
  CHECK(push(16, 1) && !gpu_ring_peek());
  gpu_ring_reset();
  CHECK(push(16, 1) && pop(16, 1));
}

static void test_distrust(void) {
  gpu_ring_reset();
  CHECK(push(16, 1));
  *word_at(8) = 9; /* another version */
  expect_stopped();
  static const uint32_t k_sizes[] = {0, 4, 12, 17, 24, 0x40008, 0xFFFFFFF8u};
  for (uint32_t i = 0; i < sizeof k_sizes / sizeof k_sizes[0]; i++) {
    gpu_ring_reset();
    CHECK(push(16, 1));
    *word_at(68) = k_sizes[i]; /* 24: more than was written */
    expect_stopped();
  }
  /* More than a record may be, though the ring holds that much. */
  gpu_ring_reset();
  CHECK(push(0x40000, 1) && push(16, 1));
  *word_at(68) = 0x40008;
  expect_stopped();
  /* Past the end of the ring. */
  set_indices(CAPACITY - 16);
  CHECK(push(16, 1) && push(16, 1));
  *word_at(64 + CAPACITY - 12) = 32;
  expect_stopped();
}

#if !defined(_WIN32)
#define STRESS_RECORDS 1000000u

/* Different sizes, every byte of the payload checked by its words. */
static uint32_t stress_words(uint32_t i) { return 2u + (i * 7919u) % 61u; }

static void *producer(void *arg) {
  (void)arg;
  for (uint32_t i = 0; i < STRESS_RECORDS; i++) {
    const uint32_t words = stress_words(i);
    uint32_t *record;
    while (!(record = gpu_ring_reserve(GPU_COMMAND_WRITE, 8u + words * 4u))) sched_yield();
    for (uint32_t w = 0; w < words; w++) record[2 + w] = i ^ w << 24;
    gpu_ring_commit();
  }
  return NULL;
}

static void test_concurrent(void) {
  set_indices(0xFFF00000u);
  pthread_t thread;
  CHECK(pthread_create(&thread, NULL, producer, NULL) == 0);
  for (uint32_t i = 0; i < STRESS_RECORDS;) {
    const Gpu_Command_Header *header = gpu_ring_peek();
    if (!header) {
      sched_yield();
      continue;
    }
    const uint32_t words = stress_words(i);
    CHECK(header->type == 3 && header->size == ((8u + words * 4u + 7u) & ~7u));
    const uint32_t *data = (const uint32_t *)header + 2;
    for (uint32_t w = 0; w < words; w++) CHECK(data[w] == (i ^ w << 24));
    gpu_ring_consume();
    i++;
  }
  CHECK(pthread_join(thread, NULL) == 0);
  CHECK(!gpu_ring_peek());
}
#endif

int main(void) {
  gpu_ring_reset(); /* no layout: nothing works, nothing crashes */
  gpu_ring_commit();
  gpu_ring_consume();
  CHECK(!gpu_ring_reserve(GPU_COMMAND_WRITE, 16) && !gpu_ring_has_room(0, 8) && !gpu_ring_peek());
  CHECK_OK(layout_create());
  test_format();
  test_layout_and_order();
  test_padding(0);
  test_padding(0u - CAPACITY);
  test_full(0);
  test_full(0u - 0x80000u);
  test_distrust();
#if !defined(_WIN32)
  test_concurrent();
#endif
  /* A new layout starts empty, and without a version. */
  memset(word_at(0), 0x5A, 64);
  layout_destroy();
  CHECK_OK(layout_create());
  CHECK(*word_at(0) == 0 && *word_at(4) == 0 && *word_at(8) == 0 && !gpu_ring_peek());
  layout_destroy();
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
