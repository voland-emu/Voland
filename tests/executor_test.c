/**
 * core/gpu/executor unit test. Records are written to the ring by hand; what
 * they do to guest RAM is compared, over all of a window, with a slow
 * reference that finds every byte's place by itself.
 */
#define CHECK_NAME "executor_test"
#include "check.h"

#include "common/layout.h"
#include "gpu/completion.h"
#include "gpu/executor.h"
#include "gpu/surface.h"

#include <math.h>
#include <string.h>

#define WINDOW 0x100000u /* guest physical memory the tests use, from 0 */
#define MAX_RANGES 64u

static VMM_Context *g_vmm;
static uint8_t g_before[WINDOW];
static uint8_t g_expected[WINDOW];

static uint8_t *ram(void) { return (uint8_t *)(uintptr_t)layout_get()->guest_ram_base; }

static uint32_t g_random = 1;
static uint32_t random_below(uint32_t limit) {
  g_random = g_random * 1664525u + 1013904223u;
  return (g_random >> 8) % limit;
}

static void fill_window(void) {
  for (uint32_t i = 0; i < WINDOW; i++) g_before[i] = (uint8_t)random_below(256);
  memcpy(ram(), g_before, WINDOW);
  memcpy(g_expected, g_before, WINDOW);
}

/* ------------------------------------------------------------------ */
/* The reference.                                                       */
/* ------------------------------------------------------------------ */

typedef struct Test_Surface {
  Gpu_Surface s;
  Gpu_Range ranges[MAX_RANGES];
} Test_Surface;

/* The guest physical address of byte x of row y. */
static uint64_t place(const Test_Surface *t, int64_t x, int64_t y) {
  int64_t at;
  if (t->s.layout == 0) {
    at = t->s.row_zero + y * t->s.pitch + x;
  } else {
    const int64_t gobs = 1 << t->s.block_height_log2; /* per block */
    const int64_t block = y / (8 * gobs) * (t->s.pitch / 64) + x / 64;
    const int64_t gx = x % 64, gy = y % 8;
    at = block * gobs * 512 + y / 8 % gobs * 512 + gx / 32 * 256 + gy / 2 * 64 + gx % 32 / 16 * 32 +
         gy % 2 * 16 + gx % 16;
  }
  CHECK(at >= 0);
  for (uint32_t i = 0; i < t->s.range_count; i++) {
    if ((uint64_t)at < t->ranges[i].size) return t->ranges[i].guest_pa + (uint64_t)at;
    at -= (int64_t)t->ranges[i].size;
  }
  CHECK(!"outside the surface");
  return 0;
}

/* `bytes` of memory from `start`, cut into pieces that lie apart and out of
 * order, if `scatter`. Uses at most twice that much of the window. */
static void set_memory(Test_Surface *t, uint32_t start, uint32_t bytes, bool scatter) {
  if (!scatter) {
    t->s.range_count = 1;
    t->ranges[0] = (Gpu_Range){start, bytes};
    return;
  }
  uint32_t left = bytes, end = start + 2 * bytes, n = 0;
  while (left > 0) {
    uint32_t size = n + 1 == MAX_RANGES ? left : 1 + random_below(bytes / 8 + 1);
    if (size > left) size = left;
    const uint32_t gap = random_below(size + 1);
    end -= size + gap;
    t->ranges[n++] = (Gpu_Range){end, size};
    left -= size;
  }
  t->s.range_count = n;
}

/* A surface with room for the rectangle, its memory at `start` (up to 0x60000
 * bytes of the window). */
static Test_Surface random_surface(uint32_t start, const Gpu_Rect *rect) {
  Test_Surface t = {0};
  const uint32_t width = rect->x_bytes + rect->width_bytes + random_below(70);
  const uint32_t rows = rect->y + rect->rows;
  t.s.layout = random_below(2);
  uint32_t bytes;
  if (t.s.layout == 0) {
    const bool up = random_below(2) != 0;
    t.s.pitch = up ? -(int32_t)width : (int32_t)width;
    t.s.row_zero = up ? width * (rows - 1) : 0;
    bytes = width * rows;
  } else {
    t.s.pitch = (int32_t)((width + 63) / 64 * 64);
    t.s.block_height_log2 = random_below(6);
    t.s.rows = rows + random_below(5);
    for (;; t.s.block_height_log2--) {
      const uint32_t block = 8u << t.s.block_height_log2;
      bytes = (t.s.rows + block - 1) / block * block * (uint32_t)t.s.pitch;
      if (bytes <= 0x30000 || t.s.block_height_log2 == 0) break;
    }
  }
  CHECK(bytes <= 0x30000);
  set_memory(&t, start, bytes, random_below(2) != 0);
  return t;
}

/* ------------------------------------------------------------------ */

static void run_and_compare(const char *what, uint32_t index) {
  CHECK(gpu_executor_run(UINT32_MAX) > 0);
  CHECK(!gpu_ring_peek() && gpu_executor_run(UINT32_MAX) == 0);
  for (uint32_t i = 0; i < WINDOW; i++) {
    if (ram()[i] != g_expected[i]) {
      fprintf(stderr, "%s %u: byte 0x%x is 0x%02x, not 0x%02x (was 0x%02x)\n", what, index, i,
              ram()[i], g_expected[i], g_before[i]);
      CHECK(!"memory differs");
    }
  }
}

static void push_copy(Test_Surface from, Test_Surface to, const Gpu_Rect *source,
                      const Gpu_Rect *rect) {
  const uint32_t a = from.s.range_count, b = to.s.range_count;
  Gpu_Command_Copy *record =
      gpu_ring_reserve(GPU_COMMAND_COPY, (uint32_t)(sizeof *record + (a + b) * sizeof(Gpu_Range)));
  to.s.first_range = a;
  record->source = from.s;
  record->destination = to.s;
  record->source_x_bytes = source->x_bytes;
  record->source_y = source->y;
  record->destination_rect = *rect;
  Gpu_Range *ranges = (Gpu_Range *)(record + 1);
  memcpy(ranges, from.ranges, a * sizeof *ranges);
  memcpy(ranges + a, to.ranges, b * sizeof *ranges);
  gpu_ring_commit();
}

static void test_copies(void) {
  uint32_t kinds[4] = {0};
  for (uint32_t i = 0; i < 400; i++) {
    fill_window();
    /* Now and then longer than what is moved at a time. */
    const uint32_t longest = i % 10 == 0 ? 2100 : 200;
    const uint32_t most_rows = longest > 200 ? 9 : 60;
    const Gpu_Rect to = {random_below(90), random_below(40), 1 + random_below(longest),
                         1 + random_below(most_rows)};
    const Gpu_Rect from = {random_below(90), random_below(40), to.width_bytes, to.rows};
    const Test_Surface source = random_surface(0, &from);
    const Test_Surface target = random_surface(0x80000, &to);
    for (uint32_t y = 0; y < to.rows; y++) {
      for (uint32_t x = 0; x < to.width_bytes; x++) {
        g_expected[place(&target, to.x_bytes + x, to.y + y)] =
            g_before[place(&source, from.x_bytes + x, from.y + y)];
      }
    }
    push_copy(source, target, &from, &to);
    run_and_compare("copy", i);
    kinds[source.s.layout * 2 + target.s.layout]++;
  }
  for (int i = 0; i < 4; i++) CHECK(kinds[i] > 20);
}

static void push_write(const Test_Surface *t, const Gpu_Rect *rect, const uint8_t *data,
                       uint32_t bytes) {
  const uint32_t range_bytes = t->s.range_count * 16u;
  Gpu_Command_Write *record =
      gpu_ring_reserve(GPU_COMMAND_WRITE, (uint32_t)sizeof *record + range_bytes + bytes);
  record->destination = t->s;
  record->rect = *rect;
  memcpy(record + 1, t->ranges, range_bytes);
  memcpy((uint8_t *)(record + 1) + range_bytes, data, bytes);
  gpu_ring_commit();
}

static void test_writes(void) {
  for (uint32_t i = 0; i < 100; i++) {
    fill_window();
    uint8_t data[4096];
    for (uint32_t b = 0; b < sizeof data; b++) data[b] = (uint8_t)random_below(256);
    Gpu_Rect rect = {random_below(90), random_below(40), 1 + random_below(200), 0};
    rect.rows = 1 + random_below(4096 / rect.width_bytes);
    if (rect.rows > 60) rect.rows = 60;
    if (i == 0) rect = (Gpu_Rect){0, 0, 4096, 1};
    const Test_Surface target = random_surface(0x80000, &rect);
    for (uint32_t y = 0; y < rect.rows; y++) {
      for (uint32_t x = 0; x < rect.width_bytes; x++) {
        g_expected[place(&target, rect.x_bytes + x, rect.y + y)] = data[y * rect.width_bytes + x];
      }
    }
    push_write(&target, &rect, data, rect.width_bytes * rect.rows);
    run_and_compare("write", i);
  }
}

static uint32_t bits(float value) {
  uint32_t out;
  memcpy(&out, &value, 4);
  return out;
}

static void push_clear(const Test_Surface *t, uint32_t format, uint32_t channels,
                       const uint32_t value[4], const Gpu_Rect *pixels) {
  Gpu_Command_Clear_Color *record = gpu_ring_reserve(
      GPU_COMMAND_CLEAR_COLOR, (uint32_t)sizeof *record + t->s.range_count * 16u);
  record->target = t->s;
  record->format = format;
  record->channels = channels;
  memcpy(record->value, value, 16);
  record->x = pixels->x_bytes;
  record->y = pixels->y;
  record->width = pixels->width_bytes;
  record->height = pixels->rows;
  memcpy(record + 1, t->ranges, t->s.range_count * 16u);
  gpu_ring_commit();
}

static void test_clears(void) {
  /* 0.2, 0.4, 0.6, 0.8 in each format, as memory bytes: from the format's
   * definition, by hand. sRGB of them: 0x7C, 0xAA, 0xCB. */
  static const struct {
    uint32_t format, size;
    uint8_t bytes[4], mask[4];
  } k_formats[] = {
      {0xCF, 4, {0x99, 0x66, 0x33, 0xCC}, {255, 255, 255, 255}},
      {0xD0, 4, {0xCB, 0xAA, 0x7C, 0xCC}, {255, 255, 255, 255}},
      {0xD5, 4, {0x33, 0x66, 0x99, 0xCC}, {255, 255, 255, 255}},
      {0xD6, 4, {0x7C, 0xAA, 0xCB, 0xCC}, {255, 255, 255, 255}},
      {0xE6, 4, {0x99, 0x66, 0x33, 0}, {255, 255, 255, 0}},
      {0xE7, 4, {0xCB, 0xAA, 0x7C, 0}, {255, 255, 255, 0}},
      {0xF9, 4, {0x33, 0x66, 0x99, 0}, {255, 255, 255, 0}},
      {0xFA, 4, {0x7C, 0xAA, 0xCB, 0}, {255, 255, 255, 0}},
      /* 6, 25, 19: 00110 011001 10011 */
      {0xE8, 2, {0x33, 0x33}, {255, 255}},
  };
  const uint32_t value[4] = {bits(0.2f), bits(0.4f), bits(0.6f), bits(0.8f)};
  for (uint32_t i = 0; i < 90; i++) {
    fill_window();
    const uint32_t f = i % 9, size = k_formats[f].size;
    const Gpu_Rect pixels = {random_below(20), random_below(40),
                             1 + random_below(i < 9 ? 400 : 50), 1 + random_below(40)};
    const Gpu_Rect rect = {pixels.x_bytes * size, pixels.y, pixels.width_bytes * size,
                           pixels.rows};
    const Test_Surface target = random_surface(0x20000, &rect);
    for (uint32_t y = 0; y < rect.rows; y++) {
      for (uint32_t x = 0; x < rect.width_bytes; x++) {
        const uint8_t mask = k_formats[f].mask[x % size];
        uint8_t *byte = &g_expected[place(&target, rect.x_bytes + x, rect.y + y)];
        *byte = (uint8_t)((*byte & ~mask) | (k_formats[f].bytes[x % size] & mask));
      }
    }
    push_clear(&target, k_formats[f].format, 15, value, &pixels);
    run_and_compare("clear", i);
  }
}

static void test_pixels(void) {
  Gpu_Clear_Pixel pixel;
  const uint32_t one = bits(1.0f);
  /* Channels one at a time. */
  static const uint8_t k_byte_of[4] = {2, 1, 0, 3}; /* A8R8G8B8 */
  const uint32_t ones[4] = {one, one, one, one};
  for (uint32_t c = 0; c < 4; c++) {
    CHECK(gpu_clear_pixel(0xCF, ones, 1u << c, &pixel));
    for (uint32_t b = 0; b < 4; b++) {
      CHECK(pixel.mask[b] == (b == k_byte_of[c] ? 0xFF : 0));
      CHECK((pixel.bytes[b] & pixel.mask[b]) == pixel.mask[b]);
    }
  }
  static const uint8_t k_565[4][2] = {{0x00, 0xF8}, {0xE0, 0x07}, {0x1F, 0x00}, {0, 0}};
  for (uint32_t c = 0; c < 4; c++) {
    CHECK(gpu_clear_pixel(0xE8, ones, 1u << c, &pixel) && pixel.size == 2);
    CHECK(memcmp(pixel.mask, k_565[c], 2) == 0);
  }

  /* Out of range, infinities, NaN, and rounding to nearest. */
  static const struct {
    uint32_t value;
    uint8_t byte;
  } k_values[] = {{0x7F800000, 255}, {0xFF800000, 0}, {0x7FC00000, 0}, {0xFFC00000, 0},
                  {0x40000000, 255}, {0xBF800000, 0}, {0x80000000, 0}, {0x3F000000, 128}};
  for (uint32_t i = 0; i < sizeof k_values / sizeof k_values[0]; i++) {
    const uint32_t v[4] = {k_values[i].value, 0, 0, 0};
    CHECK(gpu_clear_pixel(0xD5, v, 15, &pixel) && pixel.bytes[0] == k_values[i].byte);
  }
  /* sRGB, against the formula, away from the points where it rounds. */
  uint32_t compared = 0;
  for (uint32_t i = 0; i <= 100000; i++) {
    const float x = (float)i / 100000.0f;
    const double linear = x;
    const double encoded =
        255.0 * (linear <= 0.0031308 ? 12.92 * linear : 1.055 * pow(linear, 1 / 2.4) - 0.055);
    if (fabs(encoded - floor(encoded) - 0.5) < 1e-3) continue;
    const uint32_t v[4] = {bits(x), 0, 0, bits(x)};
    CHECK(gpu_clear_pixel(0xD6, v, 15, &pixel) && pixel.bytes[0] == (uint8_t)(encoded + 0.5));
    CHECK(pixel.bytes[3] == (uint8_t)(linear * 255.0 + 0.5)); /* alpha stays linear */
    compared++;
  }
  CHECK(compared > 99000);
  CHECK(!gpu_clear_pixel(0, ones, 15, &pixel) && !gpu_clear_pixel(0xC0, ones, 15, &pixel));
}

static void push_semaphore(uint64_t pa, uint32_t payload, uint32_t with_timestamp) {
  Gpu_Command_Semaphore *record = gpu_ring_reserve(GPU_COMMAND_SEMAPHORE, sizeof *record);
  record->guest_pa = pa;
  record->payload = payload;
  record->timestamp = 0x1122334455667788u;
  record->with_timestamp = with_timestamp;
  gpu_ring_commit();
}

static void test_semaphores_and_order(void) {
  fill_window();
  push_semaphore(0x100, 0xAABBCCDD, 0);
  push_semaphore(0x200, 7, 1);
  push_semaphore(0x200, 8, 0); /* later records win */
  static const uint8_t k_short[4] = {0xDD, 0xCC, 0xBB, 0xAA};
  static const uint8_t k_long[16] = {8,    0,    0,    0,    0,    0,    0,    0,
                                     0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11};
  memcpy(g_expected + 0x100, k_short, 4);
  memcpy(g_expected + 0x200, k_long, 16);
  run_and_compare("semaphore", 0);
}

/* Records that make no sense: skipped, nothing written, the next one runs. */
static void push_depth_clear(const Test_Surface *t, uint32_t format, uint32_t value,
                             const Gpu_Rect *pixels) {
  Gpu_Command_Clear_Depth *record = gpu_ring_reserve(
      GPU_COMMAND_CLEAR_DEPTH, (uint32_t)sizeof *record + t->s.range_count * 16u);
  record->target = t->s;
  record->format = format;
  memcpy(&record->value, &value, 4);
  record->x = pixels->x_bytes;
  record->y = pixels->y;
  record->width = pixels->width_bytes;
  record->height = pixels->rows;
  memcpy(record + 1, t->ranges, t->s.range_count * 16u);
  gpu_ring_commit();
}

static void test_depth_clears(void) {
  static const struct {
    uint32_t value, stored;
  } k_values[] = {
      {0x3F800000, 0x3F800000}, {0x3EAAAAAB, 0x3EAAAAAB}, {0, 0},
      {0x80000000, 0},          {0xBF800000, 0},          {0x3F800001, 0x3F800000},
      {0x7F800000, 0x3F800000}, {0xFF800000, 0},          {0x7FC00000, 0},
      {0xFFC00000, 0},          {0x3F7FFFFF, 0x3F7FFFFF},
  };
  for (uint32_t i = 0; i < 66; i++) {
    fill_window();
    const uint32_t v = i % 11;
    const Gpu_Rect pixels = {random_below(20), random_below(40),
                             1 + random_below(i < 11 ? 400 : 50), 1 + random_below(40)};
    const Gpu_Rect rect = {pixels.x_bytes * 4, pixels.y, pixels.width_bytes * 4, pixels.rows};
    const Test_Surface target = random_surface(0x20000, &rect);
    for (uint32_t y = 0; y < rect.rows; y++) {
      for (uint32_t x = 0; x < rect.width_bytes; x++) {
        g_expected[place(&target, rect.x_bytes + x, rect.y + y)] =
            (uint8_t)(k_values[v].stored >> x % 4 * 8);
      }
    }
    push_depth_clear(&target, 0x0A, k_values[v].value, &pixels);
    run_and_compare("depth clear", i);
  }
}

static void test_bad_records(void) {
  fill_window();
  const uint64_t ram_size = layout_get()->guest_ram_size;
  const Gpu_Rect rect = {0, 0, 16, 2};
  const Test_Surface good = {.s = {.range_count = 1, .pitch = 16}, .ranges = {{0x1000, 32}}};
  /* Looks like ranges, for whoever takes it for them. */
  uint8_t data[8192];
  for (uint32_t i = 0; i < sizeof data; i += 16) memcpy(data + i, &(Gpu_Range){0x1000, 32}, 16);
#define BAD(...)                                    \
  do {                                              \
    Test_Surface bad = good;                        \
    Gpu_Rect r = rect;                              \
    __VA_ARGS__;                                    \
    (void)r;                                        \
    push_copy(good, bad, &rect, &r);                \
    push_copy(bad, good, &r, &rect);                \
    push_write(&bad, &r, data, 32);                 \
  } while (0)
  BAD(bad.ranges[0].guest_pa = ram_size);
  BAD(bad.ranges[0].guest_pa = ram_size - 31);
  BAD(bad.ranges[0].guest_pa = UINT64_MAX - 7);
  BAD(bad.ranges[0].size = 0);
  BAD(bad.ranges[0].size = 31);
  BAD(bad.ranges[0].size = UINT64_MAX);
  BAD(bad.s.row_zero = 1);
  BAD(bad.s.pitch = -16);
  BAD(bad.s.pitch = INT32_MIN);
  BAD(bad.s.layout = 2);
  BAD(bad.s.layout = 1);  /* pitch 16 */
  BAD(bad.s.layout = 1; bad.s.pitch = 64; bad.s.rows = 2); /* too small for a block */
  BAD(r.rows = 3);
  BAD(r.rows = 0);
  BAD(r.width_bytes = 0);
  BAD(r.x_bytes = 1);
  BAD(r.y = 1);
  BAD(r.y = UINT32_MAX);
  BAD(r.x_bytes = UINT32_MAX);
#undef BAD
  Test_Surface block = {.s = {.layout = 1, .pitch = 64, .rows = 8, .range_count = 1},
                        .ranges = {{0x1000, 512}}};
  push_write(&block, &(Gpu_Rect){60, 0, 8, 1}, data, 8);
  push_write(&block, &(Gpu_Rect){0, 7, 8, 2}, data, 16);
  block.s.block_height_log2 = 6;
  push_write(&block, &(Gpu_Rect){0, 0, 8, 1}, data, 8);
  Test_Surface large = good;
  large.ranges[0].size = 0x8000;
  push_write(&large, &(Gpu_Rect){0, 0, 8192, 1}, data, 8192);
  /* Rows on top of each other. */
  Test_Surface flat = good;
  flat.s.pitch = 0;
  push_copy(flat, flat, &rect, &(Gpu_Rect){0, 0, 16, 0x7FFFFFFF});
  push_clear(&flat, 0xD5, 15, (const uint32_t[4]){0}, &(Gpu_Rect){0, 0, 4, 0x7FFFFFFF});
  push_clear(&good, 0xD5, 15, (const uint32_t[4]){0}, &(Gpu_Rect){1, 1, 4, 1});
  push_clear(&good, 0xC0, 15, (const uint32_t[4]){0}, &(Gpu_Rect){0, 0, 1, 1});
  push_clear(&good, 0xD5, 15, (const uint32_t[4]){0}, &(Gpu_Rect){0x40000000, 0, 1, 1});
  push_clear(&good, 0xD5, 15, (const uint32_t[4]){0}, &(Gpu_Rect){0, 0, 0x40000001, 1});
  push_depth_clear(&flat, 0x0A, 0, &(Gpu_Rect){0, 0, 4, 0x7FFFFFFF});
  push_depth_clear(&good, 0x0A, 0, &(Gpu_Rect){1, 1, 4, 1});
  push_depth_clear(&good, 0x0A, 0, &(Gpu_Rect){0x40000000, 0, 1, 1});
  push_depth_clear(&good, 0x0A, 0, &(Gpu_Rect){0, 0, 0, 1});
  push_depth_clear(&good, 0x13, 0, &(Gpu_Rect){0, 0, 1, 1});
  push_depth_clear(&good, 0, 0, &(Gpu_Rect){0, 0, 1, 1});
  push_semaphore(ram_size - 3, 1, 0);
  push_semaphore(ram_size - 15, 1, 1);

  /* Ranges and data the record does not hold, and records too short. */
  for (uint32_t i = 0; i < 6; i++) {
    push_copy(good, good, &rect, &rect);
    push_write(&good, &rect, data, 32);
  }
  uint8_t *at = (uint8_t *)(uintptr_t)layout_get()->gpu_ring_base + 64;
  uint32_t offset = 0;
  uint32_t copies = 0, writes = 0;
  const uint32_t end = *(uint32_t *)(uintptr_t)layout_get()->gpu_ring_base;
  uint32_t starts[256], n = 0;
  for (; offset < end; offset += ((Gpu_Command_Header *)(at + offset))->size) starts[n++] = offset;
  for (uint32_t i = n - 12; i < n; i++) {
    Gpu_Command_Header *header = (Gpu_Command_Header *)(at + starts[i]);
    if (header->type == GPU_COMMAND_COPY) {
      Gpu_Command_Copy *copy = (Gpu_Command_Copy *)header;
      switch (copies++) {
        case 0: copy->source.first_range = 2; break;
        case 1: copy->destination.range_count = 2; break;
        case 2: copy->destination.first_range = UINT32_MAX; break;
        case 3: copy->destination.range_count = 0; break;
        case 4: copy->source.range_count = 4097; break;
        default: header->type = 99; break;
      }
    } else {
      Gpu_Command_Write *write = (Gpu_Command_Write *)header;
      switch (writes++) {
        case 0: write->destination.range_count = 0x10000000; break;
        case 1: write->rect.rows = 1000; break;
        case 2: write->rect.width_bytes = 0x10000; write->rect.rows = 0x10000; break;
        case 3: write->destination.first_range = 1; break;
        case 4: write->destination.range_count = 3; break;
        default: header->type = 77; break;
      }
    }
  }
  for (uint32_t type = 1; type <= 8; type++) {
    CHECK(gpu_ring_reserve((Gpu_Command_Type)type, 8));
    gpu_ring_commit();
  }
  push_semaphore(0x300, 0x01010101, 0);
  memset(g_expected + 0x300, 1, 4);
  run_and_compare("bad records", 0);
  Completion_Record done;
  CHECK(!completion_pop(&done));
}

static void push_syncpoint(uint32_t id, uint32_t value) {
  Gpu_Command_Syncpoint *record = gpu_ring_reserve(GPU_COMMAND_SYNCPOINT, sizeof *record);
  record->syncpoint_id = id;
  record->value = value;
  gpu_ring_commit();
}

static void test_syncpoints(void) {
  Completion_Record done;
  push_semaphore(0x400, 5, 0);
  push_syncpoint(9, 0x80000001u);
  CHECK(gpu_executor_run(UINT32_MAX) > 0 && completion_pop(&done));
  CHECK(done.syncpoint_id == 9 && done.value == 0x80000001u && !completion_pop(&done));

  /* The completion ring full: the record stays, and what is behind it too. */
  for (uint32_t i = 0; i < 4097; i++) push_syncpoint(1, i);
  push_semaphore(0x400, 6, 0);
  CHECK(gpu_executor_run(UINT32_MAX) == 4096 && gpu_ring_peek() && ram()[0x400] == 5);
  CHECK(gpu_executor_run(UINT32_MAX) == 0);
  CHECK(completion_pop(&done) && done.value == 0);
  CHECK(gpu_executor_run(UINT32_MAX) > 0 && !gpu_ring_peek() && ram()[0x400] == 6);
  for (uint32_t i = 1; i <= 4096; i++) CHECK(completion_pop(&done) && done.value == i);
  CHECK(!completion_pop(&done));

  /* No more than it is asked for, and the rest afterwards. */
  for (uint32_t i = 1; i <= 5; i++) push_semaphore(0x400, i, 0);
  CHECK(gpu_executor_run(0) == 0 && ram()[0x400] == 6);
  CHECK(gpu_executor_run(2) == 2 && ram()[0x400] == 2 && gpu_ring_peek());
  CHECK(gpu_executor_run(3) == 3 && ram()[0x400] == 5 && !gpu_ring_peek());
}

/* What the executor checks ranges with. */
static void test_ranges(void) {
  uint8_t *host = NULL, *same = NULL;
  const uint64_t end = LAYOUT_GUEST_RAM_SIZE;
  CHECK_OK(vmm_layout_physical_to_host(0x400, 4, &host));
  CHECK_OK(vmm_physical_to_host(g_vmm, 0x400, 4, &same));
  CHECK(host == same && host == ram() + 0x400);
  CHECK_OK(vmm_layout_physical_to_host(end - 4, 4, &host));
  CHECK_CODE(vmm_layout_physical_to_host(end - 3, 4, &host), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(vmm_layout_physical_to_host(end, 1, &host), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(vmm_layout_physical_to_host(4, UINT64_MAX, &host), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(vmm_layout_physical_to_host(0, 0, &host), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(vmm_layout_physical_to_host(0, 4, NULL), RESULT_INVALID_ARGUMENT);
}

/* Reading ranges as one piece of memory, and whether two lists touch. */
static void test_range_lists(void) {
  fill_window();
  const Gpu_Range ranges[] = {{0x1000, 16}, {0x100, 1}, {0x2000, 100}};
  uint8_t expected[117], out[130];
  memcpy(expected, ram() + 0x1000, 16);
  memcpy(expected + 16, ram() + 0x100, 1);
  memcpy(expected + 17, ram() + 0x2000, 100);
  for (uint32_t offset = 0; offset <= 118; offset++) {
    for (uint32_t bytes = 0; bytes <= 118; bytes += 1 + bytes / 9) {
      memset(out, 0xEE, sizeof out);
      CHECK(gpu_ranges_read(ranges, 3, offset, out, bytes) ==
            (bytes == 0 || offset + bytes <= 117));
      for (uint32_t i = 0; i < bytes; i++) {
        CHECK(out[i] == (offset + i < 117 ? expected[offset + i] : 0));
      }
      CHECK(out[bytes] == 0xEE);
    }
  }
  /* Not guest RAM: zeros, and what is behind it still comes. */
  const uint64_t end = layout_get()->guest_ram_size;
  const Gpu_Range bad[] = {{end - 7, 8}, {0x1000, 8}, {UINT64_MAX - 3, 8}};
  static const uint8_t k_zeros[8];
  CHECK(!gpu_ranges_read(bad, 3, 0, out, 24));
  CHECK(memcmp(out, k_zeros, 8) == 0 && memcmp(out + 8, expected, 8) == 0 &&
        memcmp(out + 16, k_zeros, 8) == 0);
  CHECK(gpu_ranges_read(bad, 3, 8, out, 8) && !gpu_ranges_read(bad, 3, 7, out, 2));
  CHECK(!gpu_ranges_read(NULL, 0, 0, out, 1) && gpu_ranges_read(NULL, 0, 0, out, 0));

#define OVERLAP(expected_, a0, a1, b0, b1)                                          \
  CHECK(gpu_ranges_overlap(&(Gpu_Range){a0, a1}, 1, &(Gpu_Range){b0, b1}, 1) == (expected_) && \
        gpu_ranges_overlap(&(Gpu_Range){b0, b1}, 1, &(Gpu_Range){a0, a1}, 1) == (expected_))
  OVERLAP(true, 0x100, 16, 0x100, 16);
  OVERLAP(true, 0x100, 16, 0x10F, 1);
  OVERLAP(false, 0x100, 16, 0x110, 16);
  OVERLAP(true, 0x100, 16, 0x0, 0x101);
  OVERLAP(false, 0x100, 16, 0x0, 0x100);
  OVERLAP(true, 0x100, 16, 0x104, 2);
  OVERLAP(false, 0x100, 0, 0x100, 16);
  OVERLAP(false, 0x108, 0, 0x100, 16);
  OVERLAP(true, UINT64_MAX - 4, 100, UINT64_MAX - 1, 1);
#undef OVERLAP
  CHECK(gpu_ranges_overlap(ranges, 3, &(Gpu_Range){0x2063, 9}, 1));
  CHECK(!gpu_ranges_overlap(ranges, 3, &(Gpu_Range){0x2064, 9}, 1));
  CHECK(gpu_ranges_overlap(&(Gpu_Range){0x100, 1}, 1, ranges, 3));
  CHECK(!gpu_ranges_overlap(ranges, 0, ranges, 3) && !gpu_ranges_overlap(ranges, 3, ranges, 0));
}

/* Without a GPU a draw does nothing, but it does not hold up what follows. */
static void test_draws(void) {
  fill_window();
  for (uint32_t i = 0; i < 2; i++) {
    CHECK(gpu_ring_reserve(GPU_COMMAND_DRAW, sizeof(Gpu_Command_Draw)));
    gpu_ring_commit();
    CHECK(gpu_ring_reserve(GPU_COMMAND_BARRIER, sizeof(Gpu_Command_Header)));
    gpu_ring_commit();
  }
  push_semaphore(0x300, 0x02020202, 0);
  memset(g_expected + 0x300, 2, 4);
  run_and_compare("draws", 0);
}

int main(void) {
  CHECK_OK(layout_create());
  CHECK_OK(layout_guest_ram_commit(0, WINDOW));
  g_vmm = vmm_create();
  CHECK(g_vmm);
  gpu_ring_reset();
  CHECK(gpu_executor_run(UINT32_MAX) == 0);
  test_ranges();
  test_range_lists();
  test_draws();
  test_pixels();
  test_semaphores_and_order();
  test_copies();
  test_writes();
  test_clears();
  gpu_ring_reset();
  test_depth_clears();
  test_bad_records();
  test_syncpoints();
  vmm_destroy(g_vmm);
  layout_destroy();
  uint8_t *host = NULL;
  CHECK_CODE(vmm_layout_physical_to_host(0, 4, &host), RESULT_INVALID_ARGUMENT);
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
