/**
 * Shared memory: the pool (shared_memory.h), MapSharedMemory and
 * UnmapSharedMemory through hle_on_svc (svc_memory.h), and the service side
 * (service_handles.h). Results are literals from libnx's result.h.
 */
#define CHECK_NAME "shared_memory_test"
#include "check.h"

#include "hle/kernel/svc_memory.h"
#include "hle/services/service_handles.h"
#include "libnx_client.h"

#define SVC_SET_HEAP_SIZE 0x01u
#define SVC_QUERY_MEMORY 0x06u
#define SVC_MAP_SHARED_MEMORY 0x13u
#define SVC_UNMAP_SHARED_MEMORY 0x14u

#define INVALID_SIZE 0xCA01u
#define INVALID_ADDRESS 0xCC01u
#define OUT_OF_MEMORY 0xD001u
#define INVALID_STATE 0xD401u
#define INVALID_PERMISSION 0xD801u
#define INVALID_RANGE 0xDC01u
#define INVALID_HANDLE 0xE401u

#define PAGE VMM_PAGE_SIZE
#define SIZE (4 * PAGE)
#define PERM_R 1u
#define PERM_RW 3u
#define TYPE_SHARED 6u
#define JUNK 0xDEAD000000000000ull

static uint32_t map(uint32_t handle, uint64_t gva, uint64_t size, uint32_t perm) {
  regs()->x[0] = JUNK | handle;
  regs()->x[1] = gva;
  regs()->x[2] = size;
  regs()->x[3] = JUNK | perm;
  return svc(SVC_MAP_SHARED_MEMORY);
}

static uint32_t unmap(uint32_t handle, uint64_t gva, uint64_t size) {
  regs()->x[0] = JUNK | handle;
  regs()->x[1] = gva;
  regs()->x[2] = size;
  return svc(SVC_UNMAP_SHARED_MEMORY);
}

static HLE_Memory_Info query(uint64_t gva) {
  HLE_Memory_Info info;
  regs()->x[0] = g_scratch;
  regs()->x[2] = gva;
  CHECK(svc(SVC_QUERY_MEMORY) == 0);
  read_guest(g_scratch, &info, sizeof info);
  return info;
}

static bool is_mapped(uint64_t gva) {
  VMM_Region_Info info;
  CHECK_OK(vmm_query(emu.vmm, gva, &info));
  return info.is_mapped;
}

static uint32_t open_handle(uint32_t slot) {
  uint32_t handle = 0;
  CHECK_OK(handle_table_add(&emu.hle.handles, KERNEL_OBJECT_SHARED_MEMORY, slot, &handle));
  return handle;
}

static uint32_t new_object(uint64_t size, uint32_t perm) {
  uint32_t slot = SHARED_MEMORY_NO_SLOT;
  CHECK_OK(service_shared_memory_create(&emu.hle, size, perm, &slot));
  return slot;
}

/* Free address space in the ASLR region, `pages` long, page-aligned. */
static uint64_t free_range(void) {
  const Address_Space *as = &emu.process.address_space;
  uint64_t gva = as->aslr.base;
  for (;;) {
    VMM_Region_Info info;
    CHECK_OK(vmm_query(emu.vmm, gva, &info));
    const uint64_t left = info.base_gva + info.size - gva;
    const bool in_heap = gva + 64 * PAGE > as->heap.base && gva < as->heap.base + as->heap.size;
    const bool in_alias = gva + 64 * PAGE > as->alias.base && gva < as->alias.base + as->alias.size;
    if (!info.is_mapped && left >= 64 * PAGE && !in_heap && !in_alias) return gva + 16 * PAGE;
    if (in_heap) {
      gva = as->heap.base + as->heap.size;
    } else if (in_alias) {
      gva = as->alias.base + as->alias.size;
    } else {
      gva = info.base_gva + info.size;
    }
    CHECK(gva + 64 * PAGE <= as->aslr.base + as->aslr.size);
  }
}

static void test_pool(void) {
  Shared_Memory_Pool pool;
  shared_memory_pool_init(&pool);
  CHECK(shared_memory_pool_get(&pool, 0) == NULL);
  CHECK(shared_memory_pool_find_mapping(&pool, 0) == NULL);
  CHECK(shared_memory_pool_create(&pool, 0, 0, PERM_R) == SHARED_MEMORY_NO_SLOT);
  CHECK(shared_memory_pool_create(NULL, 0, PAGE, PERM_R) == SHARED_MEMORY_NO_SLOT);
  CHECK(!shared_memory_pool_add_mapping(&pool, 0, PAGE));

  for (uint32_t i = 0; i < SHARED_MEMORY_POOL_CAPACITY; i++) {
    CHECK(shared_memory_pool_create(&pool, i * PAGE, PAGE, PERM_R) == i);
  }
  CHECK(shared_memory_pool_create(&pool, 0, PAGE, PERM_R) == SHARED_MEMORY_NO_SLOT);
  const Shared_Memory *second = shared_memory_pool_get(&pool, 1);
  CHECK(second && second->pa == PAGE && second->size == PAGE && second->guest_perm == PERM_R);
  CHECK(shared_memory_pool_get(&pool, SHARED_MEMORY_POOL_CAPACITY) == NULL);
  CHECK(shared_memory_pool_get(&pool, SHARED_MEMORY_NO_SLOT) == NULL);

  for (uint32_t i = 0; i < SHARED_MEMORY_MAX_MAPPINGS; i++) {
    CHECK(shared_memory_pool_add_mapping(&pool, i % 2, (uint64_t)(100 + 2 * i) * PAGE));
  }
  CHECK(!shared_memory_pool_add_mapping(&pool, 0, 0x900 * PAGE));
  CHECK(shared_memory_pool_find_mapping(&pool, 102 * PAGE)->slot == 1);
  CHECK(shared_memory_pool_find_mapping(&pool, 103 * PAGE - 1)->gva == 102 * PAGE);
  CHECK(shared_memory_pool_find_mapping(&pool, 103 * PAGE) == NULL);
  CHECK(!shared_memory_pool_remove_mapping(&pool, 0, 102 * PAGE)); /* slot 1's */
  CHECK(!shared_memory_pool_remove_mapping(&pool, 1, 102 * PAGE + 1));
  CHECK(shared_memory_pool_remove_mapping(&pool, 1, 102 * PAGE));
  CHECK(!shared_memory_pool_remove_mapping(&pool, 1, 102 * PAGE));
  CHECK(shared_memory_pool_find_mapping(&pool, 102 * PAGE) == NULL);
  CHECK(shared_memory_pool_add_mapping(&pool, 0, 0x900 * PAGE));
}

static void test_create(void) {
  load_program();
  uint32_t slot = 7;
  CHECK_CODE(service_shared_memory_create(NULL, SIZE, PERM_R, &slot), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(service_shared_memory_create(&emu.hle, SIZE, PERM_R, NULL), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(service_shared_memory_create(&emu.hle, 0, PERM_R, &slot), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(service_shared_memory_create(&emu.hle, PAGE + 1, PERM_R, &slot), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(service_shared_memory_create(&emu.hle, SIZE, 0, &slot), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(service_shared_memory_create(&emu.hle, SIZE, 5, &slot), RESULT_INVALID_ARGUMENT);
  CHECK(slot == 7 && emu.shared_pages.used_bytes == 0);
  CHECK(service_shared_memory_bytes(&emu.hle, 0) == NULL);

  CHECK_CODE(service_shared_memory_create(&emu.hle, LAYOUT_GUEST_RAM_SHARED_SIZE + PAGE, PERM_R, &slot),
             RESULT_OUT_OF_MEMORY);
  for (uint32_t i = 0; i < SHARED_MEMORY_POOL_CAPACITY; i++) CHECK(new_object(PAGE, PERM_R) == i);
  const uint64_t used = emu.shared_pages.used_bytes;
  CHECK_CODE(service_shared_memory_create(&emu.hle, PAGE, PERM_R, &slot), RESULT_OUT_OF_MEMORY);
  CHECK(emu.shared_pages.used_bytes == used); /* the pages went back */
  emulator_unload_program(&emu);
}

/* Every check, in the header's order: each call is also wrong in every
 * later way it can be. */
static void test_checks(void) {
  load_program();
  regs()->x[1] = 0x200000;
  CHECK(svc(SVC_SET_HEAP_SIZE) == 0);
  const uint32_t handle = open_handle(new_object(SIZE, PERM_R));
  const uint64_t gva = free_range();
  const Address_Space *as = &emu.process.address_space;
  const uint64_t wrap = 0ull - 2 * PAGE;

  CHECK(map(0, gva + 1, 1, 2) == INVALID_ADDRESS && unmap(0, gva + 1, 1) == INVALID_ADDRESS);
  CHECK(map(0, gva, 1, 2) == INVALID_SIZE && unmap(0, gva, 1) == INVALID_SIZE);
  CHECK(map(0, gva, 0, 2) == INVALID_SIZE && unmap(0, gva, 0) == INVALID_SIZE);
  CHECK(map(0, wrap, SIZE, 2) == INVALID_STATE && unmap(0, wrap, SIZE) == INVALID_STATE);
  const uint32_t bad_perms[] = {0, 2, 4, 5, 7, 0x10000000};
  for (uint32_t i = 0; i < 6; i++) CHECK(map(0, gva, SIZE, bad_perms[i]) == INVALID_PERMISSION);
  CHECK(map(0, 0, SIZE, PERM_R) == INVALID_HANDLE && unmap(0, 0, SIZE) == INVALID_HANDLE);
  CHECK(map(PROCESS_MAIN_THREAD_HANDLE, gva, SIZE, PERM_R) == INVALID_HANDLE); /* a thread */

  const uint64_t outside[] = {as->alias.base, as->heap.base, as->heap.base - PAGE,
                              as->heap.base + as->heap.size - PAGE,
                              as->aslr.base + as->aslr.size - PAGE};
  for (uint32_t i = 0; i < 5; i++) {
    CHECK(map(handle, outside[i], 2 * PAGE, PERM_RW) == INVALID_RANGE);
    CHECK(unmap(handle, outside[i], 2 * PAGE) == INVALID_RANGE);
  }
  CHECK(map(handle, gva, SIZE + PAGE, PERM_RW) == INVALID_SIZE);
  CHECK(map(handle, gva, SIZE - PAGE, PERM_RW) == INVALID_SIZE);
  CHECK(unmap(handle, gva, SIZE - PAGE) == INVALID_SIZE);
  CHECK(map(handle, gva, SIZE, PERM_RW) == INVALID_PERMISSION);
  CHECK(map(handle, g_scratch, SIZE, PERM_R) == INVALID_STATE); /* the stack */
  CHECK(unmap(handle, gva, SIZE) == INVALID_STATE);             /* not mapped */
  CHECK(!is_mapped(gva) && shared_memory_pool_find_mapping(&emu.hle.shared_memory, gva) == NULL);

  /* Any page in the way, the last included. */
  CHECK(map(handle, gva, SIZE, PERM_R) == 0);
  CHECK(map(handle, gva - SIZE + PAGE, SIZE, PERM_R) == INVALID_STATE);
  CHECK(map(handle, gva + SIZE - PAGE, SIZE, PERM_R) == INVALID_STATE);
  CHECK(map(handle, gva, SIZE, PERM_R) == INVALID_STATE);
  CHECK(!is_mapped(gva - PAGE) && !is_mapped(gva + SIZE));
  emulator_unload_program(&emu);
}

static void test_sharing(void) {
  load_program();
  const uint32_t slot = new_object(SIZE, PERM_R);
  uint8_t *bytes = service_shared_memory_bytes(&emu.hle, slot);
  CHECK(bytes != NULL);
  for (uint64_t i = 0; i < SIZE; i++) CHECK(bytes[i] == 0);
  const uint32_t handle = open_handle(slot);
  const uint64_t gva = free_range();
  CHECK(map(handle, gva, SIZE, PERM_R) == 0);

  bytes[0] = 0x11;
  bytes[SIZE - 1] = 0x22;
  uint8_t seen[2] = {0, 0};
  read_guest(gva, &seen[0], 1);
  read_guest(gva + SIZE - 1, &seen[1], 1);
  CHECK(seen[0] == 0x11 && seen[1] == 0x22);
  CHECK(!error_is_ok(vmm_write_block(emu.vmm, gva, seen, 1))); /* read-only */
  CHECK(bytes[0] == 0x11);

  /* The mapping and the object outlive the handle; another handle names the
   * same object and can unmap it, at the exact address only. */
  CHECK(close_handle(handle) == 0 && close_handle(handle) == INVALID_HANDLE);
  bytes[1] = 0x33;
  read_guest(gva + 1, seen, 1);
  CHECK(seen[0] == 0x33);
  const uint32_t second = open_handle(slot);
  CHECK(map(second, gva + 2 * SIZE, SIZE, PERM_R) == 0);
  read_guest(gva + 2 * SIZE + 1, seen, 1);
  CHECK(seen[0] == 0x33);
  CHECK(unmap(second, gva + PAGE, SIZE) == INVALID_STATE && is_mapped(gva));
  CHECK(unmap(second, gva, SIZE) == 0 && !is_mapped(gva) && is_mapped(gva + 2 * SIZE));
  CHECK(unmap(second, gva, SIZE) == INVALID_STATE);
  CHECK(map(second, gva, SIZE, PERM_R) == 0); /* the address is free again */

  /* A writable object is one memory for both sides. */
  const uint32_t writable = new_object(PAGE, PERM_RW);
  const uint32_t third = open_handle(writable);
  CHECK(map(third, gva + SIZE, PAGE, PERM_R) == INVALID_PERMISSION);
  CHECK(map(third, gva + SIZE, PAGE, PERM_RW) == 0);
  write_guest(gva + SIZE + 5, "x", 1);
  CHECK(service_shared_memory_bytes(&emu.hle, writable)[5] == 'x');
  CHECK(unmap(second, gva + SIZE, SIZE) == INVALID_STATE); /* another object's */
  emulator_unload_program(&emu);
}

static void test_query(void) {
  load_program();
  const uint32_t handle = open_handle(new_object(SIZE, PERM_R));
  const uint32_t writable = open_handle(new_object(PAGE, PERM_RW));
  const uint64_t gva = free_range();
  CHECK(map(handle, gva, SIZE, PERM_R) == 0 && map(handle, gva + SIZE, SIZE, PERM_R) == 0);
  /* Two mappings side by side are two regions. */
  for (uint32_t i = 0; i < 2; i++) {
    const HLE_Memory_Info info = query(gva + i * SIZE + PAGE + 3);
    CHECK(info.addr == gva + i * SIZE && info.size == SIZE && info.type == TYPE_SHARED);
    CHECK(info.perm == PERM_R && info.attr == 0);
  }
  HLE_Memory_Info info = query(gva - PAGE);
  CHECK(info.type == 0 && info.addr + info.size == gva);
  info = query(gva + 2 * SIZE);
  CHECK(info.type == 0 && info.addr == gva + 2 * SIZE);

  /* Right behind the main thread's stack, with the same permission: neither
   * region runs into the other. */
  const Address_Region stack = emu.process.main_thread_stack;
  const uint64_t end = stack.base + stack.size;
  const uint32_t stack_type = query(stack.base).type;
  CHECK(stack_type != TYPE_SHARED && !is_mapped(end));
  CHECK(map(writable, end, PAGE, PERM_RW) == 0);
  info = query(end);
  CHECK(info.addr == end && info.size == PAGE && info.type == TYPE_SHARED && info.perm == PERM_RW);
  info = query(end - 1);
  CHECK(info.type == stack_type && info.addr + info.size == end);

  /* In the TLS region: the next TLS page steps over it. */
  const uint64_t tls_page = (emu.main_thread.tls_gva & ~(uint64_t)VMM_PAGE_OFFSET_MASK) + PAGE;
  CHECK(unmap(writable, end, PAGE) == 0 && map(writable, tls_page, PAGE, PERM_RW) == 0);
  info = query(tls_page + 8);
  CHECK(info.addr == tls_page && info.size == PAGE && info.type == TYPE_SHARED);
  info = query(tls_page - 1);
  CHECK(info.type != TYPE_SHARED && info.addr + info.size == tls_page);
  uint64_t block = 0;
  for (uint32_t i = 0; i < TLS_BLOCKS_PER_PAGE; i++) {
    CHECK_OK(tls_allocate(&emu.process.tls, &block));
  }
  CHECK(block == tls_page + PAGE);
  emulator_unload_program(&emu);
}

static void test_full_table(void) {
  load_program();
  const uint32_t handle = open_handle(new_object(PAGE, PERM_R));
  const uint64_t gva = free_range();
  for (uint32_t i = 0; i < SHARED_MEMORY_MAX_MAPPINGS; i++) {
    CHECK(map(handle, gva + 2 * i * PAGE, PAGE, PERM_R) == 0);
  }
  const uint64_t next = gva + 2 * SHARED_MEMORY_MAX_MAPPINGS * PAGE;
  CHECK(map(handle, next, PAGE, PERM_R) == OUT_OF_MEMORY && !is_mapped(next));
  CHECK(unmap(handle, gva, PAGE) == 0 && map(handle, next, PAGE, PERM_R) == 0);
  emulator_unload_program(&emu);
}

/* A program that leaves everything mapped, then another. */
static void test_unload(void) {
  uint64_t gva = 0;
  for (uint32_t cycle = 0; cycle < 3; cycle++) {
    load_program();
    CHECK(emu.shared_pages.used_bytes == 0);
    const uint32_t slot = new_object(SIZE, PERM_RW);
    CHECK(slot == 0);
    if (cycle == 0) gva = free_range();
    CHECK(!is_mapped(gva) && query(gva).type == 0);
    const uint32_t handle = open_handle(slot);
    CHECK(map(handle, gva, SIZE, PERM_RW) == 0);
    uint8_t page[PAGE];
    for (uint64_t at = 0; at < SIZE; at += PAGE) {
      read_guest(gva + at, page, sizeof page);
      for (uint32_t i = 0; i < PAGE; i++) CHECK(page[i] == 0);
      memset(page, 0xEE, sizeof page);
      write_guest(gva + at, page, sizeof page);
    }
    emulator_unload_program(&emu);
    CHECK(!is_mapped(gva));
  }
}

int main(void) {
  test_pool();
  CHECK_OK(emulator_create(&emu));
  test_create();
  test_checks();
  test_sharing();
  test_query();
  test_full_table();
  test_unload();
  emulator_destroy(&emu);
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
