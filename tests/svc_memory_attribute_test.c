/**
 * SetMemoryPermission and SetMemoryAttribute (svc_memory.h), driven through
 * hle_on_svc over a loaded NRO: the register ABI, the kernel's order of
 * checks, which memory qualifies, what QueryMemory reports, how the other
 * memory SVCs treat changed pages, and the two sequences libnx runs. Results
 * are literals from libnx's result.h, not hle.h's.
 */
#define CHECK_NAME "svc_memory_attribute_test"
#include "check.h"

#include "emulator.h"
#include "hle/kernel/svc_memory.h"
#include "loader_fixtures.h"

#include <string.h>

#define PAGE VMM_PAGE_SIZE
#define GRANULE PROCESS_HEAP_SIZE_GRANULE
#define HEAP_BYTES ((uint64_t)2 * GRANULE)
#define DATA_PAGES 5u /* one of .data, four of .bss */

/* SVC ids, libnx svc.s. */
#define SVC_SET_HEAP_SIZE 0x01u
#define SVC_SET_MEMORY_PERMISSION 0x02u
#define SVC_SET_MEMORY_ATTRIBUTE 0x03u
#define SVC_MAP_MEMORY 0x04u
#define SVC_UNMAP_MEMORY 0x05u
#define SVC_QUERY_MEMORY 0x06u
#define SVC_MAP_SHARED_MEMORY 0x13u
#define SVC_CREATE_TRANSFER_MEMORY 0x15u
#define SVC_CLOSE_HANDLE 0x16u

/* (description << 9) | 1, descriptions from libnx result.h. */
#define EXPECT_INVALID_SIZE 0xCA01u        /* 101 */
#define EXPECT_INVALID_ADDRESS 0xCC01u     /* 102 */
#define EXPECT_INVALID_STATE 0xD401u       /* 106 */
#define EXPECT_INVALID_PERMISSION 0xD801u  /* 108 */
#define EXPECT_INVALID_COMBINATION 0xE801u /* 116 */

/* libnx Permission, MemoryAttribute and MemoryType. */
#define PERM_NONE 0u
#define PERM_R 1u
#define PERM_RW 3u
#define UNCACHED 8u
#define LOCKED 0x10u
#define TYPE_CODE 3u
#define TYPE_DATA 4u
#define TYPE_HEAP 5u

#define JUNK 0xDEAD000000000000ull

static Emulator emu;
static uint64_t g_heap, g_data;

static uint32_t svc(uint32_t id, uint64_t x0, uint64_t x1, uint64_t x2, uint64_t x3) {
  CPU_Register_File *regs = emu.cpu_backend->get_register_file(emu.cpu_state);
  regs->x[0] = x0;
  regs->x[1] = x1;
  regs->x[2] = x2;
  regs->x[3] = x3;
  hle_on_svc(emu.cpu_state, id, &emu.hle);
  return (uint32_t)regs->x[0];
}

static uint32_t x1(void) {
  return (uint32_t)emu.cpu_backend->get_register_file(emu.cpu_state)->x[1];
}

/* The high halves of W registers carry junk: the kernel ignores them. */
static uint32_t set_permission(uint64_t addr, uint64_t size, uint32_t perm) {
  return svc(SVC_SET_MEMORY_PERMISSION, addr, size, JUNK | perm, JUNK);
}
static uint32_t set_attribute(uint64_t addr, uint64_t size, uint32_t mask, uint32_t attr) {
  return svc(SVC_SET_MEMORY_ATTRIBUTE, addr, size, JUNK | mask, JUNK | attr);
}
static uint32_t set_heap(uint64_t size) { return svc(SVC_SET_HEAP_SIZE, 0, size, 0, 0); }

static void load(void) {
  static const uint8_t k_text[PAGE] = {0};
  static const uint8_t k_rodata[PAGE] = {1};
  static const uint8_t k_data[PAGE] = {2};
  const Fixture_NRO_Params params = {.text = k_text,
                                     .text_size = sizeof k_text,
                                     .rodata = k_rodata,
                                     .rodata_size = sizeof k_rodata,
                                     .data = k_data,
                                     .data_size = sizeof k_data,
                                     .bss_size = (DATA_PAGES - 1u) * (uint32_t)PAGE};
  Fixture_Buffer image;
  fixture_build_nro(&params, &image);
  const Byte_Source source = byte_source_from_memory(image.bytes, image.size);
  CHECK_OK(emulator_load_nro(&emu, &source, 0));
  fixture_buffer_free(&image);
  CHECK(set_heap(HEAP_BYTES) == 0);
  g_heap = emu.process.address_space.heap.base;
  g_data = emu.process.modules[0].data.base;
  CHECK(emu.process.modules[0].data.size == DATA_PAGES * PAGE);
}

static void check_info(uint64_t addr, uint64_t base, uint64_t size, uint32_t type, uint32_t attr,
                       uint32_t perm) {
  const uint64_t out = emu.process.main_thread_stack.base; /* mapped RW, unused */
  HLE_Memory_Info info;
  CHECK(svc(SVC_QUERY_MEMORY, out, 0, addr, 0) == 0);
  CHECK_OK(vmm_read_block(emu.vmm, out, &info, sizeof info));
  CHECK(info.addr == base && info.size == size && info.type == type && info.attr == attr &&
        info.perm == perm && info.ipc_refcount == 0 && info.device_refcount == 0);
}

static void check_untouched(void) {
  check_info(g_data, g_data, DATA_PAGES * PAGE, TYPE_DATA, 0, PERM_RW);
  check_info(g_heap, g_heap, HEAP_BYTES, TYPE_HEAP, 0, PERM_RW);
}

/* Each row breaks one rule and, where it can, every later one too. */
static void test_order(void) {
  static const struct {
    uint64_t offset, size;
    uint32_t perm, mask, attr, permission_result, attribute_result;
  } k_rows[] = {
      {1, 1, 2, 1, 1, EXPECT_INVALID_ADDRESS, EXPECT_INVALID_ADDRESS},
      {0, 0, 2, 1, 1, EXPECT_INVALID_SIZE, EXPECT_INVALID_SIZE},
      {0, PAGE + 1, 2, 1, 1, EXPECT_INVALID_SIZE, EXPECT_INVALID_SIZE},
      {0, 0ull - PAGE, 2, 1, 1, EXPECT_INVALID_STATE, EXPECT_INVALID_STATE}, /* wraps */
      /* A bad permission, or mask and attributes, before the memory. */
      {HEAP_BYTES, PAGE, 2, 1, 1, EXPECT_INVALID_PERMISSION, EXPECT_INVALID_COMBINATION},
      {0, PAGE, 4, 2, 0, EXPECT_INVALID_PERMISSION, EXPECT_INVALID_COMBINATION},
      {0, PAGE, 5, 4, 4, EXPECT_INVALID_PERMISSION, EXPECT_INVALID_COMBINATION},
      {0, PAGE, 7, 0x20, 0, EXPECT_INVALID_PERMISSION, EXPECT_INVALID_COMBINATION},
      {0, PAGE, 0x10000001, 0, UNCACHED, EXPECT_INVALID_PERMISSION, EXPECT_INVALID_COMBINATION},
      {0, PAGE, 2, UNCACHED, LOCKED, EXPECT_INVALID_PERMISSION, EXPECT_INVALID_COMBINATION},
      {0, PAGE, 2, LOCKED, 0, EXPECT_INVALID_PERMISSION, EXPECT_INVALID_COMBINATION},
      {0, PAGE, 2, UNCACHED | LOCKED, UNCACHED, EXPECT_INVALID_PERMISSION,
       EXPECT_INVALID_COMBINATION},
      {HEAP_BYTES, PAGE, PERM_R, UNCACHED, UNCACHED, EXPECT_INVALID_STATE, EXPECT_INVALID_STATE},
      {HEAP_BYTES - PAGE, 2 * PAGE, PERM_R, UNCACHED, 0, EXPECT_INVALID_STATE,
       EXPECT_INVALID_STATE},
      {0, PAGE, PERM_RW, 0, 0, 0, 0}, /* fine, and changes nothing */
  };
  for (uint32_t i = 0; i < sizeof k_rows / sizeof k_rows[0]; i++) {
    const uint64_t addr = g_heap + k_rows[i].offset;
    CHECK(set_permission(addr, k_rows[i].size, k_rows[i].perm) == k_rows[i].permission_result);
    CHECK(set_attribute(addr, k_rows[i].size, k_rows[i].mask, k_rows[i].attr) ==
          k_rows[i].attribute_result);
    check_untouched();
  }
  /* Past the address space, without wrapping. */
  CHECK(set_permission(VMM_ADDRESS_SPACE_SIZE, PAGE, PERM_R) == EXPECT_INVALID_STATE);
  CHECK(set_attribute(VMM_ADDRESS_SPACE_SIZE, PAGE, UNCACHED, 0) == EXPECT_INVALID_STATE);
}

static void check_refused(uint64_t addr, uint64_t size) {
  VMM_Region_Info before, after;
  CHECK_OK(vmm_query(emu.vmm, addr, &before));
  CHECK(set_permission(addr, size, PERM_R) == EXPECT_INVALID_STATE);
  CHECK(set_permission(addr, size, PERM_RW) == EXPECT_INVALID_STATE);
  CHECK(set_attribute(addr, size, UNCACHED, UNCACHED) == EXPECT_INVALID_STATE);
  CHECK(set_attribute(addr, size, LOCKED, LOCKED) == EXPECT_INVALID_STATE);
  CHECK_OK(vmm_query(emu.vmm, addr, &after));
  CHECK(before.base_gva == after.base_gva && before.size == after.size &&
        before.perms == after.perms && before.attributes == after.attributes);
}

static void test_eligible(void) {
  const Process *process = &emu.process;
  const Process_Module *module = &process->modules[0];
  const uint64_t stack_end = process->main_thread_stack.base + process->main_thread_stack.size;
  check_refused(module->text.base, PAGE);
  check_refused(module->rodata.base, PAGE);
  check_refused(module->rodata.base, 2 * PAGE); /* and the start of the data */
  check_refused(g_data, (DATA_PAGES + 1u) * PAGE);
  check_refused(process->main_thread_stack.base, PAGE);
  check_refused(process->main_thread_tls_gva & ~(PAGE - 1), PAGE);
  check_refused(process->address_space.alias.base, PAGE); /* nothing there */

  /* A MapMemory pair, and transfer memory that stayed RW. */
  const uint64_t alias = stack_end + PAGE;
  CHECK(svc(SVC_MAP_MEMORY, alias, g_heap + PAGE, PAGE, 0) == 0);
  check_refused(alias, PAGE);
  check_refused(g_heap + PAGE, PAGE);
  check_refused(g_heap, 2 * PAGE);
  CHECK(svc(SVC_UNMAP_MEMORY, alias, g_heap + PAGE, PAGE, 0) == 0);
  CHECK(svc(SVC_CREATE_TRANSFER_MEMORY, 0, g_heap + PAGE, PAGE, PERM_RW) == 0);
  const uint32_t transfer = x1();
  check_refused(g_heap + PAGE, PAGE);
  check_refused(g_heap, 3 * PAGE);
  CHECK(svc(SVC_CLOSE_HANDLE, transfer, 0, 0, 0) == 0);

  /* Only module data can be locked. */
  CHECK(set_attribute(g_heap, PAGE, LOCKED, LOCKED) == EXPECT_INVALID_STATE);
  CHECK(set_attribute(g_heap, PAGE, LOCKED | UNCACHED, LOCKED | UNCACHED) == EXPECT_INVALID_STATE);
  check_untouched();

  /* Pages with two permissions, but not with two attributes. */
  CHECK(set_permission(g_heap, PAGE, PERM_R) == 0);
  check_refused(g_heap, 2 * PAGE);
  CHECK(set_permission(g_heap, PAGE, PERM_RW) == 0);
  CHECK(set_attribute(g_heap, PAGE, UNCACHED, UNCACHED) == 0);
  CHECK(set_attribute(g_heap, 2 * PAGE, UNCACHED, UNCACHED) == 0);
  check_info(g_heap, g_heap, 2 * PAGE, TYPE_HEAP, UNCACHED, PERM_RW);
  CHECK(set_attribute(g_heap, 3 * PAGE, UNCACHED, 0) == 0);
  check_untouched();
}

static void test_shared_memory(void) {
  uint64_t pa = 0;
  CHECK_OK(page_allocator_allocate(emu.hle.shared_pages, 1, &pa));
  const uint32_t slot = shared_memory_pool_create(&emu.hle.shared_memory, pa, PAGE, PERM_RW);
  uint32_t handle = 0;
  CHECK_OK(handle_table_add(&emu.hle.handles, KERNEL_OBJECT_SHARED_MEMORY, slot, &handle));
  const Address_Region stack = emu.process.address_space.stack;
  const uint64_t at = stack.base + stack.size - PAGE;
  CHECK(svc(SVC_MAP_SHARED_MEMORY, handle, at, PAGE, PERM_RW) == 0);
  check_refused(at, PAGE);
}

static void test_permissions(void) {
  static const uint32_t k_perms[] = {PERM_NONE, PERM_R, PERM_RW, PERM_R, PERM_NONE, PERM_RW};
  const uint64_t places[2] = {g_heap + PAGE, g_data + PAGE};
  for (uint32_t p = 0; p < 2; p++) {
    CHECK_OK(vmm_write8(emu.vmm, places[p], 0x5A));
    for (uint32_t i = 0; i < sizeof k_perms / sizeof k_perms[0]; i++) {
      CHECK(set_permission(places[p], 2 * PAGE, k_perms[i]) == 0);
      uint8_t byte = 0;
      CHECK(error_is_ok(vmm_read8(emu.vmm, places[p], &byte)) == (k_perms[i] != PERM_NONE));
      CHECK(k_perms[i] == PERM_NONE || byte == 0x5A);
      CHECK(error_is_ok(vmm_write8(emu.vmm, places[p] + 2 * PAGE - 1, 1)) ==
            (k_perms[i] == PERM_RW));
      if (k_perms[i] != PERM_RW) {
        check_info(places[p], places[p], 2 * PAGE, p ? TYPE_DATA : TYPE_HEAP, 0, k_perms[i]);
      }
    }
  }
  check_untouched();
}

/* libnx dynamic.c: read-only after relocation, then locked. */
static void test_relro(void) {
  const uint64_t rodata = emu.process.modules[0].rodata.base;
  CHECK(set_permission(g_data, 2 * PAGE, PERM_R) == 0);
  /* The same permission as .rodata in front of it, another type. */
  check_info(rodata, rodata, PAGE, TYPE_CODE, 0, PERM_R);
  check_info(g_data, g_data, 2 * PAGE, TYPE_DATA, 0, PERM_R);
  CHECK(set_attribute(g_data, 2 * PAGE, LOCKED, LOCKED) == 0);
  check_info(rodata, rodata, PAGE, TYPE_CODE, 0, PERM_R);
  check_info(g_data + PAGE, g_data, 2 * PAGE, TYPE_DATA, LOCKED, PERM_R);
  check_info(g_data + 2 * PAGE, g_data + 2 * PAGE, (DATA_PAGES - 2u) * PAGE, TYPE_DATA, 0,
             PERM_RW);

  uint8_t byte = 0;
  CHECK_OK(vmm_read8(emu.vmm, g_data, &byte));
  CHECK(byte == 2);
  CHECK_CODE(vmm_write8(emu.vmm, g_data, 0), RESULT_MEMORY_FAULT);
  CHECK(set_permission(g_data, PAGE, PERM_RW) == EXPECT_INVALID_STATE);
  CHECK(set_permission(g_data, 2 * PAGE, PERM_R) == EXPECT_INVALID_STATE);
  CHECK(set_permission(g_data + PAGE, 2 * PAGE, PERM_RW) == EXPECT_INVALID_STATE);
  CHECK(set_attribute(g_data, PAGE, LOCKED, 0) == EXPECT_INVALID_COMBINATION);
  /* Again is fine, and the other attribute stays free. */
  CHECK(set_attribute(g_data, 2 * PAGE, LOCKED, LOCKED) == 0);
  CHECK(set_attribute(g_data, PAGE, UNCACHED, UNCACHED) == 0);
  check_info(g_data, g_data, PAGE, TYPE_DATA, LOCKED | UNCACHED, PERM_R);
  CHECK(set_attribute(g_data, PAGE, UNCACHED, 0) == 0);
  check_info(g_data, g_data, 2 * PAGE, TYPE_DATA, LOCKED, PERM_R);

  /* RW and locked is still not for others to change. */
  CHECK(set_attribute(g_data + 3 * PAGE, PAGE, LOCKED, LOCKED) == 0);
  CHECK(svc(SVC_CREATE_TRANSFER_MEMORY, 0, g_data + 3 * PAGE, PAGE, PERM_NONE) ==
        EXPECT_INVALID_STATE);
}

/* libnx map.c: memory for the GPU is uncached while the nvmap object lives. */
static void test_gpu_memory(void) {
  const uint64_t last = g_heap + HEAP_BYTES - PAGE;
  const uint64_t alias =
      emu.process.main_thread_stack.base + emu.process.main_thread_stack.size + PAGE;
  static const struct {
    uint32_t perm, attr;
  } k_states[] = {{PERM_RW, UNCACHED}, {PERM_R, 0}, {PERM_NONE, 0}};
  for (uint32_t i = 0; i < sizeof k_states / sizeof k_states[0]; i++) {
    CHECK(set_permission(last, PAGE, k_states[i].perm) == 0);
    CHECK(set_attribute(last, PAGE, UNCACHED, k_states[i].attr) == 0);
    check_info(last, last, PAGE, TYPE_HEAP, k_states[i].attr, k_states[i].perm);
    CHECK(svc(SVC_CREATE_TRANSFER_MEMORY, 0, last, PAGE, PERM_NONE) == EXPECT_INVALID_STATE);
    CHECK(svc(SVC_MAP_MEMORY, alias, last, PAGE, 0) == EXPECT_INVALID_STATE);
    CHECK(svc(SVC_MAP_MEMORY, alias, last - PAGE, 2 * PAGE, 0) == EXPECT_INVALID_STATE);
    CHECK(emu.process.heap_borrow_count == 0);
    CHECK(set_heap(HEAP_BYTES - GRANULE) == EXPECT_INVALID_STATE);
    CHECK(emu.process.heap_size == HEAP_BYTES);
    CHECK(set_heap(HEAP_BYTES + GRANULE) == 0 && set_heap(HEAP_BYTES) == 0);
    check_info(last, last, PAGE, TYPE_HEAP, k_states[i].attr, k_states[i].perm);
    if (k_states[i].attr != 0) {
      CHECK(set_permission(last, PAGE, PERM_R) == EXPECT_INVALID_STATE);
    }
    CHECK(set_attribute(last, PAGE, UNCACHED, 0) == 0);
    CHECK(set_permission(last, PAGE, PERM_RW) == 0);
    CHECK(svc(SVC_MAP_MEMORY, alias, last, PAGE, 0) == 0);
    CHECK(svc(SVC_UNMAP_MEMORY, alias, last, PAGE, 0) == 0);
    CHECK(svc(SVC_CREATE_TRANSFER_MEMORY, 0, last, PAGE, PERM_NONE) == 0);
    CHECK(svc(SVC_CLOSE_HANDLE, x1(), 0, 0, 0) == 0);
    CHECK(set_heap(HEAP_BYTES - GRANULE) == 0 && set_heap(HEAP_BYTES) == 0);
  }
}

/* A program that ends with changed pages leaves nothing behind. (That the
 * pages themselves come back is svc_memory_test's.) */
static void test_unload(void) {
  for (uint32_t i = 0; i < 3; i++) {
    CHECK(set_permission(g_heap, PAGE, PERM_NONE) == 0);
    CHECK(set_permission(g_heap + PAGE, PAGE, PERM_R) == 0);
    CHECK(set_attribute(g_heap + 2 * PAGE, GRANULE, UNCACHED, UNCACHED) == 0);
    emulator_unload_program(&emu);
    load();
    check_untouched();
  }
}

int main(void) {
  CHECK_OK(emulator_create(&emu));
  load();
  check_untouched();
  test_order();
  test_eligible();
  test_permissions();
  test_gpu_memory();
  test_unload();
  test_relro();
  test_shared_memory();
  emulator_unload_program(&emu);
  emulator_destroy(&emu);
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
