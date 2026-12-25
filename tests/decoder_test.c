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
  CHECK_OK(gmmu_map(&g_decoder.gmmu, SPACE, VA, SIZE, GVA, 0));
  /* Every other page, backwards. */
  for (uint32_t i = 0; i < 16; i++) {
    CHECK_OK(gmmu_map(&g_decoder.gmmu, SPACE, SPLIT_VA + i * 0x1000u, 0x1000,
                      GVA + 0x40000 - i * 0x2000u, 0));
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

static void take_records(Capture *out) {
  for (const Gpu_Command_Header *h = gpu_ring_peek(); h; h = gpu_ring_peek()) {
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
  /* Nothing: no channels, depth, no such target, no format, one not known,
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

static void check_clear(uint32_t index, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                        uint64_t offset) {
  const Gpu_Command_Clear_Color *c = record(index, 5);
  if (c->x != x || c->y != y || c->width != width || c->height != height ||
      ranges_of(c, 80)->guest_pa != PA + offset) {
    fprintf(stderr, "clear %u: %u,%u %ux%u at 0x%llx\n", index, c->x, c->y, c->width, c->height,
            (unsigned long long)(ranges_of(c, 80)->guest_pa - PA));
  }
  CHECK(c->x == x && c->y == y && c->width == width && c->height == height);
  CHECK(ranges_of(c, 80)->guest_pa == PA + offset && c->target.range_count == 1);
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
  for (uint32_t pass = 0; pass < 300; pass++) {
    restart();
    bind_engines();
    METHODS(S3D, 0x3FD, span(0, 0xFFFF), span(0, 0xFFFF));
    for (uint32_t i = 0; i < 400; i++) {
      random = random * 1664525u + 1013904223u;
      static const uint32_t k_starts[] = {0x04, 0x1C, 0x46, 0x60, 0x6C, 0x90, 0xB2, 0xC0, 0x100,
                                          0x1C3, 0x200, 0x360, 0x43E, 0x674, 0x6C0, 0x8E0, 0xE00};
      const uint32_t count = 1 + (random >> 9) % 9;
      word(0x20000000u | count << 16 | ((random >> 13) % 5) << 13 |
           (k_starts[(random >> 16) % 17] + (random >> 21) % 4));
      for (uint32_t w = 0; w < count; w++) {
        random = random * 1664525u + 1013904223u;
        static const uint32_t k_small[] = {0, 1, 0x12, 0x13, 64, 0xD5, 0xE8, 0x3C, 0x1000};
        word((random >> 5) % 4 == 0   ? random
             : (random >> 5) % 4 == 1 ? LO(VA) + (random >> 8) % SIZE
                                      : k_small[(random >> 8) % 9]);
      }
    }
    submit(0);
    for (uint32_t i = 0; update(1u << 18); i++) {
      CHECK(i < 100000);
      for (const Gpu_Command_Header *h = gpu_ring_peek(); h; h = gpu_ring_peek()) {
        const uint32_t type = h->type;
        const Gpu_Surface *last = type == 3   ? &((const Gpu_Command_Write *)h)->destination
                                  : type == 4 ? &((const Gpu_Command_Copy *)h)->destination
                                  : type == 5 ? &((const Gpu_Command_Clear_Color *)h)->target
                                              : NULL;
        if (last) {
          const Gpu_Range *r = ranges_of(h, type == 3 ? 56 : type == 4 ? 96 : 80);
          for (uint32_t n = 0; n < last->first_range + last->range_count; n++) {
            CHECK(r[n].guest_pa >= PA && r[n].size > 0 && r[n].size <= SIZE &&
                  r[n].guest_pa + r[n].size <= PA + SIZE);
          }
        }
        gpu_ring_consume();
      }
    }
  }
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
  test_macros();
  test_endless_macro();
  test_headers();
  test_noise();
  vmm_destroy(g_vmm);
  layout_destroy();
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
