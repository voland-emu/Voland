/**
 * core/gpu/decoder unit test: pushbuffers in guest memory in, command
 * records out. Every submission here is decoded three ways, which must give
 * the same records: at once; one step per update; and with the ring full the
 * first time each step is tried.
 *
 * Method numbers and header words are literals (NVIDIA's class headers), not
 * the names in maxwell.h.
 */
#define CHECK_NAME "decoder_test"
#include "check.h"

#include "common/layout.h"
#include "gpu/decoder.h"

#include <stddef.h>
#include <string.h>

/* Guest memory: 1 MiB of it at GVA, physically together at PA, seen by the
 * GPU at VA in address space 3. VA + SPLIT is made of scattered pages. */
#define GVA ((uint64_t)0x08000000)
#define PA ((uint64_t)0x200000)
#define VA ((uint64_t)0x1200000000)
#define SIZE 0x100000u
#define SPLIT_VA ((uint64_t)0x1300000000)
#define SPACE 3u
#define CODE 0x80000u /* where pushbuffers go, from VA */
#define TIME 0x123456789ABu

static VMM_Context *g_vmm;
static Syncpoint_Table g_syncpoints;
static Gpu_Decoder g_decoder;

/* ------------------------------------------------------------------ */
/* Building and running a submission.                                   */
/* ------------------------------------------------------------------ */

static uint32_t g_words[0x8000];
static uint32_t g_word_count;

static void word(uint32_t value) { g_words[g_word_count++] = value; }
/* One method with one value, as an increasing header of count 1. */
static void method(uint32_t subchannel, uint32_t number, uint32_t value) {
  word(0x20010000u | subchannel << 13 | number);
  word(value);
}
static void methods(uint32_t subchannel, uint32_t number, uint32_t count, const uint32_t *values) {
  word(0x20000000u | count << 16 | subchannel << 13 | number);
  for (uint32_t i = 0; i < count; i++) word(values[i]);
}
#define METHODS(subchannel, number, ...)                               \
  methods(subchannel, number,                                          \
          (uint32_t)(sizeof((uint32_t[]){__VA_ARGS__}) / sizeof(uint32_t)), \
          (const uint32_t[]){__VA_ARGS__})
#define HI(va) ((uint32_t)((uint64_t)(va) >> 32))
#define LO(va) ((uint32_t)(va))

enum { S3D = 0, SCOMPUTE = 1, SINLINE = 2, S2D = 3, SCOPY = 4 };
static void bind_engines(void) {
  method(S3D, 0, 0xB197);
  method(SCOMPUTE, 0, 0xB1C0);
  method(SINLINE, 0, 0xA140);
  method(S2D, 0, 0x902D);
  method(SCOPY, 0, 0xB0B5);
}

static void put(uint64_t offset, const void *data, uint64_t size) {
  CHECK_OK(vmm_write_block(g_vmm, GVA + offset, data, size));
}
static void put_u32(uint64_t offset, uint32_t value) { put(offset, &value, 4); }

static uint64_t entry(uint64_t va, uint32_t words, uint32_t sync) {
  return va | (uint64_t)words << 42 | (uint64_t)sync << 63;
}

static void queue_segment(uint32_t channel, uint64_t gpfifo_entry) {
  gpu_channel_append(&g_decoder, channel,
                     (Gpu_Work){.kind = GPU_WORK_SEGMENT, .value = gpfifo_entry});
}

/* The words so far as one submission on `channel`, and start over. */
static uint32_t g_code_at;
static void submit(uint32_t channel) {
  put(CODE + g_code_at, g_words, g_word_count * 4u);
  queue_segment(channel, entry(VA + CODE + g_code_at, g_word_count, 0));
  gpu_channel_commit(&g_decoder, channel);
  g_code_at += g_word_count * 4u;
  CHECK(CODE + g_code_at <= SIZE);
  g_word_count = 0;
}

static void restart(void) {
  syncpoint_table_init(&g_syncpoints);
  gpu_ring_reset();
  gpu_decoder_init(&g_decoder, g_vmm, &g_syncpoints);
  CHECK_OK(gmmu_map(&g_decoder.gmmu, SPACE, VA, SIZE, GVA));
  /* Every other page, backwards. */
  for (uint32_t i = 0; i < 16; i++) {
    CHECK_OK(gmmu_map(&g_decoder.gmmu, SPACE, SPLIT_VA + i * 0x1000u, 0x1000,
                      GVA + 0x40000 - i * 0x2000u));
  }
  gpu_channel_open(&g_decoder, 0, SPACE);
  g_code_at = 0;
  g_word_count = 0;
}

static bool update(uint32_t steps) { return gpu_decoder_update(&g_decoder, TIME, &steps); }

/* ------------------------------------------------------------------ */
/* Records.                                                             */
/* ------------------------------------------------------------------ */

typedef struct Capture {
  uint64_t data[0x40000];
  uint32_t bytes;
  uint32_t offsets[2048];
  uint32_t count;
} Capture;

static Capture g_reference, g_capture;

/* MAP records come before the first draw. Only test_maps looks at them. */
static bool g_keeps_maps;

static void take_records(Capture *out) {
  for (const Gpu_Command_Header *h = gpu_ring_peek(); h; h = gpu_ring_peek()) {
    if (h->type == GPU_COMMAND_MAP && !g_keeps_maps) {
      gpu_ring_consume();
      continue;
    }
    CHECK(out->bytes + h->size <= sizeof out->data && out->count < 2048);
    out->offsets[out->count++] = out->bytes;
    memcpy((uint8_t *)out->data + out->bytes, h, h->size);
    out->bytes += h->size;
    gpu_ring_consume();
  }
}

static const void *record(uint32_t index, uint32_t type) {
  CHECK(index < g_reference.count);
  const Gpu_Command_Header *h =
      (const void *)((const uint8_t *)g_reference.data + g_reference.offsets[index]);
  if (h->type != type) fprintf(stderr, "record %u is of type %u\n", index, h->type);
  CHECK(h->type == type);
  return h;
}

static void fill_ring(void) {
  gpu_ring_reset();
  while (gpu_ring_reserve(GPU_COMMAND_CLEAR_COLOR, GPU_COMMAND_MAX_BYTES)) gpu_ring_commit();
  CHECK(!gpu_ring_has_room(1, 8));
}

/* Runs what `build` queues on channel 0 (or more), in all three ways. The
 * first one's records are left in g_reference. */
static void run(void (*build)(void)) {
  memset(&g_reference, 0, sizeof g_reference);
  restart();
  build();
  while (update(UINT32_MAX)) take_records(&g_reference);
  CHECK(!gpu_decoder_has_work(&g_decoder));
  for (uint32_t way = 0; way < 2; way++) {
    memset(&g_capture, 0, sizeof g_capture);
    restart();
    build();
    for (;;) {
      if (way == 1) {
        fill_ring();
        (void)update(1);
        gpu_ring_reset(); /* nothing of it was a record of the decoder's */
      }
      if (!update(1)) break;
      take_records(&g_capture);
    }
    CHECK(g_capture.count == g_reference.count && g_capture.bytes == g_reference.bytes);
    CHECK(memcmp(g_capture.data, g_reference.data, g_reference.bytes) == 0);
  }
}

static const Gpu_Range *ranges_of(const void *r, size_t record_bytes) {
  return (const Gpu_Range *)((const uint8_t *)r + record_bytes);
}

/* ------------------------------------------------------------------ */
/* Channel methods, semaphores, syncpoints.                             */
/* ------------------------------------------------------------------ */

static void check_semaphore(uint32_t index, uint64_t offset, uint32_t payload, uint32_t timed) {
  const Gpu_Command_Semaphore *s = record(index, 2);
  CHECK(s->guest_pa == PA + offset && s->payload == payload && s->with_timestamp == timed &&
        s->timestamp == TIME);
}
static void check_syncpoint(uint32_t index, uint32_t id, uint32_t value) {
  const Gpu_Command_Syncpoint *s = record(index, 1);
  if (s->syncpoint_id != id || s->value != value) {
    fprintf(stderr, "syncpoint %u = %u\n", s->syncpoint_id, s->value);
  }
  CHECK(s->syncpoint_id == id && s->value == value);
}

static void build_signals(void) {
  /* Channel methods need no engine. */
  METHODS(6, 0x04, HI(VA), LO(VA + 0x100), 11, 2);             /* 16 bytes */
  METHODS(6, 0x04, HI(VA), LO(VA + 0x110), 12, 2 | 1u << 24);  /* 4 */
  METHODS(6, 0x1C, 0, 1 | 5u << 8);                            /* increment 5 */
  bind_engines();
  METHODS(S3D, 0x6C0, HI(VA), LO(VA + 0x120), 13, 0);
  METHODS(SCOMPUTE, 0x6C0, HI(VA), LO(VA + 0x130), 14, 1u << 28);
  method(S3D, 0xB2, 5);
  method(S3D, 0xB2, 5 | 1u << 20);
  METHODS(S3D, 0x6C0, HI(VA), LO(VA + 0x140), 15, 2);          /* a counter: 0 */
  METHODS(SCOPY, 0x90, HI(VA), LO(VA + 0x150), 16);
  method(SCOPY, 0xC0, 1u << 3);
  method(SCOPY, 0xC0, 2u << 3);
  /* Skipped: not mapped, arithmetic, no such syncpoint, a trap. */
  METHODS(6, 0x04, HI(VA), LO(VA + SIZE), 11, 2);
  METHODS(6, 0x04, HI(VA), LO(VA), 11, 0x10);
  METHODS(S3D, 0x6C0, HI(VA), LO(VA), 13, 1u << 3);
  METHODS(S3D, 0x6C0, HI(VA), LO(VA), 13, 3);
  method(S3D, 0xB2, 192);
  method(S3D, 0xB2, 0);
  method(6, 0x1D, 200u << 8);
  submit(0);
}

static void test_signals(void) {
  run(build_signals);
  check_semaphore(0, 0x100, 11, 1);
  check_semaphore(1, 0x110, 12, 0);
  check_syncpoint(2, 5, 1);
  check_semaphore(3, 0x120, 13, 1);
  check_semaphore(4, 0x130, 14, 0);
  check_syncpoint(5, 5, 2);
  check_syncpoint(6, 5, 3);
  check_semaphore(7, 0x140, 0, 1);
  check_semaphore(8, 0x150, 16, 0);
  check_semaphore(9, 0x150, 16, 1);
  CHECK(g_reference.count == 10);
}

/* A semaphore wait stops the channel, and only it, until the value is there. */
static void expect_wait(void (*wait)(void), uint32_t before, uint32_t after) {
  restart();
  put_u32(0x200, before);
  bind_engines();
  wait();
  method(S3D, 0xB2, 7);
  submit(0);
  gpu_channel_open(&g_decoder, 1, SPACE);
  bind_engines();
  method(S3D, 0xB2, 8);
  submit(1);
  CHECK(update(10000) && !gpu_decoder_has_work(&g_decoder) && !update(10000));
  memset(&g_reference, 0, sizeof g_reference);
  take_records(&g_reference);
  CHECK(g_reference.count == 1);
  check_syncpoint(0, 8, 1);
  put_u32(0x200, after);
  CHECK(update(1) && gpu_decoder_has_work(&g_decoder));
  CHECK(update(10000));
  take_records(&g_reference);
  CHECK(g_reference.count == 2);
  check_syncpoint(1, 7, 1);
}

static void wait_equal(void) { METHODS(6, 0x04, HI(VA), LO(VA + 0x200), 50, 1); }
static void wait_gequal(void) { METHODS(6, 0x04, HI(VA), LO(VA + 0x200), 50, 4); }
static void wait_and(void) { METHODS(6, 0x04, HI(VA), LO(VA + 0x200), 0x30, 8); }
static void wait_3d(void) { METHODS(S3D, 0x6C0, HI(VA), LO(VA + 0x200), 50, 1); }
static void wait_3d_gequal(void) {
  METHODS(SCOMPUTE, 0x6C0, HI(VA), LO(VA + 0x200), 50, 1 | 1u << 16);
}

static void test_waits(void) {
  expect_wait(wait_equal, 51, 50);
  expect_wait(wait_gequal, 49, 51);
  expect_wait(wait_gequal, 0xFFFFFFFF, 50); /* signed */
  expect_wait(wait_and, 0x0F, 0x10);
  expect_wait(wait_3d, 51, 50);
  expect_wait(wait_3d_gequal, 49, 1000);

  /* Syncpoint waits: in the commands, and as a queue item. */
  restart();
  METHODS(6, 0x1C, 3, 20u << 8);
  method(6, 0x1D, 1 | 21u << 8);
  submit(0);
  gpu_channel_append(&g_decoder, 0,
                     (Gpu_Work){.kind = GPU_WORK_WAIT, .syncpoint_id = 22, .value = 2});
  method(6, 0x1D, 1 | 23u << 8);
  submit(0);
  CHECK(update(1000) && !update(1000) && !gpu_ring_peek() && !gpu_decoder_has_work(&g_decoder));
  (void)syncpoint_advance(&g_syncpoints, 20, 2);
  CHECK(!update(1000));
  (void)syncpoint_advance(&g_syncpoints, 20, 3);
  CHECK(update(1000));
  memset(&g_reference, 0, sizeof g_reference);
  take_records(&g_reference);
  CHECK(g_reference.count == 1);
  check_syncpoint(0, 21, 1);
  (void)syncpoint_advance(&g_syncpoints, 22, 2);
  CHECK(update(1000));
  take_records(&g_reference);
  check_syncpoint(1, 23, 1);

  /* A wait on memory that is not there does not last forever. */
  restart();
  METHODS(6, 0x04, HI(VA), LO(VA + SIZE), 50, 1);
  submit(0);
  CHECK(update(1000) && !gpu_decoder_has_work(&g_decoder) &&
        gpu_channel_room(&g_decoder, 0) == 4096);
}

/* Segments with SYNC: what is in the ring goes first. */
static void test_sync_segment(void) {
  restart();
  method(6, 0x1D, 1 | 9u << 8);
  submit(0);
  put_u32(0x300, 0x2001C01Du & ~0xC000u); /* overwritten below, before it is read */
  queue_segment(0, entry(VA + 0x300, 4, 1));
  gpu_channel_commit(&g_decoder, 0);
  CHECK(update(1000) && gpu_decoder_has_work(&g_decoder) && !update(1000));
  const uint32_t words[4] = {0x2001001D, 1 | 10u << 8, 0x2001001D, 1 | 11u << 8};
  put(0x300, words, 16); /* what the GPU would have written */
  gpu_ring_consume();
  CHECK(gpu_ring_is_empty() && update(1000));
  memset(&g_reference, 0, sizeof g_reference);
  take_records(&g_reference);
  CHECK(g_reference.count == 2); /* its own records do not hold it up */
  check_syncpoint(0, 10, 1);
  check_syncpoint(1, 11, 1);
}

static void finish(uint32_t channel, uint32_t id, uint32_t value, uint32_t by_driver) {
  gpu_channel_append(&g_decoder, channel,
                     (Gpu_Work){.kind = GPU_WORK_FINISH,
                                .syncpoint_id = id,
                                .value = (uint64_t)by_driver << 32 | value});
  gpu_channel_commit(&g_decoder, channel);
}

static void build_fences(void) {
  /* Reached by the commands: nothing is added. */
  method(6, 0x1D, 1 | 5u << 8);
  method(6, 0x1D, 1 | 5u << 8);
  submit(0);
  finish(0, 5, 2, 0);
  /* Short, then further than promised, then an older fence. */
  finish(0, 5, 4, 1);
  method(6, 0x1D, 1 | 5u << 8);
  submit(0);
  finish(0, 5, 4, 0);
  /* A segment that is not mapped still ends in its fence; so does what
   * follows a header whose data never came. */
  queue_segment(0, entry(VA + SIZE - 8, 4, 0));
  finish(0, 5, 9, 0);
  word(0x2003001C); /* wants three values */
  word(0);
  submit(0);
  queue_segment(0, entry(VA + SIZE - 8, 4, 0));
  gpu_channel_commit(&g_decoder, 0);
  method(6, 0x1D, 1 | 5u << 8);
  submit(0);
  /* Control entries and empty submissions. */
  queue_segment(0, (uint64_t)2 << 32);
  finish(0, 5, 0x80000009u, 0);
}

static void test_fences(void) {
  run(build_fences);
  static const uint32_t k_values[] = {1, 2, 4, 5, 9, 10, 0x80000009u};
  CHECK(g_reference.count == 7);
  for (uint32_t i = 0; i < 7; i++) check_syncpoint(i, 5, k_values[i]);

  /* The CPU can be ahead of what was issued. */
  restart();
  for (int i = 0; i < 6; i++) syncpoint_increment(&g_syncpoints, 5);
  method(6, 0x1D, 1 | 5u << 8);
  submit(0);
  CHECK(update(100));
  memset(&g_reference, 0, sizeof g_reference);
  take_records(&g_reference);
  check_syncpoint(0, 5, 7);
}

static void test_queue(void) {
  restart();
  CHECK(gpu_channel_room(&g_decoder, 0) == 4096);
  CHECK(!update(100) && !gpu_decoder_has_work(&g_decoder));
  for (uint32_t i = 0; i < 4096; i++) {
    gpu_channel_append(&g_decoder, 0,
                       (Gpu_Work){.kind = GPU_WORK_FINISH, .syncpoint_id = 1, .value = i + 1});
  }
  CHECK(gpu_channel_room(&g_decoder, 0) == 0);
  CHECK(!update(100) && !gpu_decoder_has_work(&g_decoder)); /* not committed */
  gpu_channel_discard(&g_decoder, 0);
  CHECK(gpu_channel_room(&g_decoder, 0) == 4096 && !update(100));
  finish(0, 1, 77, 0);
  CHECK(gpu_channel_room(&g_decoder, 0) == 4095 && gpu_decoder_has_work(&g_decoder));
  /* The budget is kept to, and what is left counts as work. */
  finish(0, 1, 78, 0);
  uint32_t steps = 1;
  CHECK(gpu_decoder_update(&g_decoder, 0, &steps) && steps == 0);
  CHECK(gpu_channel_room(&g_decoder, 0) == 4095 && gpu_decoder_has_work(&g_decoder));
  steps = 10;
  CHECK(gpu_decoder_update(&g_decoder, 0, &steps) && steps == 9);
  CHECK(!gpu_decoder_has_work(&g_decoder));

  /* Closing: fences in the queue are still reached, waits are not waited
   * for, commands are dropped. Also if the ring has no room at the time. */
  for (uint32_t full = 0; full < 2; full++) {
    restart();
    gpu_channel_append(&g_decoder, 0,
                       (Gpu_Work){.kind = GPU_WORK_WAIT, .syncpoint_id = 30, .value = 1});
    method(6, 0x1D, 1 | 31u << 8);
    submit(0);
    finish(0, 1, 3, 0);
    finish(0, 1, 5, 0);
    (void)update(100);
    if (full) fill_ring();
    gpu_channel_close(&g_decoder, 0);
    gpu_channel_open(&g_decoder, 0, SPACE);
    CHECK(gpu_channel_room(&g_decoder, 0) == 4096);
    if (full) gpu_ring_reset();
    CHECK(update(100) == (full != 0) && !update(100));
    memset(&g_reference, 0, sizeof g_reference);
    take_records(&g_reference);
    check_syncpoint(g_reference.count - 1, 1, 5);
    CHECK(g_reference.count == (full ? 1u : 2u));
  }

  /* A fence left owing that something else has passed since. */
  restart();
  finish(0, 1, 5, 0);
  fill_ring();
  gpu_channel_close(&g_decoder, 0);
  gpu_ring_reset();
  CHECK(gpu_decoder_signal(&g_decoder, 1, 9));
  (void)update(100);
  memset(&g_reference, 0, sizeof g_reference);
  take_records(&g_reference);
  CHECK(g_reference.count == 1);
  check_syncpoint(0, 1, 9);

  /* Two channels take turns: neither can use up an update for good. */
  restart();
  gpu_channel_open(&g_decoder, 1, SPACE);
  for (uint32_t channel = 0; channel < 2; channel++) {
    for (uint32_t i = 0; i < 100; i++) method(6, 0x1D, 1 | (40u + channel) << 8);
    submit(channel);
  }
  bool seen[2] = {false, false};
  for (uint32_t i = 0; i < 40; i++) (void)update(4);
  for (const Gpu_Command_Header *h = gpu_ring_peek(); h; h = gpu_ring_peek()) {
    seen[((const Gpu_Command_Syncpoint *)h)->syncpoint_id - 40] = true;
    gpu_ring_consume();
  }
  CHECK(seen[0] && seen[1]);
}

/* ------------------------------------------------------------------ */
/* Uploads and constants.                                               */
/* ------------------------------------------------------------------ */

static void upload(uint32_t subchannel, uint32_t line, uint32_t rows, uint64_t va,
                   const uint32_t layout[8], uint32_t launch) {
  METHODS(subchannel, 0x60, line, rows, HI(va), LO(va));
  methods(subchannel, 0x64, 8, layout);
  method(subchannel, 0x6C, launch);
  const uint32_t words = (line * rows + 3) / 4;
  word(0x60000000u | words << 16 | subchannel << 13 | 0x6D);
  for (uint32_t i = 0; i < words; i++) {
    word((i * 4 % 251) | (i * 4 + 1) % 251 << 8 | (i * 4 + 2) % 251 << 16 |
         (i * 4 + 3) % 251 << 24);
  }
}

/* Whether the records from `*index` together carry the upload's bytes. */
static void check_upload(uint32_t *index, uint32_t line, uint32_t rows, uint32_t records) {
  uint32_t byte = 0;
  for (uint32_t i = 0; i < records; i++, (*index)++) {
    const Gpu_Command_Write *w = record(*index, 3);
    const uint32_t bytes = w->rect.width_bytes * w->rect.rows;
    CHECK(bytes > 0 && bytes <= 4096);
    CHECK(w->header.size == ((56 + w->destination.range_count * 16 + bytes + 7) & ~7u));
    const uint8_t *data = (const uint8_t *)(w + 1) + w->destination.range_count * 16;
    for (uint32_t b = 0; b < bytes; b++) CHECK(data[b] == byte++ % 251);
  }
  CHECK(byte == line * rows);
}

static void build_uploads(void) {
  bind_engines();
  /* pitch, block, width, height, depth, layer, x, y */
  static const uint32_t k_pitch[8] = {256, 0, 0, 0, 0, 0, 9, 9}; /* origin unused */
  static const uint32_t k_block[8] = {0, 1u << 4, 300, 100, 1, 2, 5, 33};
  upload(SINLINE, 100, 3, VA + 0x1000, k_pitch, 1);
  upload(S3D, 10000, 1, VA + 0x2000, k_pitch, 1);       /* longer than a record */
  upload(SCOMPUTE, 101, 50, VA + 0x8000, k_block, 0);   /* rows that end inside words */
  upload(SINLINE, 5, 1, VA + 0x1000, k_pitch, 1);       /* fewer bytes than words hold */
  upload(SINLINE, 64, 1, SPLIT_VA + 0xFE0, k_pitch, 1); /* over two pages */
  upload(SINLINE, 4097, 2, VA + 0x20000, (const uint32_t[8]){5000}, 1);
  /* Rows that end where a block does. */
  upload(SINLINE, 4, 1, VA + 0x9000, (const uint32_t[8]){0, 0, 64, 16, 1, 0, 0, 7}, 0);
  /* Nothing: no rows; too wide for its surface; layers of blocks; not mapped. */
  upload(SINLINE, 4, 0, VA, k_pitch, 1);
  upload(SINLINE, 400, 1, VA, k_block, 0);
  upload(SINLINE, 4, 1, VA, (const uint32_t[8]){0, 1u << 8, 64, 8}, 0);
  upload(SINLINE, 4, 1, VA + SIZE - 2, k_pitch, 1);
  upload(SINLINE, 4, 0, VA, k_pitch, 1);
  method(SINLINE, 0x61, 1);
  /* Data nobody launched, more than an upload's buffer holds. */
  word(0x60000000u | 0x1FFFu << 16 | SINLINE << 13 | 0x6D);
  for (uint32_t i = 0; i < 0x1FFF; i++) word(0xFFFFFFFFu);
  submit(0);
}

static void test_uploads(void) {
  run(build_uploads);
  uint32_t i = 0;
  const Gpu_Command_Write *w = record(0, 3);
  CHECK(w->destination.layout == 0 && w->destination.pitch == 256 && w->destination.row_zero == 0);
  CHECK(w->rect.x_bytes == 0 && w->rect.y == 0 && w->rect.width_bytes == 100 && w->rect.rows == 3);
  CHECK(ranges_of(w, 56)->guest_pa == PA + 0x1000 && ranges_of(w, 56)->size == 612);
  check_upload(&i, 100, 3, 1);
  w = record(2, 3);
  CHECK(ranges_of(w, 56)->guest_pa == PA + 0x3000 && w->rect.width_bytes == 4096);
  check_upload(&i, 10000, 1, 3);
  /* Blocks of 2 GOBs, 320 bytes across, 112 rows a layer: layer 2 starts at
   * 0x11800; row 33 is the second row of the third block row, 0x2800 on. */
  w = record(4, 3);
  CHECK(w->destination.layout == 1 && w->destination.pitch == 320 &&
        w->destination.block_height_log2 == 1);
  CHECK(w->rect.x_bytes == 5 && w->rect.y == 1 && w->rect.width_bytes == 101 && w->rect.rows == 40);
  CHECK(ranges_of(w, 56)->guest_pa == PA + 0x8000 + 0x11800 + 0x2800);
  CHECK(w->destination.rows == 48 && ranges_of(w, 56)->size == 48 * 320);
  w = record(5, 3); /* rows 73 to 82 */
  CHECK(w->rect.y == 9 && w->rect.rows == 10 && w->destination.rows == 32);
  CHECK(ranges_of(w, 56)->guest_pa == PA + 0x8000 + 0x11800 + 0x5000);
  check_upload(&i, 101, 50, 2);
  check_upload(&i, 5, 1, 1);
  w = record(i, 3);
  CHECK(w->destination.range_count == 2 && ranges_of(w, 56)[0].guest_pa == PA + 0x40FE0 &&
        ranges_of(w, 56)[0].size == 0x20 && ranges_of(w, 56)[1].guest_pa == PA + 0x3E000);
  check_upload(&i, 64, 1, 1);
  w = record(i + 2, 3);
  CHECK(ranges_of(w, 56)->guest_pa == PA + 0x20000 + 5000 && w->rect.width_bytes == 4096);
  check_upload(&i, 4097, 2, 4);
  w = record(i, 3);
  CHECK(w->rect.y == 7 && w->destination.rows == 8 && ranges_of(w, 56)->size == 512);
  check_upload(&i, 4, 1, 1);
  CHECK(i == g_reference.count);
}

static void build_constants(void) {
  bind_engines();
  METHODS(S3D, 0x8E0, 0x110, HI(VA), LO(VA + 0x3000), 0x100);
  METHODS(S3D, 0x8E4, 1, 2, 3); /* the 16 registers are one */
  word(0x60030000u | 0x8E4);    /* and one can be written repeatedly */
  word(4);
  word(5); /* past the end, from here on */
  word(6);
  submit(0);
}

static void test_constants(void) {
  run(build_constants);
  CHECK(g_reference.count == 4);
  for (uint32_t i = 0; i < 4; i++) {
    const Gpu_Command_Write *w = record(i, 3);
    CHECK(w->rect.width_bytes == 4 && w->rect.rows == 1 && w->destination.range_count == 1);
    CHECK(ranges_of(w, 56)->guest_pa == PA + 0x3100 + i * 4 && ranges_of(w, 56)->size == 4);
    CHECK(*(const uint32_t *)(ranges_of(w, 56) + 1) == i + 1);
  }
}

/* ------------------------------------------------------------------ */
/* Copies.                                                              */
/* ------------------------------------------------------------------ */

static void copy(uint64_t from, uint64_t to, uint32_t from_pitch, uint32_t to_pitch, uint32_t line,
                 uint32_t rows, uint32_t launch) {
  METHODS(SCOPY, 0x100, HI(from), LO(from), HI(to), LO(to), from_pitch, to_pitch, line, rows);
  method(SCOPY, 0xC0, launch);
}

static void build_copies(void) {
  bind_engines();
  METHODS(SCOPY, 0x90, HI(VA), LO(VA + 0x400), 99);
  copy(VA + 0x1000, VA + 0x2000, 1, 1, 0x1234, 77, 1 | 3u << 7 | 1u << 3);   /* one line */
  copy(VA + 0x5000, VA + 0x9000, (uint32_t)-256, 512, 200, 5, 1 | 7u << 7);  /* upwards */
  METHODS(SCOPY, 0x1C3, 2u << 4, 500, 64, 1, 1, 7 | 35u << 16);  /* destination */
  METHODS(SCOPY, 0x1CA, 0, 128, 40, 1, 0, 3 | 9u << 16);         /* source */
  copy(VA + 0x1000, VA + 0x10000, 0, 0, 100, 20, 2 | 1u << 9 | 2u << 3);
  copy(VA + 0x1000, SPLIT_VA + 0x1000, 0, 64, 64, 65, 1 | 3u << 8);
  copy(VA + 0x1000, VA + 0x2000, 1, 1, 9, 1, 1 | 7u << 7); /* origins unused */
  /* Not done, but their semaphores are. */
  copy(VA, VA, 1, 1, 1, 1, 1 | 7u << 7 | 1u << 10 | 1u << 3); /* rearranges */
  copy(VA, VA, 1, 1, 1, 1, 1 | 7u << 7 | 1u << 12 | 1u << 3); /* physical */
  copy(VA, VA + SIZE, 1, 1, 1, 1, 1 | 7u << 7 | 1u << 3);
  copy(VA + 8, VA, (uint32_t)-1, 1, 0, 9, 1 | 7u << 7 | 1u << 3); /* empty */
  submit(0);
}

static void test_copies(void) {
  run(build_copies);
  const Gpu_Command_Copy *c = record(0, 4);
  const Gpu_Range *r = ranges_of(c, 96);
  CHECK(c->source.layout == 0 && c->destination.layout == 0 && c->source.first_range == 0 &&
        c->destination.first_range == 1);
  CHECK(r[0].guest_pa == PA + 0x1000 && r[0].size == 0x1234 && r[1].guest_pa == PA + 0x2000);
  CHECK(c->destination_rect.width_bytes == 0x1234 && c->destination_rect.rows == 1);
  check_semaphore(1, 0x400, 99, 0);
  c = record(2, 4);
  r = ranges_of(c, 96);
  CHECK(c->source.pitch == -256 && c->source.row_zero == 4 * 256 && c->source_x_bytes == 0 &&
        c->source_y == 0);
  CHECK(r[0].guest_pa == PA + 0x5000 - 4 * 256 && r[0].size == 4 * 256 + 200);
  CHECK(r[1].guest_pa == PA + 0x9000 && r[1].size == 4 * 512 + 200 && c->destination.pitch == 512);
  c = record(3, 4);
  r = ranges_of(c, 96);
  CHECK(c->source.layout == 1 && c->source.pitch == 128 && c->source.block_height_log2 == 0);
  /* Row 9 is in the second row of GOBs, up to row 28 in the fourth. */
  CHECK(r[0].guest_pa == PA + 0x1000 + 0x400 && r[0].size == 3 * 0x400 && c->source_y == 1 &&
        c->source_x_bytes == 3 && c->source.rows == 24);
  /* Layer 1 of 512 by 64; rows 35 to 54 are in its second row of blocks. */
  CHECK(r[1].guest_pa == PA + 0x10000 + 0x8000 + 0x4000 && r[1].size == 0x4000);
  CHECK(c->destination.layout == 1 && c->destination.pitch == 512 &&
        c->destination.block_height_log2 == 2);
  CHECK(c->destination_rect.x_bytes == 7 && c->destination_rect.y == 3 &&
        c->destination_rect.rows == 20 && c->destination_rect.width_bytes == 100);
  check_semaphore(4, 0x400, 99, 1);
  /* The source's registers still say block-linear, 40 rows: 65 do not fit. */
  c = record(5, 4);
  r = ranges_of(c, 96);
  CHECK(r[0].guest_pa == PA + 0x1000 && r[1].guest_pa == PA + 0x2000 && r[1].size == 9);
  for (uint32_t i = 6; i < 10; i++) check_semaphore(i, 0x400, 99, 0);
  CHECK(g_reference.count == 10);
}

/* ------------------------------------------------------------------ */
/* Clears.                                                              */
/* ------------------------------------------------------------------ */

static uint32_t span(uint32_t first, uint32_t second) { return first | second << 16; }

/* Target `index`: address, width, height, format, memory, layers, stride / 4, base. */
static void target(uint32_t index, uint64_t va, uint32_t width, uint32_t height, uint32_t format,
                   uint32_t memory, uint32_t stride, uint32_t base) {
  METHODS(S3D, 0x200 + index * 16, HI(va), LO(va), width, height, format, memory, 4, stride / 4,
          base);
}

static void build_clears(void) {
  bind_engines();
  METHODS(S3D, 0x360, 1, 2, 3, 4);
  target(0, VA + 0x10000, 100, 50, 0xD5, 1u << 4, 0x8000, 0);
  target(3, VA + 0x1000, 256, 30, 0xE8, 1u << 12, 0x2000, 1);
  method(S3D, 0x674, 0x3C);                          /* no clip yet: nothing to clear */
  METHODS(S3D, 0x3FD, span(0, 0xFFFF), span(0, 0xFFFF));
  method(S3D, 0x674, 0x3C);                          /* everything */
  method(S3D, 0x674, 0x14 | 3u << 6 | 2u << 10);     /* target 3, red and blue, layer 1 + 2 */
  /* One limit after another. */
  METHODS(S3D, 0x3FD, span(10, 80), span(5, 40));
  METHODS(S3D, 0x380, 1, span(20, 90), span(0, 40)); /* scissor: not asked for yet */
  METHODS(S3D, 0x35B, span(0, 70), span(20, 50));
  METHODS(S3D, 0x300, span(30, 5), span(21, 2));
  method(S3D, 0x674, 0x3C);
  method(S3D, 0x43E, 1u << 8);
  method(S3D, 0x674, 0x3C);
  method(S3D, 0x43E, 1u << 8 | 1u << 4);
  method(S3D, 0x674, 0x3C);
  method(S3D, 0x43E, 1u << 8 | 1u << 4 | 1u << 12);
  method(S3D, 0x674, 0x3C);
  method(S3D, 0x43E, 1u << 8);
  method(S3D, 0x380, 0); /* scissor off */
  method(S3D, 0x674, 0x3C);
  /* Nothing: no channels, no depth target, no such target, no format, one not known,
   * an empty rectangle. */
  method(S3D, 0x674, 0);
  method(S3D, 0x674, 3);
  target(9, VA + 0x1000, 256, 30, 0xE8, 1u << 12, 0x2000, 1); /* not a target */
  method(S3D, 0x674, 0x3C | 9u << 6);
  method(S3D, 0x674, 0x3C | 1u << 6);
  method(S3D, 0x204, 0xCA);
  method(S3D, 0x674, 0x3C);
  method(S3D, 0x204, 0xD5);
  method(S3D, 0x3FD, span(100, 50));
  method(S3D, 0x674, 0x3C);
  submit(0);
}

static void check_clear_place(uint32_t index, uint32_t x, uint32_t y, uint32_t width,
                              uint32_t height, uint64_t offset) {
  const Gpu_Command_Clear_Color *c = record(index, 5);
  if (c->x != x || c->y != y || c->width != width || c->height != height ||
      ranges_of(c, 80)->guest_pa != PA + offset) {
    fprintf(stderr, "clear %u: %u,%u %ux%u at 0x%llx\n", index, c->x, c->y, c->width, c->height,
            (unsigned long long)(ranges_of(c, 80)->guest_pa - PA));
  }
  CHECK(c->x == x && c->y == y && c->width == width && c->height == height);
  CHECK(ranges_of(c, 80)->guest_pa == PA + offset && c->target.range_count == 1);
}
static void check_clear(uint32_t index, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                        uint64_t offset) {
  check_clear_place(index, x, y, width, height, offset);
  const Gpu_Command_Clear_Color *c = record(index, 5);
  for (uint32_t i = 0; i < 4; i++) CHECK(c->value[i] == i + 1);
}

static void test_clears(void) {
  run(build_clears);
  check_clear(0, 0, 0, 100, 50, 0x10000);
  const Gpu_Command_Clear_Color *c = record(0, 5);
  CHECK(c->format == 0xD5 && c->channels == 15 && c->target.layout == 1 && c->target.pitch == 448 &&
        c->target.block_height_log2 == 1 && c->target.rows == 64);
  check_clear(1, 0, 0, 128, 30, 0x1000 + 3 * 0x2000);
  c = record(1, 5);
  CHECK(c->format == 0xE8 && c->channels == 5 && c->target.layout == 0 && c->target.pitch == 256);
  /* 448 bytes across and 16 rows a block: 0x1C00 bytes per row of blocks. */
  check_clear(2, 10, 5, 80, 40, 0x10000);
  check_clear(3, 20, 5, 70, 35, 0x10000);
  check_clear(4, 20, 4, 50, 20, 0x10000 + 0x1C00);
  check_clear(5, 30, 5, 5, 2, 0x10000 + 0x1C00);
  check_clear(6, 10, 5, 80, 40, 0x10000);
  CHECK(g_reference.count == 7);
}

/* The depth target: address, format, memory, layer stride; size, layers. */
static void depth_target(uint64_t va, uint32_t format, uint32_t width, uint32_t height,
                         uint32_t layers) {
  METHODS(S3D, 0x3F8, HI(va), LO(va), format, 1u << 4, 0x8000 / 4);
  METHODS(S3D, 0x48A, width, height, layers);
}

static void build_depth_clears(void) {
  bind_engines();
  method(S3D, 0x364, 0x3F000000);
  target(0, VA + 0x10000, 100, 50, 0xD5, 1u << 4, 0x8000, 0);
  depth_target(VA + 0x20000, 0x0A, 128, 60, 4);
  METHODS(S3D, 0x3FD, span(0, 0xFFFF), span(0, 0xFFFF));
  method(S3D, 0x674, 1);              /* no depth target */
  method(S3D, 0x54E, 1);
  method(S3D, 0x674, 1);              /* all of it */
  method(S3D, 0x674, 1 | 2u << 10);   /* layer 2 */
  method(S3D, 0x674, 0x3F);           /* with stencil, which it has not, and color */
  method(S3D, 0x674, 2);              /* stencil alone */
  method(S3D, 0x674, 1 | 9u << 6);    /* the color target's number does not matter */
  /* The same limits as for color. */
  METHODS(S3D, 0x3FD, span(10, 80), span(5, 40));
  METHODS(S3D, 0x380, 1, span(20, 90), span(0, 40));
  METHODS(S3D, 0x35B, span(0, 70), span(20, 50));
  METHODS(S3D, 0x300, span(30, 5), span(21, 2));
  method(S3D, 0x674, 1);
  method(S3D, 0x43E, 1u << 8);
  method(S3D, 0x674, 1);
  method(S3D, 0x43E, 1u << 8 | 1u << 4);
  method(S3D, 0x674, 1);
  method(S3D, 0x43E, 1u << 8 | 1u << 4 | 1u << 12);
  method(S3D, 0x674, 1);
  method(S3D, 0x3FD, span(200, 50));
  method(S3D, 0x674, 1);              /* outside */
  submit(0);
}

static void check_depth_clear(uint32_t index, uint32_t x, uint32_t y, uint32_t width,
                              uint32_t height, uint64_t offset) {
  const Gpu_Command_Clear_Depth *c = record(index, 8);
  if (c->x != x || c->y != y || c->width != width || c->height != height ||
      ranges_of(c, 64)->guest_pa != PA + offset) {
    fprintf(stderr, "depth clear %u: %u,%u %ux%u at 0x%llx\n", index, c->x, c->y, c->width,
            c->height, (unsigned long long)(ranges_of(c, 64)->guest_pa - PA));
  }
  CHECK(c->x == x && c->y == y && c->width == width && c->height == height);
  CHECK(ranges_of(c, 64)->guest_pa == PA + offset && c->target.range_count == 1);
  CHECK(c->format == 0x0A && c->value == 0.5f && c->target.layout == 1 && c->target.pitch == 512 &&
        c->target.block_height_log2 == 1 && c->header.size == 64 + 16);
}

typedef struct Depth_Clear_Case {
  uint32_t format, layers, value;
  bool logged;
} Depth_Clear_Case;
static const Depth_Clear_Case k_depth_clears[] = {
    {0x13, 1, 1, true},  {0x14, 1, 1, true},  {0x15, 1, 1, true}, {0x16, 1, 1, true},
    {0x19, 1, 1, true},  {0, 1, 1, true},     {0x0A, 1u << 16 | 1, 1, true},
    /* Stencil alone: only what has one can miss it. */
    {0x14, 1, 2, true},  {0x16, 1, 2, true},  {0x19, 1, 2, true}, {0x13, 1, 2, false},
    {0x15, 1, 2, false}, {0x0A, 1, 2, false},
};
static const Depth_Clear_Case *g_depth_clear;
static void build_depth_clear_case(void) {
  bind_engines();
  METHODS(S3D, 0x3FD, span(0, 0xFFFF), span(0, 0xFFFF));
  depth_target(VA + 0x20000, g_depth_clear->format, 128, 60, g_depth_clear->layers);
  method(S3D, 0x54E, 1);
  method(S3D, 0x674, g_depth_clear->value);
  submit(0);
}

static void test_depth_clears(void) {
  run(build_depth_clears);
  check_depth_clear(0, 0, 0, 128, 60, 0x20000);
  check_depth_clear(1, 0, 0, 128, 60, 0x30000);
  check_depth_clear(2, 0, 0, 128, 60, 0x20000);
  check_clear_place(3, 0, 0, 100, 50, 0x10000);
  check_depth_clear(4, 0, 0, 128, 60, 0x20000);
  /* 512 bytes across and 16 rows a block: 0x2000 bytes per row of blocks. */
  check_depth_clear(5, 10, 5, 80, 40, 0x20000);
  check_depth_clear(6, 20, 5, 70, 35, 0x20000);
  check_depth_clear(7, 20, 4, 50, 20, 0x20000 + 0x2000);
  check_depth_clear(8, 30, 5, 5, 2, 0x20000 + 0x2000);
  CHECK(g_reference.count == 9 && g_decoder.channels[0].logged == 0);
  for (uint32_t i = 0; i < sizeof k_depth_clears / sizeof k_depth_clears[0]; i++) {
    g_depth_clear = &k_depth_clears[i];
    run(build_depth_clear_case);
    CHECK(g_reference.count == 0);
    CHECK((g_decoder.channels[0].logged != 0) == g_depth_clear->logged);
  }
}

/* ------------------------------------------------------------------ */
/* Macros, shadow registers, headers and engines.                       */
/* ------------------------------------------------------------------ */

/* Instructions as macro_test.c explains them. */
static void load_macro(uint32_t index, uint32_t at, uint32_t count, const uint32_t *code) {
  method(S3D, 0x45, at);
  word(0x60000000u | count << 16 | 0x46);
  for (uint32_t i = 0; i < count; i++) word(code[i]);
  METHODS(S3D, 0x47, index, at);
}
static void call(uint32_t index, uint32_t count, const uint32_t *parameters) {
  word(0xA0000000u | count << 16 | (0xE00 + index * 2));
  for (uint32_t i = 0; i < count; i++) word(parameters[i]);
}
#define SEND_TO(address) (0x21u | (uint32_t)(address) << 14)
#define SEND_REGISTER(r) (0x40u | (uint32_t)(r) << 11)
#define SEND_VALUE(v) (0x41u | (uint32_t)(v) << 14)
#define NEXT_PARAMETER(r) ((uint32_t)(r) << 8)
#define READ_INTO(r, address) (0x15u | (uint32_t)(r) << 8 | (uint32_t)(address) << 14)
#define END 0x91u, 0x11u

static void build_macros(void) {
  bind_engines();
  /* 2: increments the syncpoints its two parameters name. */
  static const uint32_t k_twice[] = {SEND_TO(0xB2), SEND_REGISTER(1), NEXT_PARAMETER(2),
                                     SEND_REGISTER(2), END};
  /* 7: deko3d's way to write a chip register: arguments in the scratch
   * registers, firmware call 4, then wait for scratch 0 to read 1. */
  static const uint32_t k_firmware[] = {
      SEND_TO(0x1D00), SEND_VALUE(0),
      SEND_TO(0x8C4), SEND_REGISTER(1),
      READ_INTO(1, 0xD00), 0x3FFFFu << 14 | 1u << 11 | 1u << 8 | 0x11u,
      0x3FFFEu << 14 | 1u << 11 | 0x17u, 0x11u,
      SEND_TO(0xB2), SEND_VALUE(60), END};
  /* 9: increments the syncpoint number that register 0x300 holds. */
  static const uint32_t k_reads[] = {READ_INTO(1, 0x300), SEND_TO(0xB2), SEND_REGISTER(1), END};
  load_macro(2, 0x10, 6, k_twice);
  load_macro(7, 0x40, 12, k_firmware);
  load_macro(9, 0x80, 5, k_reads);
  call(2, 2, (const uint32_t[]){50, 51});
  call(7, 1, (const uint32_t[]){0x418800});
  method(S3D, 0x300, 61);
  call(9, 1, (const uint32_t[]){0});
  method(S3D, 0x49, 2); /* pass through: the shadow keeps 61 */
  method(S3D, 0x300, 62);
  call(9, 1, (const uint32_t[]){0});
  method(S3D, 0x49, 1);
  method(S3D, 0x300, 63);
  call(9, 1, (const uint32_t[]){0});
  method(S3D, 0xB2, 64);
  method(S3D, 0x49, 3); /* replay: the shadow's value, whatever is written */
  method(S3D, 0xB2, 65);
  method(S3D, 0x49, 0);
  /* A parameter too many is dropped; one that never comes drops the macro. */
  call(2, 3, (const uint32_t[]){52, 53, 54});
  call(2, 1, (const uint32_t[]){55});
  call(2, 2, (const uint32_t[]){56, 57});
  method(SCOPY, 0xE00 + 18, 0); /* only the 3D engine has macros */
  /* Called by a segment's last word, with a fence behind it. */
  call(9, 1, (const uint32_t[]){0});
  submit(0);
  finish(0, 63, 4, 0);
}

static void test_macros(void) {
  run(build_macros);
  static const uint32_t k_ids[] = {50, 51, 60, 61, 61, 63, 64, 64, 52, 53, 55, 56, 57, 63, 63};
  static const uint32_t k_values[] = {1, 1, 1, 1, 2, 1, 1, 2, 1, 1, 1, 1, 1, 2, 4};
  CHECK(g_reference.count == 15);
  for (uint32_t i = 0; i < 15; i++) check_syncpoint(i, k_ids[i], k_values[i]);
}

/* An endless macro is stopped, and takes many updates to get there. */
static void test_endless_macro(void) {
  restart();
  bind_engines();
  load_macro(0, 0, 1, (const uint32_t[]){0x27}); /* a branch to itself */
  call(0, 1, (const uint32_t[]){0});
  method(S3D, 0xB2, 5);
  submit(0);
  uint32_t updates = 0;
  while (update(1u << 18)) {
    CHECK(++updates < 10);
    if (updates == 2) CHECK(gpu_decoder_has_work(&g_decoder) && gpu_ring_is_empty());
  }
  CHECK(updates == 5 && !gpu_ring_is_empty());

  /* Called by the last word there is: still work. */
  call(0, 1, (const uint32_t[]){0});
  submit(0);
  CHECK(update(100) && gpu_channel_room(&g_decoder, 0) == 4096);
  CHECK(gpu_decoder_has_work(&g_decoder));
  while (update(1u << 20)) {
  }
  CHECK(!gpu_decoder_has_work(&g_decoder));
}

/* ------------------------------------------------------------------ */
/* Draws.                                                               */
/* ------------------------------------------------------------------ */

#define F(value) float_bits(value)
static uint32_t float_bits(float value) {
  uint32_t bits;
  memcpy(&bits, &value, 4);
  return bits;
}

#define FRAME 0x10000u /* 64x32 RGBA, blocks of two GOBs: 0x2000 bytes */
#define DRAW_BYTES 320u /* of the record before its lists */
#define DEPTH 0x12000u /* 80x40, blocks of two GOBs: 0x6000 bytes */
#define VERTICES 0x1000u
#define INDICES 0x2000u
#define PROGRAMS 0xE0000u

/* The state of deko3d's triangle example, more or less. */
static void draw_state(void) {
  target(0, VA + FRAME, 64, 32, 0xD5, 1u << 4, 0x8000, 0);
  METHODS(S3D, 0x3FD, span(0, 64), span(0, 32));
  METHODS(S3D, 0x300, span(0, 64), span(0, 32));
  METHODS(S3D, 0x380, 1, 0xFFFF0000, 0xFFFF0000);
  METHODS(S3D, 0x280, F(32), F(-16), F(1), F(32), F(16), F(0));
  method(S3D, 0x487, 1 | 076543210u << 4);
  method(S3D, 0x680, 0x1111);
  method(S3D, 0xDF, 1);
  METHODS(S3D, 0x646, 1, 0x901, 0x405);
  method(S3D, 0x4EB, 0);
  method(S3D, 0x64B, 1);
  method(S3D, 0x64F, 0x181D);
  method(S3D, 0x35F, 1);
  method(S3D, 0x5A1, 1);
  method(S3D, 0x593, 1u << 12);
  METHODS(S3D, 0x36B, 0x1B02, 0x1B02);
  method(S3D, 0x4EC, F(1));
  method(S3D, 0x546, F(1));
  METHODS(S3D, 0x582, HI(VA), LO(VA + PROGRAMS));
  METHODS(S3D, 0x810, 0x11, 0x100);
  METHODS(S3D, 0x850, 0x51, 0x8000);
  METHODS(S3D, 0x458, 0x02u << 21 | 7u << 27, 12u << 7 | 0x02u << 21 | 7u << 27,
          1u << 6 | 0x12u << 21 | 7u << 27);
  METHODS(S3D, 0x700, 24 | 1u << 12, HI(VA), LO(VA + VERTICES));
  METHODS(S3D, 0x7C0, HI(VA), LO(VA + VERTICES + 2399));
  METHODS(S3D, 0x5F2, HI(VA), LO(VA + INDICES), HI(VA), LO(VA + INDICES + 0xFFF), 1, 0);
  method(S3D, 0x35D, 0);
  depth_target(VA + DEPTH, 0x0A, 80, 40, 1);
  METHODS(S3D, 0x302, F(0), F(1));
  method(S3D, 0x4C3, 2);
  /* What the cases below change, apart from these. */
  static const uint32_t k_zero[] = {0x4D8, 0x4BB, 0x671, 0x574, 0x54F, 0x653, 0x556, 0x652,
                                    0x286, 0x591, 0x5A3, 0x44F, 0x59B, 0x54E, 0x4B3, 0x4E0,
                                    0x800, 0x820, 0x830, 0x840, 0x620, 0x446, 0x50D, 0x214,
                                    0x4BA, 0x66F, 0x370, 0x371, 0x372, 0x4B9,
                                    0x374, 0x4CF};
  for (uint32_t i = 0; i < sizeof k_zero / 4; i++) method(S3D, k_zero[i], 0);
}

static void draw_arrays(uint32_t begin, uint32_t count) {
  method(S3D, 0x586, begin);
  method(S3D, 0x35E, count);
  method(S3D, 0x585, 0);
}

static const Gpu_Range *draw_ranges(const Gpu_Command_Draw *d, const Gpu_Memory *m) {
  CHECK(m->first_range + m->range_count <= d->range_count);
  return ranges_of(d, DRAW_BYTES) + m->first_range;
}
static const Gpu_Draw_Constant *draw_constant(const Gpu_Command_Draw *d, uint32_t i) {
  CHECK(i < d->constant_count);
  return (const Gpu_Draw_Constant *)(ranges_of(d, DRAW_BYTES) + d->range_count) + i;
}
static const Gpu_Draw_Stream *draw_stream(const Gpu_Command_Draw *d, uint32_t i) {
  CHECK(i < d->stream_count);
  return (const Gpu_Draw_Stream *)((const Gpu_Draw_Constant *)(ranges_of(d, DRAW_BYTES) + d->range_count) +
                                   d->constant_count) + i;
}
static const Gpu_Draw_Attribute *draw_attribute(const Gpu_Command_Draw *d, uint32_t i) {
  CHECK(i < d->attribute_count);
  return (const Gpu_Draw_Attribute *)(draw_stream(d, 0) + d->stream_count) + i;
}
/* In one piece, `bytes` from `offset` of the object. */
static void check_memory(const Gpu_Command_Draw *d, const Gpu_Memory *m, uint64_t offset,
                         uint32_t bytes) {
  const Gpu_Range *r = draw_ranges(d, m);
  if (m->range_count != 1 || m->size != bytes || r->guest_pa != PA + offset) {
    fprintf(stderr, "memory: %u ranges, %u bytes, at 0x%llx\n", m->range_count, m->size,
            (unsigned long long)(r->guest_pa - PA));
  }
  CHECK(m->range_count == 1 && m->size == bytes && r->size == bytes && r->guest_pa == PA + offset);
}

static void constants_at(uint64_t va, uint32_t size, uint32_t group, uint32_t value) {
  METHODS(S3D, 0x8E0, size, HI(va), LO(va));
  method(S3D, 0x904 + group * 8, value);
}

static void build_textures(void) {
  bind_engines();
  draw_state();
  METHODS(S3D, 0x557, 0xABCDEF12, 0x34567800, 77);  /* samplers; 40 bits */
  METHODS(S3D, 0x55D, 0xFFFFFF9A, 0xBCDEF000, 0xFFFFF);
  method(S3D, 0x982, 0xE2);
  draw_arrays(4, 3);
  method(S3D, 0x48D, 1);
  method(S3D, 0x982, 31);
  draw_arrays(4, 3);
  submit(0);
}

static void test_draw_textures(void) {
  run(build_textures);
  CHECK(g_reference.count == 2);
  const Gpu_Draw_Textures *t = &((const Gpu_Command_Draw *)record(0, 6))->textures;
  CHECK(t->sampler_pool == 0x1234567800 && t->sampler_last == 77 &&
        t->header_pool == 0x9ABCDEF000 && t->header_last == 0xFFFFF && t->space == SPACE &&
        t->constant_slot == 2 && t->sampler_is_header == 0 && t->reserved == 0);
  t = &((const Gpu_Command_Draw *)record(1, 6))->textures;
  CHECK(t->constant_slot == 31 && t->sampler_is_header == 1);
}

static void check_map(uint32_t index, uint64_t gpu_va, uint64_t size, uint64_t guest_pa) {
  const Gpu_Command_Map *map = record(index, 9);
  const bool is_mapped = guest_pa != 0;
  if (map->gpu_va != gpu_va || map->size != size || map->range_count != is_mapped) {
    fprintf(stderr, "map %u: 0x%llx, 0x%llx, %u ranges\n", index, (unsigned long long)map->gpu_va,
            (unsigned long long)map->size, map->range_count);
  }
  CHECK(map->space == SPACE && map->gpu_va == gpu_va && map->size == size &&
        map->range_count == is_mapped);
  CHECK(!is_mapped || (ranges_of(map, 32)->guest_pa == guest_pa && ranges_of(map, 32)->size == size));
}

static void build_one_draw(void) {
  bind_engines();
  method(S3D, 0xB2, 5); /* needs no addresses */
  draw_state();
  draw_arrays(4, 3);
  draw_arrays(4, 3);
  submit(0);
}

static void take_all(void) {
  memset(&g_reference, 0, sizeof g_reference);
  while (update(UINT32_MAX)) take_records(&g_reference);
}

static void test_maps(void) {
  g_keeps_maps = true;
  run(build_one_draw); /* also with a full ring between any two steps */
  CHECK(g_reference.count == 1 + 17 + 2);
  check_syncpoint(0, 5, 1);
  check_map(1, VA, SIZE, PA);
  for (uint32_t i = 0; i < 16; i++) {
    check_map(2 + i, SPLIT_VA + i * 0x1000, 0x1000, PA + 0x40000 - i * 0x2000);
  }
  (void)record(18, 6), (void)record(19, 6);

  /* Changes between two draws, in order: what is there now counts. */
  Gmmu *gmmu = &g_decoder.gmmu;
  const uint64_t va = SPLIT_VA + 0x100000;
  CHECK(gmmu_unmap(gmmu, SPACE, SPLIT_VA));
  CHECK_OK(gmmu_map(gmmu, SPACE, va, 0x3000, GVA));
  CHECK(gmmu_unmap(gmmu, SPACE, va));
  CHECK_OK(gmmu_map(gmmu, SPACE, va + 0x1000, 0x1000, GVA + 0x5000));
  draw_arrays(4, 0); /* draws nothing */
  submit(0);
  take_all();
  CHECK(g_reference.count == 0);
  draw_arrays(4, 3);
  submit(0);
  take_all();
  check_map(0, SPLIT_VA, 0x1000, 0);
  for (uint32_t i = 0; i < 2; i++) { /* twice the same: mapped, unmapped */
    check_map(1 + 3 * i, va, 0x1000, 0);
    check_map(2 + 3 * i, va + 0x1000, 0x1000, PA + 0x5000);
    check_map(3 + 3 * i, va + 0x2000, 0x1000, 0);
  }
  check_map(7, va + 0x1000, 0x1000, PA + 0x5000);
  CHECK(g_reference.count == 9);

  /* Guest pages that are not there, or not readable, are left out. */
  const uint64_t far = GVA + 0x10000000;
  CHECK_OK(vmm_map(g_vmm, far, PA, 0x1000, VMM_PERM_RW));
  CHECK_OK(vmm_map(g_vmm, far + 0x3000, PA + 0x3000, 0x1000, VMM_PERM_NONE));
  CHECK_OK(vmm_map(g_vmm, far + 0x4000, PA + 0x4000, 0x1000, VMM_PERM_R));
  CHECK_OK(gmmu_map(gmmu, SPACE, va + 0x10000, 0x5000, far));
  draw_arrays(4, 3);
  submit(0);
  take_all();
  CHECK(g_reference.count == 4);
  check_map(0, va + 0x10000, 0x1000, PA);
  check_map(1, va + 0x11000, 0x3000, 0);
  check_map(2, va + 0x14000, 0x1000, PA + 0x4000);
  CHECK_OK(vmm_unmap(g_vmm, far, 0x1000));
  CHECK_OK(vmm_unmap(g_vmm, far + 0x3000, 0x2000));

  /* More pieces than one record holds: the same two pages in turn. */
  const uint64_t pieces = GPU_COMMAND_MAX_RANGES + 10;
  for (uint64_t i = 0; i < pieces; i++) {
    CHECK_OK(vmm_map(g_vmm, far + i * 0x1000, PA + i % 2 * 0x2000, 0x1000, VMM_PERM_RW));
  }
  CHECK_OK(gmmu_map(gmmu, SPACE, va + 0x100000, pieces * 0x1000, far));
  draw_arrays(4, 3);
  submit(0);
  take_all();
  CHECK(g_reference.count == 3);
  const Gpu_Command_Map *first = record(0, 9), *second = record(1, 9);
  CHECK(first->range_count == GPU_COMMAND_MAX_RANGES && second->range_count == 10 &&
        first->size == GPU_COMMAND_MAX_RANGES * 0x1000ull && second->size == 10 * 0x1000 &&
        second->gpu_va == first->gpu_va + first->size);
  CHECK_OK(vmm_unmap(g_vmm, far, pieces * 0x1000));

  /* Too many changes: everything again, with the gaps. */
  gmmu_unmap_space(gmmu, SPACE);
  CHECK_OK(gmmu_map(gmmu, SPACE, VA, SIZE, GVA));
  for (uint32_t i = 0; i < GMMU_CHANGE_CAPACITY; i++) {
    CHECK_OK(gmmu_map(gmmu, SPACE, SPLIT_VA, 0x1000, GVA));
    CHECK(gmmu_unmap(gmmu, SPACE, SPLIT_VA));
  }
  draw_arrays(4, 3);
  submit(0);
  take_all();
  uint64_t next = 0;
  bool found = false;
  for (uint32_t i = 0; next < (uint64_t)1 << 40; i++) {
    const Gpu_Command_Map *map = record(i, 9);
    CHECK(map->gpu_va == next);
    next += map->size;
    found |= map->gpu_va == VA && map->size == SIZE && map->range_count == 1;
  }
  CHECK(found);
  g_keeps_maps = false;
}

static void build_draw(void) {
  bind_engines();
  draw_state();
  constants_at(VA + 0x4000, 0x10000, 0, 1 | 1u << 4);
  constants_at(SPLIT_VA + 0x800, 0x1000, 0, 1 | 17u << 4); /* two pieces */
  constants_at(VA + 0x5000, 0x100, 4, 1 | 2u << 4);
  constants_at(VA + 0x5100, 0x100, 4, 1 | 3u << 4);
  constants_at(VA + 0x5100, 0x100, 4, 0 | 3u << 4);  /* unbound again */
  constants_at(VA + 0x5200, 0x100, 4, 1 | 18u << 4); /* no such slot */
  constants_at(VA + SIZE, 0x100, 4, 1 | 5u << 4);    /* nothing there */
  constants_at(VA + SIZE - 0x80, 0x100, 4, 1 | 6u << 4); /* half of it is */
  constants_at(VA + 0x5300, 0x100, 1, 1 | 0u << 4);  /* another stage's */
  constants_at(VA + 0x5400, 0x100, 5, 1 | 0u << 4);  /* no such stage */
  draw_arrays(4, 3);
  /* The same with indices: 16 bits, from the fifth on. */
  method(S3D, 0x5F7, 5);
  method(S3D, 0x50D, (uint32_t)-7);
  method(S3D, 0x446, (uint32_t)-7);
  method(S3D, 0x586, 5);
  method(S3D, 0x5F8, 100);
  submit(0);
}

static void test_draw(void) {
  run(build_draw);
  CHECK(g_reference.count == 2);
  const Gpu_Command_Draw *d = record(0, 6);
  CHECK(d->target.layout == 1 && d->target.pitch == 256 && d->target.rows == 32 &&
        d->target.block_height_log2 == 1 && d->target.first_range == 0 &&
        d->target.range_count == 1);
  CHECK(ranges_of(d, DRAW_BYTES)->guest_pa == PA + FRAME && ranges_of(d, DRAW_BYTES)->size == 0x2000);
  CHECK(d->format == 0xD5 && d->width == 64 && d->height == 32 && d->color_mask == 15);
  CHECK(d->viewport_scale[0] == 32 && d->viewport_scale[1] == -16 && d->viewport_scale[2] == 1);
  CHECK(d->viewport_offset[0] == 32 && d->viewport_offset[1] == 16 && d->viewport_offset[2] == 0);
  CHECK(d->scissor_x == 0 && d->scissor_y == 0 && d->scissor_width == 64 && d->scissor_height == 32);
  CHECK(d->depth_clip == 1 && d->topology == 4 && d->cull == 2 && d->front_is_clockwise == 0 &&
        d->flat_takes_last == 1);
  CHECK(d->first == 0 && d->count == 3 && d->instance == 0 && d->vertex_offset == 0 &&
        d->vertex_number_offset == 0);
  CHECK(d->index_bytes == 0 && d->indices.range_count == 0 && d->indices.size == 0);
  check_memory(d, &d->programs[0], PROGRAMS + 0x100, 0x10000);
  check_memory(d, &d->programs[1], PROGRAMS + 0x8000, 0x10000);

  CHECK(d->attribute_count == 2 && draw_attribute(d, 0)->index == 0 &&
        draw_attribute(d, 1)->index == 1);
  CHECK(draw_attribute(d, 0)->value == (0x02u << 21 | 7u << 27) &&
        draw_attribute(d, 1)->value == (12u << 7 | 0x02u << 21 | 7u << 27));
  CHECK(d->stream_count == 1 && draw_stream(d, 0)->index == 0 && draw_stream(d, 0)->stride == 24);
  /* Two whole vertices, and as far as an attribute at 12 can reach. */
  check_memory(d, &draw_stream(d, 0)->memory, VERTICES, 2 * 24 + 12 + 16);

  CHECK(d->constant_count == 5);
  static const uint32_t k_stages[] = {0, 0, 1, 1, 1}, k_slots[] = {1, 17, 2, 5, 6};
  for (uint32_t i = 0; i < 5; i++) {
    CHECK(draw_constant(d, i)->stage == k_stages[i] && draw_constant(d, i)->slot == k_slots[i]);
  }
  check_memory(d, &draw_constant(d, 0)->memory, 0x4000, 0x10000);
  const Gpu_Memory *split = &draw_constant(d, 1)->memory;
  const Gpu_Range *r = draw_ranges(d, split);
  CHECK(split->range_count == 2 && split->size == 0x1000 && r[0].guest_pa == PA + 0x40800 &&
        r[0].size == 0x800 && r[1].guest_pa == PA + 0x3E000 && r[1].size == 0x800);
  check_memory(d, &draw_constant(d, 2)->memory, 0x5000, 0x100);
  CHECK(draw_constant(d, 3)->memory.range_count == 0 && draw_constant(d, 3)->memory.size == 0);
  check_memory(d, &draw_constant(d, 4)->memory, SIZE - 0x80, 0x80);
  CHECK(d->header.size == DRAW_BYTES + d->range_count * 16 + 5 * 20 + 20 + 2 * 8);
  CHECK(d->range_count == 1 + 2 + 1 + 1 + 2 + 1 + 1);

  d = record(1, 6);
  CHECK(d->topology == 5 && d->first == 0 && d->count == 100 && d->index_bytes == 2 &&
        d->vertex_offset == -7 && d->vertex_number_offset == 0);
  check_memory(d, &d->indices, INDICES + 10, 200);
  check_memory(d, &draw_stream(d, 0)->memory, VERTICES, 2400); /* any vertex can be meant */
}

#define CASE_SETTINGS 6u
typedef struct Setting {
  uint32_t method, value;
} Setting;

/* What a register does to the record's field at `offset`. */
typedef struct Field_Case {
  Setting set[CASE_SETTINGS];
  uint32_t begin;
  bool indexed;
  uint32_t offset, expected;
} Field_Case;
#define TESTS {0x54E, 1}, {0x4B3, 1}
#define FIELD(name) (uint32_t) offsetof(Gpu_Command_Draw, name)

static const Field_Case k_fields[] = {
    {{{0x204, 0xCF}}, 4, false, FIELD(format), 0xCF},
    {{{0x204, 0xFA}}, 4, false, FIELD(format), 0xFA},
    {{{0x680, 0x1011}}, 4, false, FIELD(color_mask), 1 | 2 | 8},
    {{{0x680, 0x0100}}, 4, false, FIELD(color_mask), 4},
    /* One limit after another; each cuts what is left. */
    {{{0x300, 10u | 20u << 16}}, 4, false, FIELD(scissor_x), 10},
    {{{0x300, 10u | 20u << 16}}, 4, false, FIELD(scissor_width), 20},
    {{{0x301, 5u | 90u << 16}}, 4, false, FIELD(scissor_y), 5},
    {{{0x301, 5u | 90u << 16}}, 4, false, FIELD(scissor_height), 27},
    {{{0x3FD, 11u | 20u << 16}}, 4, false, FIELD(scissor_x), 11},
    {{{0x3FE, 0u | 20u << 16}}, 4, false, FIELD(scissor_height), 20},
    {{{0x381, 12u | 20u << 16}}, 4, false, FIELD(scissor_width), 8},
    {{{0x382, 12u | 20u << 16}, {0x301, 14u | 90u << 16}}, 4, false, FIELD(scissor_height), 6},
    {{{0x381, 12u | 20u << 16}, {0x380, 0}}, 4, false, FIELD(scissor_width), 64},
    /* The clip mode: z range, none, z only. */
    {{{0x35F, 0}}, 4, false, FIELD(depth_clip), 2},
    {{{0x64F, 0x101A}}, 4, false, FIELD(depth_clip), 0},
    {{{0x64F, 5u << 11}}, 4, false, FIELD(depth_clip), 1},
    {{{0x586, 0}}, 0, false, FIELD(topology), 0},
    {{{0x586, 0}}, 1, false, FIELD(topology), 1},
    {{{0x586, 0}}, 3, false, FIELD(topology), 3},
    {{{0x586, 0}}, 5, false, FIELD(topology), 5},
    {{{0x586, 0}}, 6, false, FIELD(topology), 6},
    {{{0x648, 0x404}}, 4, false, FIELD(cull), 1},
    {{{0x648, 0x404}}, 6, false, FIELD(cull), 1},
    {{{0x646, 0}}, 4, false, FIELD(cull), 0},
    {{{0x586, 0}}, 1, false, FIELD(cull), 0}, /* only triangles have faces */
    {{{0x648, 0x408}}, 1, false, FIELD(cull), 0},
    {{{0x647, 0x900}}, 4, false, FIELD(front_is_clockwise), 1},
    {{{0x4EB, 0x10}}, 4, false, FIELD(front_is_clockwise), 1},
    {{{0x647, 0x900}, {0x4EB, 0x10}}, 4, false, FIELD(front_is_clockwise), 0},
    {{{0x5A1, 0}}, 4, false, FIELD(flat_takes_last), 0},
    {{{0x35D, 9}}, 4, false, FIELD(first), 9},
    {{{0x35D, 9}}, 4, false, FIELD(vertex_number_offset), 0},
    {{{0x35D, 9}, {0x593, 0}}, 4, false, FIELD(vertex_number_offset), (uint32_t)-9},
    {{{0x446, 4}}, 4, false, FIELD(vertex_number_offset), 4},
    {{{0x50D, 9}}, 4, false, FIELD(vertex_offset), 0},
    {{{0x35D, 9}}, 4, true, FIELD(first), 0},
    {{{0x50D, 9}}, 4, true, FIELD(vertex_offset), 9},
    {{{0x50D, 9}}, 4, true, FIELD(vertex_number_offset), (uint32_t)-9},
    {{{0x50D, 9}, {0x446, 9}}, 4, true, FIELD(vertex_number_offset), 0},
    {{{0x5F6, 0}}, 4, true, FIELD(index_bytes), 1},
    {{{0x5F6, 2}}, 4, true, FIELD(index_bytes), 4},
    {{{0x5F6, 2}}, 4, true, FIELD(indices.size), 12},
    {{{0x5F7, 0x7FD}}, 4, true, FIELD(indices.size), 6}, /* the last three there are */
    {{{0x202, 0x3FFFC}, {0x203, 1}, {0x205, 1u << 12}}, 4, false, FIELD(width), 0xFFFF},
    {{{0x202, 4}, {0x203, 0xFFFF}, {0x205, 1u << 12}}, 4, false, FIELD(height), 0xFFFF},
    /* State that does not matter for this draw. */
    {{{0x4B3, 1}, {0x4E0, 1}}, 4, false, FIELD(count), 3}, /* depth test without a target */
    {{{0x54E, 1}}, 4, false, FIELD(count), 3},             /* and the other way around */
    {{{0x591, 1}}, 4, false, FIELD(count), 3},             /* restart without indices */
    {{{0x59B, 1}, {0x4EC, 0x40000000}, {0x546, 0x40000000}}, 4, false, FIELD(count), 3},
    {{{0x5A3, 1}, {0x36B, 0x1B01}, {0x44F, 1}}, 1, false, FIELD(count), 3},
    {{{0x286, 0x6420}}, 4, false, FIELD(count), 3},
    {{{0x556, 1}}, 4, false, FIELD(count), 3},
    {{{0x36B, 0}, {0x36C, 0}}, 4, false, FIELD(count), 3}, /* never set */
    /* Depth. A target that is not tested is named too. */
    {{{0x4C3, 2}}, 4, false, FIELD(depth.format), 0},
    {{{0x4B3, 1}, {0x4BA, 1}}, 4, false, FIELD(depth.format), 0},
    {{{0x54E, 1}}, 4, false, FIELD(depth.format), 0x0A},
    {{{0x54E, 1}, {0x4BA, 1}}, 4, false, FIELD(depth.compare), 0},
    {{{0x54E, 1}, {0x4BA, 1}}, 4, false, FIELD(depth.write), 0},
    {{{0x54E, 1}}, 4, false, FIELD(depth.surface.layout), 1},
    {{{0x54E, 1}}, 4, false, FIELD(depth.surface.pitch), 320},
    {{{0x54E, 1}}, 4, false, FIELD(depth.surface.rows), 48},
    {{{0x54E, 1}}, 4, false, FIELD(depth.surface.block_height_log2), 1},
    {{{0x54E, 1}}, 4, false, FIELD(depth.surface.first_range), 1},
    {{{0x54E, 1}}, 4, false, FIELD(depth.surface.range_count), 1},
    {{{0x54E, 1}}, 4, false, FIELD(programs[0].first_range), 2},
    {{TESTS, {0x4BA, 1}}, 4, false, FIELD(depth.write), 1},
    {{TESTS}, 4, false, FIELD(depth.write), 0},
    {{TESTS, {0x4BA, 1}, {0x680, 0}}, 4, false, FIELD(color_mask), 0},
    {{TESTS, {0x4BA, 1}, {0x680, 0}}, 4, false, FIELD(depth.compare), 2},
    {{TESTS, {0x4C3, 1}}, 4, false, FIELD(depth.compare), 1},
    {{TESTS, {0x4C3, 0x200}}, 4, false, FIELD(depth.compare), 1},
    {{TESTS, {0x4C3, 2}}, 4, false, FIELD(depth.compare), 2},
    {{TESTS, {0x4C3, 0x201}}, 4, false, FIELD(depth.compare), 2},
    {{TESTS, {0x4C3, 3}}, 4, false, FIELD(depth.compare), 3},
    {{TESTS, {0x4C3, 0x202}}, 4, false, FIELD(depth.compare), 3},
    {{TESTS, {0x4C3, 4}}, 4, false, FIELD(depth.compare), 4},
    {{TESTS, {0x4C3, 0x203}}, 4, false, FIELD(depth.compare), 4},
    {{TESTS, {0x4C3, 5}}, 4, false, FIELD(depth.compare), 5},
    {{TESTS, {0x4C3, 0x204}}, 4, false, FIELD(depth.compare), 5},
    {{TESTS, {0x4C3, 6}}, 4, false, FIELD(depth.compare), 6},
    {{TESTS, {0x4C3, 0x205}}, 4, false, FIELD(depth.compare), 6},
    {{TESTS, {0x4C3, 7}}, 4, false, FIELD(depth.compare), 7},
    {{TESTS, {0x4C3, 0x206}}, 4, false, FIELD(depth.compare), 7},
    {{TESTS, {0x4C3, 8}}, 4, false, FIELD(depth.compare), 8},
    {{TESTS, {0x4C3, 0x207}}, 4, false, FIELD(depth.compare), 8},
    /* Ranges: a part, reversed, OpenGL's, off by rounding, limits swapped. */
    {{TESTS, {0x282, 0x3F000000}, {0x285, 0x3E800000}}, 4, false, FIELD(depth.compare), 2},
    {{TESTS, {0x282, 0xBF800000}, {0x285, 0x3F800000}}, 4, false, FIELD(depth.compare), 2},
    {{TESTS, {0x35F, 0}, {0x282, 0x3F000000}, {0x285, 0x3F000000}}, 4, false,
     FIELD(depth.compare), 2},
    {{TESTS, {0x282, 0x3F800001}, {0x303, 0x3F7FFFFF}}, 4, false, FIELD(depth.compare), 2},
    {{TESTS, {0x302, 0x3F800000}, {0x303, 0}}, 4, false, FIELD(depth.compare), 2},
    /* Without a test none of this matters, nor what cannot be named. */
    {{{0x54E, 1}, {0x4C3, 0}, {0x66F, 1}, {0x372, 1}, {0x64F, 0x101A}, {0x282, 0x40000000}}, 4,
     false, FIELD(depth.format), 0x0A},
    {{{0x54E, 1}, {0x3FA, 0x14}}, 4, false, FIELD(depth.format), 0},
    {{{0x54E, 1}, {0x3FA, 0x14}}, 4, false, FIELD(programs[0].first_range), 1},
    {{{0x54E, 1}, {0x48A, 63}}, 4, false, FIELD(depth.format), 0},
    {{{0x54E, 1}, {0x48B, 31}}, 4, false, FIELD(depth.format), 0},
    {{{0x54E, 1}, {0x48C, 1u << 16 | 1}}, 4, false, FIELD(depth.format), 0},
    /* Bias of other topologies. */
    {{TESTS, {0x370, 1}, {0x371, 1}}, 4, false, FIELD(depth.compare), 2},
    {{TESTS, {0x370, 1}, {0x372, 1}}, 1, false, FIELD(depth.compare), 2},
    {{TESTS, {0x371, 1}, {0x372, 1}}, 0, false, FIELD(depth.compare), 2},
    /* Eight targets, seven of them off; and the first one elsewhere. */
    {{{0x487, 8 | 076543210u << 4}}, 4, false, FIELD(count), 3},
    {{{0x487, 1 | 1u << 4}, {0x214, 0xCF}, {0x212, 16}}, 4, false, FIELD(format), 0xCF},
};
#define FIELD_COUNT ((uint32_t)(sizeof k_fields / sizeof k_fields[0]))

static void other_target(void) { target(1, VA + 0x18000, 16, 32, 0, 1u << 12, 0x8000, 0); }

static void build_fields(void) {
  bind_engines();
  other_target();
  for (uint32_t i = 0; i < FIELD_COUNT; i++) {
    draw_state();
    method(S3D, 0x212, 64 * 4);
    method(S3D, 0x586, k_fields[i].begin);
    for (uint32_t s = 0; s < CASE_SETTINGS && k_fields[i].set[s].method; s++) {
      if (k_fields[i].set[s].method == 0x586) continue;
      method(S3D, k_fields[i].set[s].method, k_fields[i].set[s].value);
    }
    if (k_fields[i].set[0].method == 0x487 && k_fields[i].set[1].method) method(S3D, 0x212, 256);
    method(S3D, k_fields[i].indexed ? 0x5F8 : 0x35E, 3);
  }
  submit(0);
}

static void test_draw_fields(void) {
  run(build_fields);
  CHECK(g_reference.count == FIELD_COUNT);
  for (uint32_t i = 0; i < FIELD_COUNT; i++) {
    const uint8_t *d = record(i, 6);
    uint32_t value;
    memcpy(&value, d + k_fields[i].offset, 4);
    if (value != k_fields[i].expected) {
      fprintf(stderr, "field case %u (method 0x%x): 0x%x\n", i, k_fields[i].set[0].method, value);
    }
    CHECK(value == k_fields[i].expected);
  }
  CHECK(g_decoder.channels[0].logged == 0);
}

/* Draws that leave no record. `logged`: because of something missing, and not
 * because there is nothing to see. */
typedef struct Skip_Case {
  const char *name;
  Setting set[CASE_SETTINGS];
  uint32_t begin;
  bool indexed;
  bool logged;
} Skip_Case;

#define BLENDS(operation, source, destination) \
  {0x4D8, 1}, {0x4D0, operation}, {0x4D1, source}, {0x4D2, destination}
static const Skip_Case k_skips[] = {
    {"blending, nothing set", {{0x4D8, 1}}, 4, false, true},
    {"blend: operation 6", {BLENDS(6, 2, 2)}, 4, false, true},
    {"blend: operation 0x8009", {BLENDS(0x8009, 2, 2)}, 4, false, true},
    {"blend: factor 0", {BLENDS(1, 0, 2)}, 4, false, true},
    {"blend: two sources", {BLENDS(1, 2, 0x10)}, 4, false, true},
    {"blend: two sources, OpenGL's", {BLENDS(1, 0xC900, 2)}, 4, false, true},
    {"blend: factor 12", {BLENDS(1, 12, 2)}, 4, false, true},
    {"blend: factor 13", {BLENDS(1, 2, 13)}, 4, false, true},
    {"blend: factor 0x42FF", {BLENDS(1, 0x42FF, 2)}, 4, false, true},
    {"blend: factor 0x4309", {BLENDS(1, 2, 0x4309)}, 4, false, true},
    {"blend: factor 0xC005", {BLENDS(1, 0xC005, 2)}, 4, false, true},
    {"blend: alpha operation", {BLENDS(1, 2, 2), {0x4CF, 1}, {0x4D3, 9}}, 4, false, true},
    {"blend: alpha factor", {BLENDS(1, 2, 2), {0x4CF, 1}, {0x4D3, 1}}, 4, false, true},
    {"blend: advanced", {BLENDS(1, 2, 2), {0x374, 1}}, 4, false, true},
    {"alpha test", {{0x4BB, 1}}, 4, false, true},
    {"logic operation", {{0x671, 1}}, 4, false, true},
    {"samples", {{0x574, 2}}, 4, false, true},
    {"alpha to coverage", {{0x54F, 1}}, 4, false, true},
    {"window clip", {{0x653, 1}}, 4, false, true},
    {"condition", {{0x556, 2}}, 4, false, true},
    {"condition: equal", {{0x556, 4}}, 4, false, true},
    {"separate topology", {{0x652, 1}}, 4, false, true},
    {"lower left", {{0x4EB, 0x01}}, 4, false, true},
    {"swizzle", {{0x286, 0x6421}}, 4, false, true},
    {"restart", {{0x591, 1}}, 4, true, true},
    {"lines for polygons", {{0x36B, 0x1B01}}, 4, false, true},
    {"points for back faces", {{0x36C, 0x1B00}}, 5, false, true},
    {"polygon stipple", {{0x5A3, 1}}, 4, false, true},
    {"rectangles", {{0x44F, 2}}, 4, false, true},
    {"line stipple", {{0x59B, 1}}, 1, false, true},
    {"wide lines", {{0x4EC, 0x40000000}}, 3, false, true},
    {"large points", {{0x546, 0x40000000}}, 0, false, true},
    {"line loop", {{0}}, 2, false, true},
    {"points for back faces of a fan", {{0x36C, 0x1B00}}, 6, false, true},
    {"quads", {{0}}, 7, false, true},
    {"patches", {{0}}, 14, true, true},
    {"no transform", {{0x64B, 0}}, 4, false, true},
    {"depth: 16 bits", {TESTS, {0x3FA, 0x13}}, 4, false, true},
    {"depth: 24 bits", {TESTS, {0x3FA, 0x16}}, 4, false, true},
    {"depth: narrow", {TESTS, {0x48A, 63}}, 4, false, true},
    {"depth: low", {TESTS, {0x48B, 31}}, 4, false, true},
    {"depth: wide", {TESTS, {0x48A, 0x10000}}, 4, false, true},
    {"depth: 3D", {TESTS, {0x48C, 1u << 16 | 1}}, 4, false, true},
    {"depth: not mapped", {TESTS, {0x3F9, LO(VA + SIZE - 0x1000)}}, 4, false, true},
    {"depth: comparison 0", {TESTS, {0x4C3, 0}}, 4, false, true},
    {"depth: comparison 9", {TESTS, {0x4C3, 9}}, 4, false, true},
    {"depth: comparison 0x1FF", {TESTS, {0x4C3, 0x1FF}}, 4, false, true},
    {"depth: comparison 0x208", {TESTS, {0x4C3, 0x208}}, 4, false, true},
    {"depth: bounds", {TESTS, {0x66F, 1}}, 4, false, true},
    {"depth: bias", {TESTS, {0x372, 1}}, 4, false, true},
    {"depth: bias of lines", {TESTS, {0x371, 1}}, 1, false, true},
    {"depth: bias of points", {TESTS, {0x370, 1}}, 0, false, true},
    {"depth: clamping", {TESTS, {0x64F, 0x101A}}, 4, false, true},
    {"depth: range above 1", {TESTS, {0x282, 0x40000000}}, 4, false, true},
    {"depth: range below 0", {TESTS, {0x285, 0xBE800000}}, 4, false, true},
    {"depth: range below 0, OpenGL's", {TESTS, {0x35F, 0}}, 4, false, true},
    {"depth: range not a number", {TESTS, {0x282, 0x7FC00000}}, 4, false, true},
    {"depth: near limit", {TESTS, {0x302, 0x3A800000}}, 4, false, true},
    {"depth: far limit", {TESTS, {0x303, 0x3F000000}}, 4, false, true},
    {"depth: limit not a number", {TESTS, {0x303, 0x7FC00000}}, 4, false, true},
    {"depth: no color target", {TESTS, {0x4BA, 1}, {0x487, 0}}, 4, false, true},
    {"stencil test", {{0x54E, 1}, {0x4E0, 1}}, 4, false, true},
    {"first vertex program", {{0x800, 1}}, 4, false, true},
    {"tessellation", {{0x820, 1}}, 4, false, true},
    {"tessellation evaluation", {{0x830, 1}}, 4, false, true},
    {"geometry", {{0x840, 1}}, 4, false, true},
    {"no vertex program", {{0x810, 0x10}}, 4, false, true},
    {"no fragment program", {{0x850, 0x50}}, 4, false, true},
    {"clip mode", {{0x64F, 0}}, 4, false, true},
    {"clip mode, one side", {{0x64F, 1u << 3}}, 4, false, true},
    {"no target", {{0x487, 0}}, 4, false, true},
    {"target off", {{0x204, 0}}, 4, false, true},
    {"two targets", {{0x487, 2 | 076543210u << 4}, {0x214, 0xD5}}, 4, false, true},
    {"second output only", {{0x487, 2 | 1u << 7}, {0x204, 0}, {0x214, 0xD5}}, 4, false, true},
    {"565", {{0x204, 0xE8}}, 4, false, true},
    {"unknown format", {{0x204, 0xCA}}, 4, false, true},
    {"wide target", {{0x202, 0x40000}, {0x203, 1}, {0x205, 1u << 12}}, 4, false, true},
    {"high target", {{0x202, 4}, {0x203, 0x10000}, {0x205, 1u << 12}}, 4, false, true},
    {"target not mapped", {{0x201, LO(VA + SIZE - 0x1000)}}, 4, false, true},
    {"deep blocks", {{0x205, 1u << 8}}, 4, false, true},
    {"vertex program not mapped", {{0x811, SIZE}}, 4, false, true},
    {"fragment program not mapped", {{0x851, SIZE}}, 4, false, true},
    {"per instance", {{0x620, 1}}, 4, false, true},
    {"per instance, stream 1", {{0x621, 1}, {0x704, 1u << 12}, {0x45A, 1 | 0x12u << 21}}, 4, false,
     true},
    {"index size", {{0x5F6, 3}}, 4, true, true},
    {"past the indices", {{0x5F7, 0x7FE}}, 4, true, true},
    {"no indices", {{0x5F5, LO(VA + INDICES - 1)}}, 4, true, true},
    {"indices not mapped", {{0x5F3, LO(VA + SIZE)}, {0x5F5, LO(VA + SIZE + 0xFFF)}}, 4, true, true},
    {"indices half mapped", {{0x5F3, LO(VA + SIZE - 4)}, {0x5F5, LO(VA + SIZE + 0xFFF)}}, 4, true,
     true},
    {"raster off", {{0xDF, 0}, {0x4D8, 1}}, 4, false, false},
    {"no channels", {{0x680, 0}, {0x4D8, 1}}, 4, false, false},
    {"no channels, depth read", {TESTS, {0x680, 0}}, 4, false, false},
    {"no channels, depth not tested", {{0x54E, 1}, {0x4BA, 1}, {0x680, 0}}, 4, false, false},
    {"no channels, no depth", {{0x4B3, 1}, {0x4BA, 1}, {0x680, 0}}, 4, false, false},
    {"all culled", {{0x648, 0x408}}, 4, false, false},
    {"viewport empty", {{0x300, 64}}, 4, false, false},
    {"clip empty", {{0x3FE, 0}}, 4, false, false},
    {"scissor empty", {{0x381, 20u | 20u << 16}}, 4, false, false},
    {"scissor outside", {{0x382, 32u | 40u << 16}}, 4, false, false},
};
#define SKIP_COUNT ((uint32_t)(sizeof k_skips / sizeof k_skips[0]))
static const Skip_Case *g_skip;

static void build_skip(void) {
  bind_engines();
  other_target();
  draw_state();
  for (uint32_t s = 0; s < CASE_SETTINGS && g_skip->set[s].method; s++) {
    method(S3D, g_skip->set[s].method, g_skip->set[s].value);
  }
  method(S3D, 0x586, g_skip->begin);
  method(S3D, g_skip->indexed ? 0x5F8 : 0x35E, 3);
  submit(0);
}

static void test_draw_skips(void) {
  uint64_t reasons = 0;
  for (uint32_t i = 0; i < SKIP_COUNT; i++) {
    g_skip = &k_skips[i];
    run(build_skip);
    const uint64_t logged = g_decoder.channels[0].logged;
    if (g_reference.count != 0 || (logged != 0) != g_skip->logged || (logged & (logged - 1)) != 0) {
      fprintf(stderr, "%s: %u records, logged 0x%llx\n", g_skip->name, g_reference.count,
              (unsigned long long)logged);
    }
    CHECK(g_reference.count == 0 && (logged != 0) == g_skip->logged);
    CHECK((logged & (logged - 1)) == 0); /* one reason */
    CHECK(!g_decoder.unsettled);
    reasons |= logged;
  }
  /* One bit for each register that is looked at, eleven for all the rest. */
  uint32_t reason_count = 0;
  for (; reasons; reasons &= reasons - 1) reason_count++;
  CHECK(reason_count == 17 + 11);
}

/* Every number that a blend register takes, and what it is in the record. */
static const Setting k_operations[] = {
    {1, 1},      {2, 2},      {3, 3},      {4, 4},      {5, 5},
    {0x8006, 1}, {0x800A, 2}, {0x800B, 3}, {0x8007, 4}, {0x8008, 5},
};
static const Setting k_factors[] = {
    {1, 1},       {2, 2},       {3, 3},       {4, 4},       {5, 5},       {6, 6},
    {7, 7},       {8, 8},       {9, 9},       {10, 10},     {11, 11},     {14, 12},
    {15, 13},     {0x4000, 1},  {0x4001, 2},  {0x4300, 3},  {0x4301, 4},  {0x4302, 5},
    {0x4303, 6},  {0x4304, 7},  {0x4305, 8},  {0x4306, 9},  {0x4307, 10}, {0x4308, 11},
    {0xC001, 12}, {0xC002, 13}, {0xC003, 14}, {0xC004, 15},
};
#define OPERATIONS ((uint32_t)(sizeof k_operations / sizeof k_operations[0]))
#define FACTORS ((uint32_t)(sizeof k_factors / sizeof k_factors[0]))
/* The one `by` places after `i` in the table of factors. */
#define FACTOR(i, by) k_factors[((i) + (by)) % FACTORS]

static void build_blends(void) {
  bind_engines();
  draw_state();
  draw_arrays(4, 3); /* off */
  METHODS(S3D, 0x4C7, F(0.25f), F(0.5f), F(0.75f), F(1));
  method(S3D, 0x4D8, 1);
  /* Shared functions: each operation, then each factor in each place. */
  method(S3D, 0x4CF, 1);
  METHODS(S3D, 0x4D0, 1, 1, 1, 1, 1);
  method(S3D, 0x4D6, 1);
  for (uint32_t i = 0; i < OPERATIONS; i++) {
    method(S3D, 0x4D0, k_operations[i].method);
    method(S3D, 0x4D3, k_operations[(i + 1) % OPERATIONS].method);
    draw_arrays(4, 3);
  }
  method(S3D, 0x4D0, 1);
  method(S3D, 0x4D3, 1);
  for (uint32_t i = 0; i < FACTORS; i++) {
    method(S3D, 0x4D1, FACTOR(i, 0).method);
    method(S3D, 0x4D2, FACTOR(i, 1).method);
    method(S3D, 0x4D4, FACTOR(i, 2).method);
    method(S3D, 0x4D6, FACTOR(i, 3).method);
    draw_arrays(4, 3);
  }
  /* As deko3d has it: a function per target, and nothing said about alpha. */
  METHODS(S3D, 0x4D0, 2, 3, 4, 3, 7);
  method(S3D, 0x4D6, 8);
  method(S3D, 0x4B9, 1);
  METHODS(S3D, 0x781, 0x8006, 0x4302, 0x4303, 0x800A, 0x4001, 0x4000);
  METHODS(S3D, 0x788, 0, 9, 9, 9, 9, 9, 9); /* another target's */
  draw_arrays(4, 3);
  method(S3D, 0x780, 0);
  draw_arrays(4, 3);
  method(S3D, 0x4B9, 0);
  draw_arrays(4, 3);
  method(S3D, 0x4CF, 0); /* what alpha has then does not matter */
  METHODS(S3D, 0x4D3, 77, 77);
  draw_arrays(4, 3);
  METHODS(S3D, 0x4D0, 4, 77, 0); /* nor what the factors of a minimum are */
  draw_arrays(4, 3);
  method(S3D, 0x4D9, 1); /* another target's switch */
  method(S3D, 0x4D8, 0);
  method(S3D, 0x374, 1);
  draw_arrays(4, 3);
  method(S3D, 0x4D8, 1); /* no color is written, only depth */
  method(S3D, 0x680, 0);
  method(S3D, 0x54E, 1);
  METHODS(S3D, 0x4B3, 1);
  METHODS(S3D, 0x4BA, 1);
  draw_arrays(4, 3);
  submit(0);
}

static bool is_function(const Gpu_Draw_Blend_Function *f, uint32_t operation, uint32_t source,
                        uint32_t destination) {
  return f->operation == operation && f->source == source && f->destination == destination;
}

static void test_blends(void) {
  static const Gpu_Draw_Blend k_none;
  run(build_blends);
  CHECK(g_reference.count == 1 + OPERATIONS + FACTORS + 7 && g_decoder.channels[0].logged == 0);
#define BLEND(i) (&((const Gpu_Command_Draw *)record(i, 6))->blend)
  CHECK(memcmp(BLEND(0), &k_none, sizeof k_none) == 0);
  for (uint32_t i = 0; i < OPERATIONS; i++) {
    const uint32_t color = k_operations[i].value, alpha = k_operations[(i + 1) % OPERATIONS].value;
    const Gpu_Draw_Blend *b = BLEND(1 + i);
    CHECK(is_function(&b->color, color, color > 3 ? 2 : 1, color > 3 ? 2 : 1));
    CHECK(is_function(&b->alpha, alpha, alpha > 3 ? 2 : 1, alpha > 3 ? 2 : 1));
    CHECK(memcmp(b->constant, k_none.constant, sizeof b->constant) == 0);
  }
  static const float k_constant[4] = {0.25f, 0.5f, 0.75f, 1.0f};
  for (uint32_t i = 0; i < FACTORS; i++) {
    const Gpu_Draw_Blend *b = BLEND(1 + OPERATIONS + i);
    CHECK(is_function(&b->color, 1, FACTOR(i, 0).value, FACTOR(i, 1).value));
    CHECK(is_function(&b->alpha, 1, FACTOR(i, 2).value, FACTOR(i, 3).value));
    bool uses = false;
    for (uint32_t k = 0; k < 4; k++) uses |= FACTOR(i, k).value >= 12;
    CHECK(memcmp(b->constant, uses ? k_constant : k_none.constant, sizeof k_constant) == 0);
  }
  const uint32_t next = 1 + OPERATIONS + FACTORS;
  CHECK(is_function(&BLEND(next)->color, 1, 5, 6) && is_function(&BLEND(next)->alpha, 2, 2, 1));
  CHECK(is_function(&BLEND(next + 1)->color, 1, 5, 6) &&
        is_function(&BLEND(next + 1)->alpha, 1, 5, 6));
  CHECK(is_function(&BLEND(next + 2)->color, 2, 3, 4) &&
        is_function(&BLEND(next + 2)->alpha, 3, 7, 8));
  CHECK(is_function(&BLEND(next + 3)->color, 2, 3, 4) &&
        is_function(&BLEND(next + 3)->alpha, 2, 3, 4));
  CHECK(is_function(&BLEND(next + 4)->color, 4, 2, 2) &&
        is_function(&BLEND(next + 4)->alpha, 4, 2, 2));
  for (uint32_t i = 5; i < 7; i++) CHECK(memcmp(BLEND(next + i), &k_none, sizeof k_none) == 0);
#undef BLEND
}

static void build_odd_draws(void) {
  bind_engines();
  draw_state();
  draw_arrays(4, 0); /* nothing */
  method(S3D, 0x485, 0x40030000); /* draws in one method */
  method(S3D, 0x5FE, 0x40030000);
  /* A stream that is off, one that is empty as deko3d binds it, one not
   * mapped, one cut by its limit, and stream 31. */
  METHODS(S3D, 0x458, 1 | 0x12u << 21 | 7u << 27, 2 | 0x12u << 21 | 7u << 27,
          3 | 0x12u << 21 | 7u << 27, 0 | 0x12u << 21 | 7u << 27);
  method(S3D, 0x477, 31 | 0x3FFFu << 7 | 0x0Au << 21 | 2u << 27 | 1u << 31);
  METHODS(S3D, 0x704, 16, HI(VA), LO(VA), 0);
  METHODS(S3D, 0x708, 16 | 1u << 12, 0, 0x1000, 0);
  METHODS(S3D, 0x70C, 16 | 1u << 12, HI(VA), LO(VA + SIZE), 0);
  METHODS(S3D, 0x77C, 0xFFF | 1u << 12, HI(VA), LO(VA + 0x100), 0);
  METHODS(S3D, 0x7C2, HI(VA), LO(VA + 0xFFF), 0, 0xFFF, HI(VA), LO(VA + SIZE + 0xFFF));
  METHODS(S3D, 0x7FE, 0xFF, 0xFFFFFFFF);
  METHODS(S3D, 0x7C0, HI(VA), LO(VA + VERTICES + 40));
  draw_arrays(4, 3);
  /* A pitch target, its layer, and vertices from the third on. */
  target(0, VA + 0x20000, 512, 32, 0xD6, 1u << 12, 0x4000, 2);
  method(S3D, 0x35D, 2);
  METHODS(S3D, 0x7C0, HI(VA), LO(VA + SIZE));
  draw_arrays(4, 1);
  method(S3D, 0x586, 4);
  method(S3D, 0x5F8, 3); /* all up to the limit, as far as it is mapped */
  submit(0);
}

static void test_odd_draws(void) {
  run(build_odd_draws);
  CHECK(g_reference.count == 3);
  const Gpu_Command_Draw *d = record(0, 6);
  CHECK(d->attribute_count == 5 && d->stream_count == 5);
  CHECK(draw_attribute(d, 4)->index == 31 && draw_attribute(d, 4)->value >> 31 == 1);
  for (uint32_t i = 0; i < 5; i++) CHECK(draw_stream(d, i)->index == (i < 4 ? i : 31));
  check_memory(d, &draw_stream(d, 0)->memory, VERTICES, 41);
  for (uint32_t i = 1; i < 4; i++) {
    CHECK(draw_stream(d, i)->memory.range_count == 0 && draw_stream(d, i)->memory.size == 0);
  }
  CHECK(draw_stream(d, 4)->stride == 0xFFF);
  check_memory(d, &draw_stream(d, 4)->memory, 0x100, 2 * 0xFFF + 0x3FFF + 16);
  d = record(1, 6);
  CHECK(d->target.layout == 0 && d->target.pitch == 512 && d->width == 128 && d->height == 32 &&
        d->format == 0xD6);
  CHECK(ranges_of(d, DRAW_BYTES)->guest_pa == PA + 0x28000 && ranges_of(d, DRAW_BYTES)->size == 32 * 512);
  CHECK(d->scissor_width == 64 && d->first == 2 && d->count == 1);
  check_memory(d, &draw_stream(d, 0)->memory, VERTICES, 2 * 24 + 16);
  d = record(2, 6);
  check_memory(d, &draw_stream(d, 0)->memory, VERTICES, SIZE - VERTICES);
  check_memory(d, &draw_stream(d, 4)->memory, 0x100, SIZE - 0x100);
}

/* Buffers whose pages are all apart: a draw that needs more pieces than a
 * record can hold is not recorded with a part missing. */
#define PIECES 3000u
#define PIECES_VA ((uint64_t)0x1400000000)
static void test_draw_in_pieces(void) {
  for (uint32_t streams = 2; streams <= 3; streams++) {
    restart();
    for (uint32_t i = 0; i < PIECES; i++) {
      CHECK_OK(gmmu_map(&g_decoder.gmmu, SPACE, PIECES_VA + i * 0x1000u, 0x1000,
                        GVA + 0x40000 + i % 2 * 0x2000u));
    }
    bind_engines();
    draw_state();
    for (uint32_t i = 0; i < 3; i++) {
      method(S3D, 0x458 + i, i < streams ? i | 0x12u << 21 | 7u << 27 : 1u << 6);
      METHODS(S3D, 0x700 + i * 4, 16 | 1u << 12, HI(PIECES_VA), LO(PIECES_VA));
      METHODS(S3D, 0x7C0 + i * 2, HI(PIECES_VA), LO(PIECES_VA + PIECES * 0x1000u - 1));
    }
    method(S3D, 0x586, 4);
    method(S3D, 0x5F8, 3);
    submit(0);
    CHECK(update(UINT32_MAX));
    memset(&g_reference, 0, sizeof g_reference);
    take_records(&g_reference);
    CHECK(g_reference.count == (streams == 2 ? 1u : 0u));
    CHECK(!gpu_decoder_has_work(&g_decoder)); /* skipped, not offered again */
    if (streams == 3) continue;
    const Gpu_Command_Draw *d = record(0, 6);
    CHECK(draw_stream(d, 1)->memory.range_count == PIECES && d->range_count == 2 * PIECES + 4);
    CHECK(draw_ranges(d, &draw_stream(d, 1)->memory)[PIECES - 1].guest_pa == PA + 0x42000);
  }
}

/* deko3d's macro for dkCmdBufDraw (deko3d, draw.mme): one BEGIN and END for
 * each instance. Parameters: topology, vertices, instances, first vertex,
 * first instance. */
static void build_draw_macro(void) {
  bind_engines();
  draw_state();
#define TO(r) (0x10u | (uint32_t)(r) << 8)
#define EXIT 0x80u
  static const uint32_t k_draw[] = {
      NEXT_PARAMETER(6),
      TO(2) | 1u << 14 | 1u,                        /* r2 = 1 */
      NEXT_PARAMETER(7),
      0x61u | 0x35Du << 14,                         /* address, and send a parameter there */
      EXIT | 0x17u | 7u << 11 | 2u << 14,           /* without instances: the end */
      0x51u | 5u << 8 | 0x50Eu << 14,               /* address, and a parameter into r5 */
      0x07u | 5u << 11 | 2u << 14,
      SEND_REGISTER(5),
      SEND_TO(0x586), SEND_REGISTER(1),             /* the loop */
      SEND_TO(0x35E), SEND_REGISTER(6),
      0x71u | 0x585u << 14,                         /* address, and send 0 there */
      TO(7) | 7u << 11 | 0x3FFFFu << 14 | 1u,       /* r7 -= 1 */
      EXIT | 0x17u | 7u << 11 | 0x3FFFAu << 14,
      TO(1) | 1u << 11 | 2u << 14 | 2u << 22 | 26u << 27 | 0x2u, /* the next instance */
  };
#undef TO
#undef EXIT
  load_macro(3, 0x20, sizeof k_draw / 4, k_draw);
  call(3, 5, (const uint32_t[]){4, 6, 3, 30, 0});
  call(3, 5, (const uint32_t[]){5, 4, 0, 10, 0}); /* no instance */
  call(3, 5, (const uint32_t[]){5, 4, 1, 10, 9});
  draw_arrays(5 | 2u << 26, 4); /* the same instance once more */
  draw_arrays(5 | 1u << 26, 4);
  draw_arrays(5 | 2u << 26, 4);
  submit(0);
}

static void test_draw_macro(void) {
  run(build_draw_macro);
  CHECK(g_reference.count == 7);
  static const uint32_t k_expected[7][4] = {/* topology, first, count, instance */
                                            {4, 30, 6, 0}, {4, 30, 6, 1}, {4, 30, 6, 2},
                                            {5, 10, 4, 0}, {5, 10, 4, 0}, {5, 10, 4, 1},
                                            {5, 10, 4, 1}};
  for (uint32_t i = 0; i < 7; i++) {
    const Gpu_Command_Draw *d = record(i, 6);
    CHECK(d->topology == k_expected[i][0] && d->first == k_expected[i][1] &&
          d->count == k_expected[i][2] && d->instance == k_expected[i][3]);
  }
}

/* A barrier, only if something drawn has no fence or semaphore behind it. */
static void test_settle(void) {
  for (uint32_t how = 0; how < 3; how++) {
    restart();
    CHECK(gpu_decoder_settle(&g_decoder) && gpu_ring_is_empty());
    bind_engines();
    draw_state();
    draw_arrays(4, 3);
    if (how == 1) method(S3D, 0xB2, 5);
    if (how == 2) METHODS(S3D, 0x6C0, HI(VA), LO(VA), 13, 0);
    if (how == 0) METHODS(S3D, 0x674, 0x3C); /* no fence */
    submit(0);
    CHECK(update(UINT32_MAX));
    fill_ring();
    CHECK(gpu_decoder_settle(&g_decoder) == (how != 0));
    gpu_ring_reset();
    CHECK(gpu_decoder_settle(&g_decoder));
    memset(&g_reference, 0, sizeof g_reference);
    take_records(&g_reference);
    CHECK(g_reference.count == (how == 0 ? 1u : 0u));
    if (how == 0) CHECK(((const Gpu_Command_Header *)record(0, 7))->size == 8);
    CHECK(gpu_decoder_settle(&g_decoder) && gpu_ring_is_empty());
  }
}

static void build_headers(void) {
  /* Methods split over segments, headers that mean nothing, a segment that
   * ends early, and engines: none bound, unknown, drawing, dispatching. */
  method(S3D, 0xB2, 5); /* nothing is bound */
  method(S3D, 0, 0xFFFF);
  method(S3D, 0xB2, 5);
  bind_engines();
  method(S3D, 0x586, 0);
  method(SCOMPUTE, 0xAF, 0);
  method(S2D, 0x237, 0);
  method(SCOMPUTE, 0xB2, 5); /* not a syncpoint there */
  method(SCOPY, 0xE00, 5);   /* no macros there */
  word(0xC0000000);
  word(0x20010000 | 0xB2);
  submit(0);
  word(6);
  word(0x800700B2); /* immediate */
  word(0xE0000000);
  method(S3D, 0xB2, 8);
  submit(0);
  for (uint32_t i = 0; i < 700; i++) word(0); /* more than is read at a time */
  method(S3D, 0xB2, 9);
  submit(0);
}

static void test_headers(void) {
  run(build_headers);
  CHECK(g_reference.count == 3);
  check_syncpoint(0, 6, 1);
  check_syncpoint(1, 7, 1);
  check_syncpoint(2, 9, 1);
}

/* Whatever the words are, the decoder comes to an end, and what it writes
 * names only the guest memory that is mapped. */
static void test_noise(void) {
  uint32_t random = 7;
  uint32_t draws = 0;
  for (uint32_t pass = 0; pass < 500; pass++) {
    restart();
    bind_engines();
    draw_state();
    METHODS(S3D, 0x3FD, span(0, 0xFFFF), span(0, 0xFFFF));
    for (uint32_t i = 0; i < 400; i++) {
      random = random * 1664525u + 1013904223u;
      static const uint32_t k_starts[] = {0x04, 0x1C, 0x46, 0x60, 0x6C, 0x90, 0xB2, 0xC0, 0x100,
                                          0x1C3, 0x200, 0x360, 0x43E, 0x674, 0x6C0, 0x8E0, 0xE00,
                                          0x35D, 0x35E, 0x458, 0x5F2, 0x5F8, 0x700, 0x7C0, 0x904,
                                          0x3F8, 0x48A, 0x4B3, 0x4C3, 0x54E, 0x4D0,
                                          0x781};
      const uint32_t count = 1 + (random >> 9) % 9;
      word(0x20000000u | count << 16 | ((random >> 13) % 5) << 13 |
           (k_starts[(random >> 16) % 32] + (random >> 21) % 4));
      for (uint32_t w = 0; w < count; w++) {
        random = random * 1664525u + 1013904223u;
        static const uint32_t k_small[] = {0, 1, 0x0A, 0x13, 64, 0xD5, 0xE8, 0x3C, 0x1000};
        word((random >> 5) % 4 == 0   ? random
             : (random >> 5) % 4 == 1 ? LO(VA) + (random >> 8) % SIZE
                                      : k_small[(random >> 8) % 9]);
      }
    }
    if (pass % 2 == 0) { /* what the noise did to the state, half repaired */
      METHODS(S3D, 0x582, HI(VA), LO(VA + PROGRAMS));
      METHODS(S3D, 0x200, HI(VA), LO(VA + FRAME), 64, 32, 0xD5);
      METHODS(S3D, 0x5F2, HI(VA), LO(VA + INDICES), HI(VA), LO(VA + SIZE), 1);
      draw_arrays(4, 3);
      METHODS(S3D, 0x3F8, HI(VA), LO(VA + DEPTH), 0x0A, 1u << 4);
      METHODS(S3D, 0x48A, 64, 32);
      method(S3D, 0x54E, 1);
      method(S3D, 0x5F8, 3);
      method(S3D, 0x674, 0x3D);
    }
    submit(0);
    for (uint32_t i = 0; update(1u << 18); i++) {
      CHECK(i < 100000);
      for (const Gpu_Command_Header *h = gpu_ring_peek(); h; h = gpu_ring_peek()) {
        const uint32_t type = h->type;
        const Gpu_Surface *last = type == 3   ? &((const Gpu_Command_Write *)h)->destination
                                  : type == 4 ? &((const Gpu_Command_Copy *)h)->destination
                                  : type == 5 ? &((const Gpu_Command_Clear_Color *)h)->target
                                  : type == 8 ? &((const Gpu_Command_Clear_Depth *)h)->target
                                              : NULL;
        if (type == 9) {
          const Gpu_Command_Map *map = (const void *)h;
          uint64_t bytes = 0;
          for (uint32_t n = 0; n < map->range_count; n++) bytes += ranges_of(h, 32)[n].size;
          CHECK(map->size > 0 && (map->range_count == 0 || bytes == map->size));
        }
        if (last || type == 6) {
          const Gpu_Range *r = ranges_of(h, type == 3   ? 56
                                            : type == 4 ? 96
                                            : type == 5 ? 80
                                            : type == 8 ? 64
                                                        : DRAW_BYTES);
          const uint32_t ranges = type == 6 ? ((const Gpu_Command_Draw *)h)->range_count
                                            : last->first_range + last->range_count;
          if (type == 6) draws++;
          for (uint32_t n = 0; n < ranges; n++) {
            CHECK(r[n].guest_pa >= PA && r[n].size > 0 && r[n].size <= SIZE &&
                  r[n].guest_pa + r[n].size <= PA + SIZE);
          }
        }
        gpu_ring_consume();
      }
    }
  }
  if (draws <= 100) fprintf(stderr, "%u draws\n", draws);
  CHECK(draws > 100);
}

int main(void) {
  CHECK_OK(layout_create());
  CHECK_OK(layout_guest_ram_commit(0, PA + SIZE));
  g_vmm = vmm_create();
  CHECK(g_vmm);
  CHECK_OK(vmm_map(g_vmm, GVA, PA, SIZE, VMM_PERM_RW));
  test_signals();
  test_waits();
  test_sync_segment();
  test_fences();
  test_queue();
  test_uploads();
  test_constants();
  test_copies();
  test_clears();
  test_depth_clears();
  test_macros();
  test_endless_macro();
  test_draw();
  test_draw_textures();
  test_maps();
  test_draw_fields();
  test_draw_skips();
  test_blends();
  test_odd_draws();
  test_draw_in_pieces();
  test_draw_macro();
  test_settle();
  test_headers();
  test_noise();
  vmm_destroy(g_vmm);
  layout_destroy();
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
