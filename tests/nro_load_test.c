/**
 * Homebrew load path (DESIGN.md §12, §25 Phase 2): process_bootstrap_nro
 * and emulator_load_nro over a synthesized NRO, asserting the guest-visible
 * outcome through vmm only - mapping, permissions, bytes, the main thread's
 * entry state - plus rollback on failure and the NRO/NCA dispatch.
 *
 * When the configured backend actually executes code (the interpreter),
 * the last test is the Phase 2 proof of life in miniature: a program with
 * a real NRO header runs through the interpreter, makes the SetHeapSize
 * SVC, stores to and loads from the heap it was given, and stops at BRK.
 * Under the noop backend that part is skipped; everything else is
 * backend-independent.
 */
#define CHECK_NAME "nro_load_test"
#include "check.h"

#include "emulator.h"
#include "hle/kernel/process.h"
#include "loader_fixtures.h"

#include <string.h>

#define PAGE VMM_PAGE_SIZE
#define HEADER FIXTURE_NRO_HEADER_SIZE

/* The program: request a 2 MiB heap, write a marker into it, read it back,
 * record its own PC, stop. Assembled with LLVM; the encoding oracle for the
 * interpreter's own tests as well (tests/a64_vectors.inc). */
static const uint32_t k_program[] = {
    0xD2A00401u, /* mov  x1, #0x200000 */
    0xD4000021u, /* svc  #1            SetHeapSize: X1 = size in, heap base out */
    0xD297DDE2u, /* mov  x2, #0xbeef */
    0xF9000022u, /* str  x2, [x1] */
    0xF9400023u, /* ldr  x3, [x1] */
    0x10000004u, /* adr  x4, .         X4 = address of this instruction */
    0xD4200000u, /* brk  #0 */
};
#define PROGRAM_ADR_INDEX 5u
#define HEAP_REQUEST_BYTES ((uint64_t)0x200000)
#define MARKER 0xBEEFull

#define TEXT_PAYLOAD_BYTES 0x300u
#define RODATA_BYTES 0x40u
#define DATA_BYTES 0x80u
#define BSS_BYTES 0x2800u

static uint8_t g_text[TEXT_PAYLOAD_BYTES];
static uint8_t g_rodata[RODATA_BYTES];
static uint8_t g_data[DATA_BYTES];
static Emulator emu;

static Fixture_NRO_Params patterned_params(void) {
  for (size_t i = 0; i < sizeof(g_text); i++) g_text[i] = (uint8_t)(0x30 + i % 13);
  for (size_t i = 0; i < sizeof(g_rodata); i++) g_rodata[i] = (uint8_t)(0x90 + i);
  for (size_t i = 0; i < sizeof(g_data); i++) g_data[i] = (uint8_t)(0x55 ^ i);
  Fixture_NRO_Params p;
  memset(&p, 0, sizeof(p));
  p.text = g_text;
  p.text_size = sizeof(g_text);
  p.rodata = g_rodata;
  p.rodata_size = sizeof(g_rodata);
  p.data = g_data;
  p.data_size = sizeof(g_data);
  p.bss_size = BSS_BYTES;
  return p;
}

static uint32_t perms_at(uint64_t gva) {
  VMM_Region_Info info;
  CHECK_OK(vmm_query(emu.vmm, gva, &info));
  return info.is_mapped ? info.perms : VMM_PERM_NONE;
}

static void expect_unmapped(uint64_t gva) {
  VMM_Region_Info info;
  CHECK_OK(vmm_query(emu.vmm, gva, &info));
  CHECK(!info.is_mapped);
}

static void test_load_maps_the_image(void) {
  Fixture_NRO_Params params = patterned_params();
  Fixture_Buffer image;
  fixture_build_nro(&params, &image);
  const Byte_Source source = byte_source_from_memory(image.bytes, image.size);

  CHECK_OK(emulator_create(&emu));
  CHECK_OK(emulator_load_nro(&emu, &source, 0));
  CHECK(emu.program_loaded);

  const Process *process = &emu.process;
  CHECK(process->module_count == 1);
  const Process_Module *module = &process->modules[0];
  CHECK(strcmp(module->name, PROCESS_NRO_MODULE_NAME) == 0);
  CHECK(module->base_gva == process->address_space.code.base);
  /* Header+text (0x380) fill page 0, rodata is page 1, data (0x80) starts page 2
   * and bss (0x2800) runs it to 0x4880, rounded up. */
  CHECK(module->image_size == 0x5000);
  CHECK(process->entry_point == module->base_gva); /* the first instruction is the entry */
  CHECK(process->code_bytes_mapped == module->image_size);
  CHECK(process_find_module(process, module->base_gva) == module);
  CHECK(process_find_module(process, module->base_gva + module->image_size) == NULL);

  /* Permissions: header+text RX, rodata R, data and bss RW. */
  const uint64_t base = module->base_gva;
  CHECK(perms_at(base) == VMM_PERM_RX);
  CHECK(perms_at(base + PAGE) == VMM_PERM_R);
  CHECK(perms_at(base + 2 * PAGE) == VMM_PERM_RW);
  CHECK(perms_at(base + module->image_size - PAGE) == VMM_PERM_RW); /* last bss page */

  /* Bytes: the header, the code after it, rodata, data, and a zeroed bss. */
  uint8_t probe[PAGE];
  CHECK_OK(vmm_read_block(emu.vmm, base, probe, sizeof(probe)));
  CHECK(memcmp(probe, image.bytes, HEADER) == 0);
  CHECK(memcmp(probe + HEADER, g_text, TEXT_PAYLOAD_BYTES) == 0);
  CHECK(probe[HEADER + TEXT_PAYLOAD_BYTES] == 0); /* the gap up to rodata is zero */
  CHECK_OK(vmm_read_block(emu.vmm, base + PAGE, probe, RODATA_BYTES));
  CHECK(memcmp(probe, g_rodata, RODATA_BYTES) == 0);
  CHECK_OK(vmm_read_block(emu.vmm, base + 2 * PAGE, probe, DATA_BYTES));
  CHECK(memcmp(probe, g_data, DATA_BYTES) == 0);
  uint8_t bss[BSS_BYTES];
  CHECK_OK(vmm_read_block(emu.vmm, base + 2 * PAGE + DATA_BYTES, bss, sizeof(bss)));
  for (size_t i = 0; i < sizeof(bss); i++) CHECK(bss[i] == 0);

  /* Entry state: the same ABI as a title's main thread. */
  const CPU_Register_File *regs = emu.cpu_backend->get_register_file(emu.cpu_state);
  CHECK(regs->pc == process->entry_point);
  CHECK(regs->x[0] == 0 && regs->x[1] == PROCESS_MAIN_THREAD_HANDLE);
  CHECK(regs->sp == process->main_thread_stack.base + PROCESS_NRO_MAIN_THREAD_STACK_SIZE);
  CHECK(emu.cpu_backend->get_sys_reg(emu.cpu_state, CPU_SYSREG_TPIDRRO_EL0) ==
        process->main_thread_tls_gva);
  CHECK(perms_at(process->main_thread_stack.base) == VMM_PERM_RW);
  /* The synthesized descriptor: a 64-bit 39-bit application that may call any SVC. */
  CHECK(process->npdm.address_space == NPDM_ADDRESS_SPACE_64_BIT_39);
  CHECK(process->npdm.main_thread_stack_size == PROCESS_NRO_MAIN_THREAD_STACK_SIZE);
  CHECK(npdm_svc_allowed(&process->npdm, 0x01) && npdm_svc_allowed(&process->npdm, NPDM_SVC_COUNT - 1));

  /* One program per emulator; unload releases everything. */
  CHECK_CODE(emulator_load_nro(&emu, &source, 0), RESULT_INVALID_ARGUMENT);
  const uint64_t stack_base = process->main_thread_stack.base;
  emulator_unload_program(&emu);
  CHECK(!emu.program_loaded);
  expect_unmapped(base);
  expect_unmapped(stack_base);
  CHECK(emu.pages.used_bytes == 0);

  /* ASLR moves the image, inside the code region, page-aligned. */
  CHECK_OK(emulator_load_nro(&emu, &source, 0x123456789ABCDEFull));
  CHECK(emu.process.modules[0].base_gva != base);
  CHECK(emu.process.modules[0].base_gva % PAGE == 0);
  CHECK(address_region_contains(&emu.process.address_space.code, emu.process.modules[0].base_gva,
                                emu.process.modules[0].image_size));
  CHECK(emu.process.entry_point == emu.process.modules[0].base_gva);

  emulator_destroy(&emu);
  fixture_buffer_free(&image);
}

/* The one entry point serves both formats: an NRO is recognised by its magic. */
static void test_dispatch(void) {
  Fixture_NRO_Params params = patterned_params();
  Fixture_Buffer image;
  fixture_build_nro(&params, &image);
  const Byte_Source source = byte_source_from_memory(image.bytes, image.size);

  CHECK_OK(emulator_create(&emu));
  CHECK_OK(emulator_load_program(&emu, &source, 0));
  CHECK(emu.program_loaded && strcmp(emu.process.modules[0].name, PROCESS_NRO_MODULE_NAME) == 0);
  emulator_unload_program(&emu);

  /* Anything else still takes the NCA path and is refused as before. */
  uint8_t noise[0x1000];
  for (size_t i = 0; i < sizeof(noise); i++) noise[i] = (uint8_t)(i * 31 + 7);
  const Byte_Source noise_source = byte_source_from_memory(noise, sizeof(noise));
  CHECK(!error_is_ok(emulator_load_program(&emu, &noise_source, 0)));
  CHECK(!emu.program_loaded);

  /* A malformed NRO is an error from the NRO path, with nothing mapped. */
  image.bytes[FIXTURE_NRO_OFFSET_VERSION] = 9;
  CHECK_CODE(emulator_load_program(&emu, &source, 0), RESULT_INVALID_ARGUMENT);
  CHECK(!emu.program_loaded);
  CHECK(emu.pages.used_bytes == 0);

  CHECK_CODE(emulator_load_nro(NULL, &source, 0), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(emulator_load_nro(&emu, NULL, 0), RESULT_INVALID_ARGUMENT);
  emulator_destroy(&emu);
  fixture_buffer_free(&image);
}

/* A source whose reads start failing after `healthy_reads`, to hit the
 * bootstrap's rollback after nro_open has already succeeded. */
typedef struct Flaky_Source {
  Byte_Source inner;
  uint32_t healthy_reads;
} Flaky_Source;

static Error flaky_read(void *user, uint64_t offset, void *out, uint64_t size) {
  Flaky_Source *flaky = (Flaky_Source *)user;
  if (flaky->healthy_reads == 0) return ERR(RESULT_IO_ERROR, "flaky source: read failed");
  flaky->healthy_reads--;
  return byte_source_read(&flaky->inner, offset, out, size);
}

static void test_failure_leaves_nothing_mapped(void) {
  Fixture_NRO_Params params = patterned_params();
  Fixture_Buffer image;
  fixture_build_nro(&params, &image);

  Flaky_Source flaky;
  flaky.inner = byte_source_from_memory(image.bytes, image.size);
  flaky.healthy_reads = 1; /* nro_open's header read; every segment copy then fails */
  const Byte_Source source = {.user = &flaky, .size = image.size, .read = flaky_read};

  CHECK_OK(emulator_create(&emu));
  const uint64_t base = ADDRESS_SPACE_39_START;
  const Error err = emulator_load_nro(&emu, &source, 0);
  CHECK(err.code == RESULT_IO_ERROR);
  CHECK(!emu.program_loaded);
  expect_unmapped(base);
  CHECK(emu.pages.used_bytes == 0); /* the allocator was reset with the failed attempt */

  /* The emulator is still usable afterwards. */
  flaky.healthy_reads = UINT32_MAX;
  CHECK_OK(emulator_load_nro(&emu, &source, 0));
  CHECK(emu.program_loaded);
  emulator_destroy(&emu);
  fixture_buffer_free(&image);
}

/* A program's heap never shows an earlier program's bytes. */
static void test_heap_is_zero_after_reload(void) {
  Fixture_NRO_Params params = patterned_params();
  Fixture_Buffer image;
  fixture_build_nro(&params, &image);
  const Byte_Source source = byte_source_from_memory(image.bytes, image.size);
  static uint8_t heap[HEAP_REQUEST_BYTES];

  CHECK_OK(emulator_create(&emu));
  for (int pass = 0; pass < 2; pass++) {
    CHECK_OK(emulator_load_nro(&emu, &source, 0));
    CPU_Register_File *regs = emu.cpu_backend->get_register_file(emu.cpu_state);
    regs->x[1] = HEAP_REQUEST_BYTES;
    hle_on_svc(emu.cpu_state, 0x01, &emu.hle);
    CHECK(regs->x[0] == HLE_RESULT_SUCCESS);
    const uint64_t base = regs->x[1];
    CHECK_OK(vmm_read_block(emu.vmm, base, heap, sizeof(heap)));
    for (size_t i = 0; i < sizeof(heap); i++) CHECK(heap[i] == 0);
    memset(heap, 0xE1, sizeof(heap));
    CHECK_OK(vmm_write_block(emu.vmm, base, heap, sizeof(heap)));
    emulator_unload_program(&emu);
  }
  emulator_destroy(&emu);
  fixture_buffer_free(&image);
}

static void test_bad_arguments(void) {
  Process process;
  CHECK_OK(emulator_create(&emu));
  const Process_Bootstrap_NRO_Params no_nro = {.nro = NULL, .vmm = emu.vmm, .pages = &emu.pages};
  CHECK_CODE(process_bootstrap_nro(&no_nro, &process), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(process_bootstrap_nro(NULL, &process), RESULT_INVALID_ARGUMENT);

  /* An NRO that was never opened has no source to read. */
  NRO unopened;
  memset(&unopened, 0, sizeof(unopened));
  const Process_Bootstrap_NRO_Params no_source = {
      .nro = &unopened, .vmm = emu.vmm, .pages = &emu.pages};
  CHECK_CODE(process_bootstrap_nro(&no_source, &process), RESULT_INVALID_ARGUMENT);
  emulator_destroy(&emu);
}

/* Proof of life: homebrew through the whole stack. Needs a backend that executes. */
static void test_homebrew_runs(void) {
  Fixture_NRO_Params params;
  memset(&params, 0, sizeof(params));
  params.text = k_program;
  params.text_size = sizeof(k_program);
  Fixture_Buffer image;
  fixture_build_nro(&params, &image);
  const Byte_Source source = byte_source_from_memory(image.bytes, image.size);

  CHECK_OK(emulator_create(&emu));
  CHECK_OK(emulator_load_nro(&emu, &source, 0));
  if (strcmp(emu.cpu_backend->name, "interpreter") != 0) {
    printf("[" CHECK_NAME "] backend '%s' does not execute; run-through skipped\n",
           emu.cpu_backend->name);
    emulator_destroy(&emu);
    fixture_buffer_free(&image);
    return;
  }

  const CPU_Register_File *regs = emu.cpu_backend->get_register_file(emu.cpu_state);
  const uint64_t base = emu.process.modules[0].base_gva;
  /* The first instruction is the header's start branch; the SVC returns control
   * to the host, so keep running until the BRK. */
  CPU_ExitReason reason = emulator_run(&emu, 1000);
  CHECK(reason == CPU_EXIT_SVC);
  reason = emulator_run(&emu, 1000);
  CHECK(reason == CPU_EXIT_BREAKPOINT);

  CHECK(regs->x[0] == HLE_RESULT_SUCCESS);
  CHECK(regs->x[1] == emu.process.address_space.heap.base); /* SetHeapSize's out value */
  CHECK(emu.process.heap_size == HEAP_REQUEST_BYTES);
  CHECK(regs->x[2] == MARKER && regs->x[3] == MARKER);       /* stored, then loaded back */
  CHECK(regs->x[4] == base + HEADER + PROGRAM_ADR_INDEX * sizeof(uint32_t));
  CHECK(regs->pc == base + HEADER + (sizeof(k_program) / sizeof(k_program[0]) - 1) * sizeof(uint32_t));
  CHECK(perms_at(emu.process.address_space.heap.base) == VMM_PERM_RW);

  emulator_destroy(&emu);
  fixture_buffer_free(&image);
}

int main(void) {
  test_load_maps_the_image();
  test_dispatch();
  test_failure_leaves_nothing_mapped();
  test_heap_is_zero_after_reload();
  test_bad_arguments();
  test_homebrew_runs();
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
