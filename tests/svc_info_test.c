/**
 * core/hle/kernel/svc_info unit test: GetInfo driven through hle_on_svc
 * over a loaded NRO - every answered type, the kernel's order of checks,
 * the types that are refused, and the arithmetic libnx does at startup.
 * Backend-independent, except the last test: a guest program that makes
 * the queries itself, on a backend that executes.
 */
#define CHECK_NAME "svc_info_test"
#include "check.h"

#include "emulator.h"
#include "hle/kernel/svc_info.h"
#include "hle/kernel/thread.h"
#include "loader_fixtures.h"

#include <string.h>

#define SVC_SET_HEAP_SIZE 0x01u
#define SVC_CREATE_THREAD 0x08u
#define SVC_CLOSE_HANDLE 0x16u
#define SVC_GET_INFO 0x29u
#define CURRENT_PROCESS HANDLE_PSEUDO_CURRENT_PROCESS
#define MIB ((uint64_t)1024 * 1024)
#define APPLICATION_POOL ((uint64_t)3285 * MIB) /* DESIGN.md §4, stated independently */
#define HEAP_BYTES (2 * PROCESS_HEAP_SIZE_GRANULE)
#define SYSTEM_RESOURCE_BYTES ((uint32_t)(16 * MIB))
#define PROGRAM_ID 0x0100000000043000ull
#define UNTOUCHED 0xA5A5A5A5A5A5A5A5ull
#define SEED 0x1234ull

static Emulator emu;

static void load(const void *text, uint32_t text_size, uint64_t seed) {
  Fixture_NRO_Params params;
  memset(&params, 0, sizeof(params));
  params.text = text;
  params.text_size = text_size;
  Fixture_Buffer image;
  fixture_build_nro(&params, &image);
  const Byte_Source source = byte_source_from_memory(image.bytes, image.size);
  CHECK_OK(emulator_load_nro(&emu, &source, seed));
  fixture_buffer_free(&image);
}

static CPU_Register_File *regs(void) {
  return emu.cpu_backend->get_register_file(emu.cpu_state);
}

/* The Result; *out is X1 afterwards. X1's high half carries junk going in:
 * the kernel reads W1 and W2. */
static uint32_t get_info(uint32_t type, uint32_t handle, uint64_t subtype, uint64_t *out) {
  CPU_Register_File *r = regs();
  r->x[0] = UNTOUCHED;
  r->x[1] = 0xDEAD000000000000ull | type;
  r->x[2] = 0xDEAD000000000000ull | handle;
  r->x[3] = subtype;
  hle_on_svc(emu.cpu_state, SVC_GET_INFO, &emu.hle);
  if (out) *out = r->x[1];
  CHECK(r->x[0] <= UINT32_MAX);
  return (uint32_t)r->x[0];
}

static uint64_t process_value(uint32_t type) {
  uint64_t value = UNTOUCHED;
  CHECK(get_info(type, CURRENT_PROCESS, 0, &value) == HLE_RESULT_SUCCESS);
  return value;
}

static uint32_t set_heap_size(uint64_t size) {
  regs()->x[1] = size;
  hle_on_svc(emu.cpu_state, SVC_SET_HEAP_SIZE, &emu.hle);
  return (uint32_t)regs()->x[0];
}

static void test_regions(void) {
  const Address_Space *space = &emu.process.address_space;
  CHECK(process_value(2) == space->alias.base && process_value(3) == space->alias.size);
  CHECK(process_value(4) == space->heap.base && process_value(5) == space->heap.size);
  CHECK(process_value(12) == space->aslr.base && process_value(13) == space->aslr.size);
  CHECK(process_value(14) == space->stack.base && process_value(15) == space->stack.size);
  CHECK(process_value(28) == 0); /* AliasRegionExtraSize */
  /* The Horizon 39-bit map, as literals: a wrong Address_Space field would
   * otherwise agree with itself. */
  CHECK(process_value(12) == 0x8000000 && process_value(13) == 0x7FF8000000ull);
  CHECK(process_value(3) == 0x1000000000ull && process_value(5) == 0x180000000ull);
  CHECK(process_value(15) == 0x80000000ull);
}

static void test_masks_and_identity(void) {
  CHECK(process_value(0) == 0x7);                     /* cores 0 to 2 */
  CHECK(process_value(1) == 0xFFFFFFFFFF000000ull);   /* priorities 24 to 63 */
  CHECK(process_value(23) == 1);                      /* homebrew loads as an application */

  NPDM *npdm = &emu.process.npdm;
  const NPDM saved = *npdm;
  npdm->program_id = PROGRAM_ID;
  npdm->capabilities.program_type = NPDM_PROGRAM_TYPE_APPLET;
  npdm->capabilities.highest_priority = 28;
  npdm->capabilities.lowest_priority = 44;
  CHECK(process_value(18) == PROGRAM_ID);
  CHECK(process_value(23) == 0);
  CHECK(process_value(1) == 0x00001FFFF0000000ull); /* 28 to 44 */
  npdm->capabilities.has_thread_info = false;
  CHECK(process_value(1) == UINT64_MAX);
  *npdm = saved;
}

static void test_memory_accounting(void) {
  const uint64_t image_and_stack =
      emu.process.modules[0].image_size + PROCESS_NRO_MAIN_THREAD_STACK_SIZE;
  CHECK(process_value(6) == APPLICATION_POOL && process_value(21) == APPLICATION_POOL);
  CHECK(process_value(7) == image_and_stack && process_value(22) == image_and_stack);
  CHECK(process_value(16) == 0 && process_value(17) == 0);

  /* Used follows the heap both ways; the allocator's high-water mark would not. */
  CHECK(set_heap_size(HEAP_BYTES) == HLE_RESULT_SUCCESS);
  CHECK(process_value(7) == image_and_stack + HEAP_BYTES);
  CHECK(process_value(6) == APPLICATION_POOL);
  CHECK(set_heap_size(0) == HLE_RESULT_SUCCESS);
  CHECK(process_value(7) == image_and_stack);

  /* What is left of the pool can really be allocated. */
  CHECK(page_allocator_free_bytes(&emu.pages) >= process_value(6) - process_value(7));

  /* The system resource counts as used, and the non-system pair leaves it out. */
  emu.process.npdm.system_resource_size = SYSTEM_RESOURCE_BYTES;
  CHECK(process_value(16) == SYSTEM_RESOURCE_BYTES && process_value(17) == 0);
  CHECK(process_value(6) == APPLICATION_POOL);
  CHECK(process_value(7) == image_and_stack + SYSTEM_RESOURCE_BYTES);
  CHECK(process_value(21) == APPLICATION_POOL - SYSTEM_RESOURCE_BYTES);
  CHECK(process_value(22) == image_and_stack);
  emu.process.npdm.system_resource_size = UINT32_MAX; /* more than the pool */
  CHECK(process_value(21) == 0);
  emu.process.npdm.system_resource_size = 0;
}

static void test_free_threads(void) {
  CHECK(process_value(24) == THREAD_POOL_CAPACITY - 1); /* the main thread's slot */
  CPU_Register_File *r = regs();
  r->x[1] = emu.process.entry_point;
  r->x[2] = 0;
  r->x[3] = emu.process.main_thread_stack.base + PROCESS_NRO_MAIN_THREAD_STACK_SIZE / 2;
  r->x[4] = PROCESS_NRO_MAIN_THREAD_PRIORITY;
  r->x[5] = 0;
  hle_on_svc(emu.cpu_state, SVC_CREATE_THREAD, &emu.hle);
  CHECK(r->x[0] == HLE_RESULT_SUCCESS);
  const uint64_t handle = r->x[1];
  CHECK(process_value(24) == THREAD_POOL_CAPACITY - 2);
  r->x[0] = handle;
  hle_on_svc(emu.cpu_state, SVC_CLOSE_HANDLE, &emu.hle);
  CHECK(r->x[0] == HLE_RESULT_SUCCESS);
  CHECK(process_value(24) == THREAD_POOL_CAPACITY - 1);
}

static void test_random_entropy(void) {
  uint64_t words[PROCESS_RANDOM_ENTROPY_WORDS];
  for (uint32_t i = 0; i < PROCESS_RANDOM_ENTROPY_WORDS; i++) {
    CHECK(get_info(11, HANDLE_INVALID, i, &words[i]) == HLE_RESULT_SUCCESS);
    for (uint32_t j = 0; j < i; j++) CHECK(words[i] != words[j]);
  }
  CHECK(words[0] == 0xE220A8397B1DCDAFull); /* SplitMix64's first output for seed 0 */
  CHECK(get_info(11, HANDLE_INVALID, PROCESS_RANDOM_ENTROPY_WORDS, NULL) ==
        HLE_RESULT_INVALID_COMBINATION);
  /* The handle is checked before the subtype. */
  CHECK(get_info(11, CURRENT_PROCESS, 0, NULL) == HLE_RESULT_INVALID_HANDLE);
  CHECK(get_info(11, CURRENT_PROCESS, PROCESS_RANDOM_ENTROPY_WORDS, NULL) ==
        HLE_RESULT_INVALID_HANDLE);

  /* Another seed, other words; the same seed, the same words. */
  uint64_t first = 0;
  uint64_t again = 0;
  emulator_unload_program(&emu);
  load("", 0, SEED);
  CHECK(get_info(11, HANDLE_INVALID, 0, &first) == HLE_RESULT_SUCCESS);
  emulator_unload_program(&emu);
  load("", 0, SEED);
  CHECK(get_info(11, HANDLE_INVALID, 0, &again) == HLE_RESULT_SUCCESS);
  CHECK(first != words[0] && first == again);
}

static void test_checks(void) {
  static const uint32_t k_process_types[] = {0,  1,  2,  3,  4,  5,  6,  7,  12, 13, 14,
                                             15, 16, 17, 18, 20, 21, 22, 23, 24, 28};
  for (size_t i = 0; i < sizeof(k_process_types) / sizeof(k_process_types[0]); i++) {
    const uint32_t type = k_process_types[i];
    CHECK(get_info(type, HANDLE_INVALID, 0, NULL) == HLE_RESULT_INVALID_HANDLE);
    CHECK(get_info(type, HANDLE_PSEUDO_CURRENT_THREAD, 0, NULL) == HLE_RESULT_INVALID_HANDLE);
    CHECK(get_info(type, PROCESS_MAIN_THREAD_HANDLE, 0, NULL) == HLE_RESULT_INVALID_HANDLE);
    CHECK(get_info(type, CURRENT_PROCESS, 1, NULL) == HLE_RESULT_INVALID_COMBINATION);
    /* The subtype is checked before the handle. */
    CHECK(get_info(type, HANDLE_INVALID, 1, NULL) == HLE_RESULT_INVALID_COMBINATION);
  }

  uint64_t value = UNTOUCHED;
  CHECK(get_info(8, HANDLE_INVALID, 0, &value) == HLE_RESULT_SUCCESS && value == 0);
  CHECK(get_info(8, HANDLE_INVALID, 1, NULL) == HLE_RESULT_INVALID_COMBINATION);
  CHECK(get_info(8, CURRENT_PROCESS, 1, NULL) == HLE_RESULT_INVALID_HANDLE);

  /* Known to the kernel, not answered yet: never a silent success. */
  CHECK(get_info(20, CURRENT_PROCESS, 0, NULL) == HLE_RESULT_NOT_IMPLEMENTED);
  static const uint32_t k_unimplemented[] = {9, 10, 25, 26, 27, 34};
  for (size_t i = 0; i < sizeof(k_unimplemented) / sizeof(k_unimplemented[0]); i++) {
    CHECK(get_info(k_unimplemented[i], HANDLE_INVALID, 0, NULL) == HLE_RESULT_NOT_IMPLEMENTED);
  }

  static const uint32_t k_unknown[] = {19, 29, 33, 35, 36, 38, 0xF0000002u, UINT32_MAX};
  for (size_t i = 0; i < sizeof(k_unknown) / sizeof(k_unknown[0]); i++) {
    CHECK(get_info(k_unknown[i], CURRENT_PROCESS, 0, &value) == HLE_RESULT_INVALID_ENUM_VALUE);
    CHECK(value == (0xDEAD000000000000ull | k_unknown[i])); /* X1 untouched on failure */
  }
}

/* The queries libnx makes before main(), made by guest code. llvm-mc. */
static const uint32_t k_program[] = {
    0x528000C1u, /* mov w1, #6            TotalMemorySize */
    0x128FFFC2u, /* mov w2, #0xFFFF8001   the current process */
    0xAA1F03E3u, /* mov x3, xzr */
    0xD4000521u, /* svc #0x29 */
    0xAA0103F3u, /* mov x19, x1 */
    0x528000E1u, /* mov w1, #7            UsedMemorySize */
    0xD4000521u, /* svc #0x29 */
    0xCB010274u, /* sub x20, x19, x1      what __libnx_initheap sizes the heap from */
    0x52800161u, /* mov w1, #11           RandomEntropy, word 0 */
    0x2A1F03E2u, /* mov w2, wzr */
    0xD4000521u, /* svc #0x29 */
    0xAA0103F5u, /* mov x21, x1 */
    0xD4200000u, /* brk #0 */
};
#define PROGRAM_SVC_COUNT 3u

static void test_guest_program(void) {
  if (strcmp(emu.cpu_backend->name, "interpreter") != 0) {
    printf("[" CHECK_NAME "] backend '%s' does not execute; guest program skipped\n",
           emu.cpu_backend->name);
    return;
  }
  emulator_unload_program(&emu);
  load(k_program, sizeof(k_program), SEED);
  for (uint32_t i = 0; i < PROGRAM_SVC_COUNT; i++) CHECK(emulator_run(&emu, 1000) == CPU_EXIT_SVC);
  CHECK(emulator_run(&emu, 1000) == CPU_EXIT_BREAKPOINT);
  const CPU_Register_File *r = regs();
  CHECK(r->x[0] == HLE_RESULT_SUCCESS);
  CHECK(r->x[19] == APPLICATION_POOL);
  CHECK(r->x[20] == APPLICATION_POOL - emu.process.modules[0].image_size -
                        PROCESS_NRO_MAIN_THREAD_STACK_SIZE);
  CHECK(r->x[21] == emu.process.random_entropy[0] && r->x[21] != 0);
}

int main(void) {
  CHECK_OK(emulator_create(&emu));
  load("", 0, 0);
  test_regions();
  test_masks_and_identity();
  test_memory_accounting();
  test_free_threads();
  test_checks();
  test_random_entropy();
  test_regions(); /* again: ASLR is on since the last load */
  test_guest_program();
  emulator_destroy(&emu);
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
