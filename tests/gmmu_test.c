/**
 * core/gpu/memory/gmmu unit test: the mapping table, and translation through
 * it and the softmmu.
 */
#define CHECK_NAME "gmmu_test"
#include "check.h"

#include "common/layout.h"
#include "gpu/memory/gmmu.h"

#include <string.h>

#define PAGE VMM_PAGE_SIZE
#define GVA ((uint64_t)0x08000000)
#define TOP ((uint64_t)1 << 40)
#define RW VMM_PERM_RW

static Gmmu g_gmmu;

static void test_table(void) {
  Gmmu *g = &g_gmmu;
  memset(g, 0, sizeof *g);
  CHECK(!gmmu_find(g, 0, 0) && !gmmu_unmap(g, 0, 0));
  CHECK_CODE(gmmu_map(g, 0, 0x1000, 0, GVA), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(gmmu_map(g, 8, 0x1000, PAGE, GVA), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(gmmu_map(g, 0, TOP, PAGE, GVA), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(gmmu_map(g, 0, TOP - PAGE, 2 * PAGE, GVA), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(gmmu_map(g, 0, PAGE, UINT64_MAX, GVA), RESULT_INVALID_ARGUMENT);
  CHECK(g->count == 0);

  /* Not in address order, and the same addresses in two spaces. */
  CHECK_OK(gmmu_map(g, 1, 0x20000, 0x3000, GVA + 0x20000));
  CHECK_OK(gmmu_map(g, 0, 0x20000, 0x2000, GVA));
  CHECK_OK(gmmu_map(g, 1, 0x10000, 0x1000, GVA + 0x10000));
  CHECK_OK(gmmu_map(g, 7, TOP - PAGE, PAGE, GVA + 0x30000));
  CHECK(gmmu_find(g, 1, 0x20000)->gpu_va == 0x20000 && gmmu_find(g, 1, 0x22FFF)->gpu_va == 0x20000);
  CHECK(!gmmu_find(g, 1, 0x23000) && !gmmu_find(g, 1, 0x1FFFF) && !gmmu_find(g, 1, 0));
  CHECK(gmmu_find(g, 1, 0x10FFF)->gpu_va == 0x10000 && !gmmu_find(g, 1, 0x11000));
  CHECK(gmmu_find(g, 0, 0x21FFF)->gva == GVA && !gmmu_find(g, 0, 0x22000));
  CHECK(!gmmu_find(g, 2, 0x20000) && gmmu_find(g, 7, TOP - 1)->gpu_va == TOP - PAGE);

  /* Overlap: at the start, the end, inside, around; touching is fine. */
  CHECK_CODE(gmmu_map(g, 1, 0x20000, 0x1000, GVA), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(gmmu_map(g, 1, 0x22000, 0x2000, GVA), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(gmmu_map(g, 1, 0x22FFF, 1, GVA), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(gmmu_map(g, 1, 0x1F000, 0x1001, GVA), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(gmmu_map(g, 1, 0x1F000, 0x9000, GVA), RESULT_INVALID_ARGUMENT);
  CHECK_OK(gmmu_map(g, 1, 0x1F000, 0x1000, GVA + 0x1F000));
  CHECK_OK(gmmu_map(g, 1, 0x23000, 0x1000, GVA + 0x23000));
  CHECK(gmmu_find(g, 1, 0x1FFFF)->gpu_va == 0x1F000 &&
        gmmu_find(g, 1, 0x20000)->gpu_va == 0x20000 &&
        gmmu_find(g, 1, 0x23000)->gpu_va == 0x23000);

  CHECK(!gmmu_unmap(g, 1, 0x21000)); /* not a start */
  CHECK(gmmu_unmap(g, 1, 0x20000) && !gmmu_find(g, 1, 0x20000) && !gmmu_find(g, 1, 0x22FFF));
  CHECK(gmmu_find(g, 1, 0x1FFFF) && gmmu_find(g, 1, 0x23000));
  gmmu_unmap_space(g, 1);
  CHECK(g->count == 2 && gmmu_find(g, 0, 0x20000) && gmmu_find(g, 7, TOP - 1));
  gmmu_unmap_space(g, 7);
  gmmu_unmap_space(g, 3);
  CHECK(g->count == 1 && gmmu_find(g, 0, 0x20000));
}

static void test_full(void) {
  Gmmu *g = &g_gmmu;
  memset(g, 0, sizeof *g);
  /* Even slots first, then odd ones between them. */
  for (uint64_t pass = 0; pass < 2; pass++) {
    for (uint64_t i = pass; i < GMMU_MAPPING_CAPACITY; i += 2) {
      CHECK_OK(gmmu_map(g, 3, i * PAGE, PAGE, GVA + i * PAGE));
    }
  }
  CHECK_CODE(gmmu_map(g, 3, (uint64_t)GMMU_MAPPING_CAPACITY * PAGE, PAGE, GVA),
             RESULT_OUT_OF_MEMORY);
  for (uint64_t i = 0; i < GMMU_MAPPING_CAPACITY; i++) {
    CHECK(gmmu_find(g, 3, i * PAGE + PAGE - 1)->gva == GVA + i * PAGE);
  }
  CHECK(!gmmu_find(g, 3, (uint64_t)GMMU_MAPPING_CAPACITY * PAGE));
}

static void test_translate(VMM_Context *vmm) {
  Gmmu *g = &g_gmmu;
  memset(g, 0, sizeof *g);
  /* Guest pages 0-3: physical 0x10000, 0x11000, 0x40000, 0x12000.
   * Page 4 is read-only, page 5 has no access, page 6 is not mapped. */
  static const uint64_t k_pa[] = {0x10000, 0x11000, 0x40000, 0x12000, 0x50000, 0x51000};
  static const uint32_t k_perms[] = {RW, RW, RW, RW, VMM_PERM_R, VMM_PERM_NONE};
  for (uint64_t i = 0; i < 6; i++) CHECK_OK(vmm_map(vmm, GVA + i * PAGE, k_pa[i], PAGE, k_perms[i]));
  CHECK_OK(gmmu_map(g, 2, 0x100000, 7 * PAGE, GVA));
  /* The next GPU addresses: page 3 again, then page 2. */
  CHECK_OK(gmmu_map(g, 2, 0x107000, PAGE, GVA + 3 * PAGE));
  CHECK_OK(gmmu_map(g, 2, 0x108000, PAGE, GVA + 2 * PAGE));

  Gpu_Range out[4];
  uint32_t count = 99;
  memset(out, 0xEE, sizeof out);
  CHECK_OK(gmmu_translate(g, vmm, 2, 0x100010, 0x20, RW, out, 4, &count));
  CHECK(count == 1 && out[0].guest_pa == 0x10010 && out[0].size == 0x20);
  CHECK_OK(gmmu_translate(g, vmm, 2, 0x100800, 0x3000, RW, out, 4, &count));
  CHECK(count == 3 && out[0].guest_pa == 0x10800 && out[0].size == 0x1800 &&
        out[1].guest_pa == 0x40000 && out[1].size == 0x1000 && out[2].guest_pa == 0x12000 &&
        out[2].size == 0x800);
  CHECK_OK(gmmu_translate(g, vmm, 2, 0x100800, 0x3000, RW, out, 3, &count));
  CHECK_CODE(gmmu_translate(g, vmm, 2, 0x100800, 0x3000, RW, out, 2, &count),
             RESULT_NOT_CONTIGUOUS);
  /* From one mapping into the next. */
  CHECK_OK(gmmu_translate(g, vmm, 2, 0x107FF0, 0x20, RW, out, 4, &count));
  CHECK(count == 2 && out[0].guest_pa == 0x12FF0 && out[0].size == 0x10 &&
        out[1].guest_pa == 0x40000 && out[1].size == 0x10);
  /* Neighbors in physical memory merge across mappings too. */
  CHECK_OK(gmmu_map(g, 3, 0, 2 * PAGE, GVA));
  CHECK_OK(gmmu_map(g, 3, 2 * PAGE, PAGE, GVA + 3 * PAGE));
  CHECK_OK(gmmu_translate(g, vmm, 3, 0, 3 * PAGE, RW, out, 1, &count));
  CHECK(count == 1 && out[0].guest_pa == 0x10000 && out[0].size == 3 * PAGE);

  count = 99;
  CHECK_OK(gmmu_translate(g, vmm, 2, 0x104000, PAGE, VMM_PERM_R, out, 4, &count));
  count = 99;
  CHECK_CODE(gmmu_translate(g, vmm, 2, 0x104000, PAGE, RW, out, 4, &count), RESULT_MEMORY_FAULT);
  CHECK_CODE(gmmu_translate(g, vmm, 2, 0x105000, 1, VMM_PERM_R, out, 4, &count),
             RESULT_MEMORY_FAULT);
  CHECK_CODE(gmmu_translate(g, vmm, 2, 0x106000, 1, VMM_PERM_R, out, 4, &count),
             RESULT_MEMORY_FAULT);
  CHECK_CODE(gmmu_translate(g, vmm, 2, 0x108FFF, 2, RW, out, 4, &count), RESULT_MEMORY_FAULT);
  CHECK_CODE(gmmu_translate(g, vmm, 1, 0x100000, 1, RW, out, 4, &count), RESULT_MEMORY_FAULT);
  CHECK_CODE(gmmu_translate(g, vmm, 2, 0x100000, 0, RW, out, 4, &count), RESULT_INVALID_ARGUMENT);
  CHECK(count == 99);

  /* Reading follows the same path. */
  uint8_t data[0x3000], back[0x3000];
  for (uint32_t i = 0; i < sizeof data; i++) data[i] = (uint8_t)(i * 7u + (i >> 8));
  CHECK_OK(vmm_write_block(vmm, GVA + 0x800, data, sizeof data));
  memset(back, 0, sizeof back);
  CHECK_OK(gmmu_read(g, vmm, 2, 0x100800, back, sizeof back));
  CHECK(memcmp(back, data, sizeof back) == 0);
  CHECK_OK(gmmu_read(g, vmm, 2, 0x107FF0, back, 0x20)); /* page 3's end, page 2's start */
  CHECK_OK(vmm_read_block(vmm, GVA + 4 * PAGE - 0x10, data, 0x10));
  CHECK_OK(vmm_read_block(vmm, GVA + 2 * PAGE, data + 0x10, 0x10));
  CHECK(memcmp(back, data, 0x20) == 0);
  memset(back, 0x5A, sizeof back);
  CHECK_CODE(gmmu_read(g, vmm, 2, 0x108FF0, back, 0x20), RESULT_MEMORY_FAULT);
  CHECK_CODE(gmmu_read(g, vmm, 2, 0x104FF0, back, 0x20), RESULT_MEMORY_FAULT);
  for (uint32_t i = 0; i < 0x20; i++) CHECK(back[i] == 0x5A);
  CHECK_OK(gmmu_read(g, vmm, 2, 0, back, 0));
}

static void expect_change(uint32_t space, uint64_t gpu_va, uint64_t size) {
  Gmmu_Change change = {0};
  CHECK(gmmu_next_change(&g_gmmu, &change));
  CHECK(change.space == space && change.gpu_va == gpu_va && change.size == size);
}

static void test_changes(void) {
  Gmmu *g = &g_gmmu;
  Gmmu_Change change;
  memset(g, 0, sizeof *g);
  CHECK(!gmmu_next_change(g, &change));
  gmmu_change_published(g, 1);
  CHECK_OK(gmmu_map(g, 1, 0x20000, 0x3000, GVA));
  CHECK_OK(gmmu_map(g, 0, 0x10000, 0x1000, GVA));
  CHECK_CODE(gmmu_map(g, 0, 0x10000, 0x1000, GVA), RESULT_INVALID_ARGUMENT); /* changes nothing */
  CHECK(!gmmu_unmap(g, 1, 0x21000) && gmmu_unmap(g, 1, 0x20000));
  gmmu_unmap_space(g, 5); /* nor does this */
  gmmu_unmap_space(g, 0);
  expect_change(1, 0x20000, 0x3000);
  gmmu_change_published(g, 0x1000);
  expect_change(1, 0x21000, 0x2000);
  gmmu_change_published(g, 0x2000);
  expect_change(0, 0x10000, 0x1000);
  gmmu_change_published(g, 0x1000);
  expect_change(1, 0x20000, 0x3000);
  gmmu_change_published(g, 0x3000);
  expect_change(0, 0, TOP);
  gmmu_change_published(g, TOP);
  CHECK(!gmmu_next_change(g, &change));

  /* As many as there is room for, around the end of the ring; then too many. */
  for (uint32_t i = 0; i < GMMU_CHANGE_CAPACITY; i++) {
    CHECK_OK(gmmu_map(g, 2 + i % 2, i * PAGE, PAGE, GVA));
  }
  expect_change(2, 0, PAGE);
  CHECK_OK(gmmu_map(g, 6, 0, PAGE, GVA));
  expect_change(2, 0, TOP);
  gmmu_change_published(g, TOP);
  expect_change(3, 0, TOP);
  gmmu_change_published(g, TOP);
  expect_change(6, 0, PAGE);
  gmmu_change_published(g, PAGE);
  CHECK(!gmmu_next_change(g, &change));

  CHECK(gmmu_find_next(g, 2, 0)->gpu_va == 0 && gmmu_find_next(g, 2, PAGE)->gpu_va == 2 * PAGE &&
        gmmu_find_next(g, 2, 2 * PAGE + 5)->gpu_va == 2 * PAGE);
  CHECK(!gmmu_find_next(g, 6, PAGE) && !gmmu_find_next(g, 4, 0) && !gmmu_find_next(g, 7, 0));
}

int main(void) {
  CHECK_OK(layout_create());
  CHECK_OK(layout_guest_ram_commit(0, 0x100000));
  VMM_Context *vmm = vmm_create();
  CHECK(vmm);
  test_table();
  test_full();
  test_changes();
  test_translate(vmm);
  vmm_destroy(vmm);
  layout_destroy();
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
