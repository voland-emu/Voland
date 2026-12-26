/**
 * core/gpu/memory/address_map.h: MAP records in, physical ranges out. By hand,
 * and at random against an array with one entry per page.
 */
#define CHECK_NAME "address_map_test"
#include "check.h"

#include <string.h>

#include "common/layout.h"
#include "gpu/memory/address_map.h"
#include "shader_assembler.h"

#define PAGE 0x1000u
#define RAM 0x400000u
#define CAPACITY 8u
#define TOP ((uint64_t)1 << 40)

static Address_Map_Entry g_entries[4096];
static Address_Map g_map;

static struct {
  Gpu_Command_Map record;
  Gpu_Range ranges[GPU_COMMAND_MAX_RANGES + 1];
} g_record;

static Error apply(uint32_t space, uint64_t gpu_va, uint64_t size, uint32_t count,
                   const Gpu_Range *ranges) {
  g_record.record = (Gpu_Command_Map){
      .header = {GPU_COMMAND_MAP, (uint32_t)(sizeof g_record.record + count * sizeof *ranges)},
      .gpu_va = gpu_va, .size = size, .space = space, .range_count = count};
  if (count > 0) memmove(g_record.ranges, ranges, count * sizeof *ranges);
  return address_map_apply(&g_map, &g_record.record);
}
static Error map_one(uint32_t space, uint64_t gpu_va, uint64_t guest_pa, uint64_t size) {
  return apply(space, gpu_va, size, 1, &(Gpu_Range){guest_pa, size});
}

/* gpu_va's byte, or nothing. */
static uint64_t where(uint32_t space, uint64_t gpu_va) {
  Gpu_Range range;
  uint32_t count = 0;
  const Error error = address_map_translate(&g_map, space, gpu_va, 1, &range, 1, &count);
  CHECK(error.code == RESULT_OK || error.code == RESULT_MEMORY_FAULT);
  CHECK(error.code != RESULT_OK || (count == 1 && range.size == 1));
  return error.code == RESULT_OK ? range.guest_pa : UINT64_MAX;
}

static void test_by_hand(void) {
  address_map_init(&g_map, g_entries, CAPACITY);
  CHECK(where(0, 0) == UINT64_MAX);
  CHECK_OK(map_one(1, 0x10000, 0x8000, 0x4000));
  CHECK_OK(map_one(0, 0x10000, 0x1000, 0x1000));
  CHECK_OK(map_one(7, TOP - PAGE, 0x2000, PAGE));
  CHECK(where(1, 0x10000) == 0x8000 && where(1, 0x13FFF) == 0xBFFF &&
        where(1, 0x14000) == UINT64_MAX && where(1, 0xFFFF) == UINT64_MAX);
  CHECK(where(0, 0x10FFF) == 0x1FFF && where(0, 0x11000) == UINT64_MAX);
  CHECK(where(7, TOP - 1) == 0x2FFF && where(2, 0x10000) == UINT64_MAX);

  /* A hole in the middle, then something else in it, then over both ends. */
  CHECK_OK(apply(1, 0x11000, 0x1000, 0, NULL));
  CHECK(g_map.count == 4 && where(1, 0x10FFF) == 0x8FFF && where(1, 0x11000) == UINT64_MAX &&
        where(1, 0x11FFF) == UINT64_MAX && where(1, 0x12000) == 0xA000);
  CHECK_OK(map_one(1, 0x11000, 0x20000, 0x1000));
  CHECK(where(1, 0x11000) == 0x20000 && where(1, 0x12000) == 0xA000);
  CHECK_OK(map_one(1, 0x10800, 0x30000, 0x1000));
  CHECK(where(1, 0x107FF) == 0x87FF && where(1, 0x10800) == 0x30000 &&
        where(1, 0x117FF) == 0x30FFF && where(1, 0x11800) == 0x20800);
  CHECK(where(0, 0x10800) == 0x1800);
  CHECK_OK(apply(1, 0, TOP, 0, NULL));
  CHECK(g_map.count == 2 && where(1, 0x10000) == UINT64_MAX && where(0, 0x10000) == 0x1000);

  /* Several ranges; neighbors merge, also from one record to the next. */
  const Gpu_Range parts[] = {{0x5000, 0x1000}, {0x9000, 0x800}, {0x9800, 0x800}};
  CHECK_OK(apply(3, 0x5000, 0x2000, 3, parts));
  CHECK_OK(map_one(3, 0x7000, 0xA000, 0x1000));
  Gpu_Range out[3];
  uint32_t count = 0;
  CHECK_OK(address_map_translate(&g_map, 3, 0x5800, 0x2800, out, 2, &count));
  CHECK(count == 2 && out[0].guest_pa == 0x5800 && out[0].size == 0x800 &&
        out[1].guest_pa == 0x9000 && out[1].size == 0x2000);
  count = 77;
  CHECK_CODE(address_map_translate(&g_map, 3, 0x5800, 0x2800, out, 1, &count), RESULT_NOT_CONTIGUOUS);
  CHECK_CODE(address_map_translate(&g_map, 3, 0x5800, 0x2801, out, 3, &count), RESULT_MEMORY_FAULT);
  CHECK_CODE(address_map_translate(&g_map, 3, 0x5800, 0, out, 3, &count), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(address_map_translate(&g_map, 3, UINT64_MAX, 2, out, 3, &count), RESULT_MEMORY_FAULT);
  CHECK(count == 77);
}

static void test_bad_records(void) {
  address_map_init(&g_map, g_entries, CAPACITY);
  CHECK_OK(map_one(1, 0x10000, 0x8000, 0x4000));
  const Gpu_Range two[] = {{0x1000, 0x1000}, {0x3000, 0x1000}};
  const Gpu_Range empty[] = {{0x1000, 0x1000}, {0x3000, 0}};
  CHECK_CODE(apply(1, 0x10000, 0, 0, NULL), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(apply(8, 0x10000, 0x1000, 0, NULL), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(apply(1, TOP, 0x1000, 0, NULL), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(apply(1, 0x10000, TOP, 0, NULL), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(apply(1, 0x10000, UINT64_MAX, 0, NULL), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(apply(1, 0x10000, 0x1000, 2, two), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(apply(1, 0x10000, 0x3000, 2, two), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(apply(1, 0x10000, 0x1000, 2, empty), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(map_one(1, 0x10000, UINT64_MAX - 0xFFF, 0x1000), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(map_one(1, 0x10000, TOP, 0x1000), RESULT_INVALID_ARGUMENT);
  static Gpu_Range many[GPU_COMMAND_MAX_RANGES + 1];
  for (uint32_t i = 0; i <= GPU_COMMAND_MAX_RANGES; i++) many[i] = (Gpu_Range){0, 1};
  CHECK_CODE(apply(1, 0x10000, GPU_COMMAND_MAX_RANGES + 1, GPU_COMMAND_MAX_RANGES + 1, many),
             RESULT_INVALID_ARGUMENT);
  /* More ranges than the record is long. */
  CHECK_OK(apply(2, 0x10000, 0x2000, 2, two));
  g_record.record.header.size -= 16;
  CHECK_CODE(address_map_apply(&g_map, &g_record.record), RESULT_INVALID_ARGUMENT);
  g_record.record.header.size = 8;
  CHECK_CODE(address_map_apply(&g_map, &g_record.record), RESULT_INVALID_ARGUMENT);
  CHECK(g_map.count == 3 && where(1, 0x10000) == 0x8000 && where(1, 0x13FFF) == 0xBFFF);
}

static void test_full(void) {
  address_map_init(&g_map, g_entries, CAPACITY);
  for (uint32_t i = 0; i < CAPACITY; i++) CHECK_OK(map_one(1, i * 0x10000u, 0x1000, 0x3000));
  CHECK_CODE(map_one(1, 0x80000, 0x5000, 0x1000), RESULT_OUT_OF_MEMORY);
  CHECK(g_map.count == CAPACITY && where(1, 0x80000) == UINT64_MAX);
  CHECK_OK(map_one(1, 0x30000, 0x5000, 0x3000)); /* in place of one */
  CHECK(where(1, 0x30000) == 0x5000);
  /* No room for what comes instead: at least the old is gone. */
  CHECK_CODE(map_one(1, 0x40000, 0x5000, 0x1000), RESULT_OUT_OF_MEMORY);
  CHECK(where(1, 0x40000) == UINT64_MAX && where(1, 0x41000) == 0x2000 && where(1, 0x50000) == 0x1000);
  CHECK_CODE(apply(1, 0x51000, 0x1000, 0, NULL), RESULT_OUT_OF_MEMORY); /* one becomes two */
  CHECK(g_map.count == CAPACITY && where(1, 0x50FFF) == 0x1FFF && where(1, 0x51000) == UINT64_MAX &&
        where(1, 0x60000) == 0x1000);
  CHECK_OK(apply(1, 0, 0x100000, 0, NULL));
  CHECK(g_map.count == 0);
}

#define PAGES 256u
static void test_at_random(void) {
  static uint64_t model[2][PAGES];
  memset(model, 0xFF, sizeof model);
  address_map_init(&g_map, g_entries, 4096);
  uint64_t state = 1;
  for (uint32_t step = 0; step < 20000; step++) {
    const uint32_t space = (uint32_t)(sa_random(&state) % 2);
    const uint32_t first = (uint32_t)(sa_random(&state) % PAGES);
    uint32_t pages = 1 + (uint32_t)(sa_random(&state) % (step % 50 == 0 ? PAGES : 20));
    if (pages > PAGES - first) pages = PAGES - first;
    Gpu_Range ranges[PAGES];
    uint32_t count = 0;
    if (sa_random(&state) % 3 == 0) {
      for (uint32_t i = 0; i < pages; i++) model[space][first + i] = UINT64_MAX;
    } else {
      for (uint32_t done = 0; done < pages;) {
        uint32_t run = 1 + (uint32_t)(sa_random(&state) % 5);
        if (run > pages - done) run = pages - done;
        const uint64_t pa = sa_random(&state) % (RAM / PAGE - run) * PAGE;
        ranges[count++] = (Gpu_Range){pa, (uint64_t)run * PAGE};
        for (uint32_t i = 0; i < run; i++) model[space][first + done + i] = pa + i * PAGE;
        done += run;
      }
    }
    CHECK_OK(apply(space, (uint64_t)first * PAGE, (uint64_t)pages * PAGE, count, ranges));
    for (uint32_t i = 1; i < g_map.count; i++) {
      const Address_Map_Entry *a = &g_map.entries[i - 1], *b = &g_map.entries[i];
      CHECK(a->space < b->space || (a->space == b->space && a->gpu_va + a->size <= b->gpu_va));
    }
    /* A stretch, compared page by page. */
    const uint32_t from = (uint32_t)(sa_random(&state) % (PAGES - 8));
    uint32_t mapped = 0;
    while (mapped < 8 && model[space][from + mapped] != UINT64_MAX) mapped++;
    Gpu_Range out[9];
    const Error error = address_map_translate(&g_map, space, (uint64_t)from * PAGE + 5, 7 * PAGE,
                                              out, 9, &count);
    CHECK(error.code == (mapped == 8 ? RESULT_OK : RESULT_MEMORY_FAULT));
    uint64_t at = 5;
    for (uint32_t i = 0; error.code == RESULT_OK && i < count; i++) {
      for (uint64_t k = 0; k < out[i].size; k += k + PAGE < out[i].size ? PAGE : out[i].size) {
        CHECK(out[i].guest_pa + k == model[space][from + (at + k) / PAGE] + (at + k) % PAGE);
      }
      at += out[i].size;
    }
    CHECK(error.code != RESULT_OK || at == 5 + 7 * PAGE);
  }
}

int main(void) {
  CHECK_OK(layout_create());
  CHECK_OK(layout_guest_ram_commit(0, RAM));
  test_by_hand();
  test_bad_records();
  test_full();
  test_at_random();
  layout_destroy();
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
