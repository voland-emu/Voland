/**
 * Loader integration path: the §12 bootstrap's first two steps, driven
 * end to end over a synthesized PROGRAM NCA -
 *
 *   nca_open -> nca_probe_section -> exefs_open -> exefs_find(main.npdm)
 *            -> npdm_parse,
 *   nca_open -> nca_probe_section -> exefs_open -> exefs_entry_source(main)
 *            -> nso_open -> nso_read_segment,
 *   nca_open -> nca_probe_section -> romfs_open -> romfs_find_file, and
 *   emulator_load_program over the same NCA: the whole of §12 steps 1-4
 *   ending in an armed main-thread register file, and
 *   emulator_load_program over a homebrew NRO whose .text is real A64:
 *   on an executing backend it runs to its first SVC.
 *
 * Each parser has its own unit test; this proves the seams between them
 * (section slices feeding the next parser, arena sharing, error codes
 * surviving the composition).
 */
#define CHECK_NAME "loader_smoke"
#include "check.h"

#include "common/arena.h"
#include "emulator.h"
#include "hle/kernel/svc_memory.h"
#include "hle/loader/exefs.h"
#include "hle/loader/nca_parse.h"
#include "hle/loader/npdm.h"
#include "hle/loader/nro.h"
#include "hle/loader/nso.h"
#include "hle/loader/romfs.h"
#include "loader_fixtures.h"

#include <string.h>

#define ARENA_BYTES (1024 * 1024)
#define PROGRAM_ID 0x0100000000042000ull

static const uint32_t k_caps[] = {0x7u | (44u << 4) | (28u << 10) | (0u << 16) | (2u << 24),
                                  0xFu | (0xFFu << 5)};
static uint8_t k_rtld_text[0x200];
static uint8_t k_main_text[0x1000 + 40];
static const char k_main_data[] = "main-data-segment";
static const char k_texture[] = "texture-bytes";

/* The homebrew NRO: .text at 0 (one page), .rodata at
 * 0x1000, .data at 0x2000 (16 bytes) + 0x100 of .bss. Encodings from
 * llvm-mc, cross-checked by hand for B, ADR and SVC. The first word
 * branches over the header (bytes 0x10..0x80 are the NRO header). */
#define NRO_RODATA_OFFSET 0x1000u
#define NRO_DATA_OFFSET 0x2000u
#define NRO_BSS_BYTES 0x100u
#define NRO_SVC_QUERY_MEMORY 0x06u
#define NRO_RODATA_VALUE 0x1111222233334444ull
#define NRO_DATA_VALUE 0x0101010101010101ull
typedef struct NRO_Insn {
  uint32_t offset;
  uint32_t word;
} NRO_Insn;
static const NRO_Insn k_nro_program[] = {
    {0x00, 0x14000020u}, /* b #0x80 */
    {0x80, 0xAA0003F3u}, /* mov x19, x0 */
    {0x84, 0xAA0103F4u}, /* mov x20, x1 */
    {0x88, 0x10007BC2u}, /* adr x2, .rodata */
    {0x8C, 0xF9400043u}, /* ldr x3, [x2] */
    {0x90, 0x1000FB84u}, /* adr x4, .data */
    {0x94, 0xF9400085u}, /* ldr x5, [x4] */
    {0x98, 0x8B050066u}, /* add x6, x3, x5 */
    {0x9C, 0xF9000486u}, /* str x6, [x4, #8]  (.data) */
    {0xA0, 0xF9000886u}, /* str x6, [x4, #16] (.bss) */
    {0xA4, 0xF9400C87u}, /* ldr x7, [x4, #24] (.bss, zero) */
    {0xA8, 0x91008080u}, /* add x0, x4, #32   (MemoryInfo out, .bss) */
    {0xAC, 0x10FFFAA2u}, /* adr x2, .text */
    {0xB0, 0xD40000C1u}, /* svc #0x6 (QueryMemory) */
    {0xB4, 0x14000000u}, /* b . */
};
#define NRO_SVC_OFFSET 0xB0u

/* Threads, end to end (v3.49): the main thread creates two workers at
 * priorities below its own (60 on core 0, then 50 on core -2, the
 * process default), starts both, sleeps 1 ms, then closes both handles
 * and exits. Each worker appends its argument, its GetThreadId(pseudo-
 * handle) and its GetCurrentProcessorNumber to a log in .data, then
 * exits. Encodings from llvm-mc, every one cross-checked with Keystone. */
#define THREADS_LOG_COUNT 0x00u  /* u32: workers that ran */
#define THREADS_LOG_ARG 0x08u    /* u64[2]: their arguments, in run order */
#define THREADS_LOG_ID 0x18u     /* u64[2]: their thread ids */
#define THREADS_LOG_CORE 0x28u   /* u8[2]:  their cores */
#define THREADS_LOG_RC_A 0x30u   /* u32: CreateThread results */
#define THREADS_LOG_RC_B 0x34u
#define THREADS_LOG_SEEN 0x38u   /* u32: count main saw after its sleep */
#define THREADS_LOG_CLOSE 0x3Cu  /* u32: the second CloseHandle's result */
#define THREADS_BSS_BYTES 0x200u /* the log, then two 0x80-byte stacks */
static const NRO_Insn k_threads_program[] = {
    {0x000, 0x14000020u}, /* b main */
    {0x080, 0x1000FC13u}, /* main: adr x19, data */
    {0x084, 0x10000401u}, /* adr x1, worker */
    {0x088, 0xD2800022u}, /* mov x2, #1 */
    {0x08C, 0x91040263u}, /* add x3, x19, #0x100 */
    {0x090, 0x52800784u}, /* mov w4, #60 */
    {0x094, 0x52800005u}, /* mov w5, #0 */
    {0x098, 0xD4000101u}, /* svc #0x8 (CreateThread) */
    {0x09C, 0xB9003260u}, /* str w0, [x19, #0x30] */
    {0x0A0, 0x2A0103F5u}, /* mov w21, w1 */
    {0x0A4, 0x10000301u}, /* adr x1, worker */
    {0x0A8, 0xD2800042u}, /* mov x2, #2 */
    {0x0AC, 0x91060263u}, /* add x3, x19, #0x180 */
    {0x0B0, 0x52800644u}, /* mov w4, #50 */
    {0x0B4, 0x12800025u}, /* mov w5, #-2 */
    {0x0B8, 0xD4000101u}, /* svc #0x8 (CreateThread) */
    {0x0BC, 0xB9003660u}, /* str w0, [x19, #0x34] */
    {0x0C0, 0x2A0103F6u}, /* mov w22, w1 */
    {0x0C4, 0x2A1503E0u}, /* mov w0, w21 */
    {0x0C8, 0xD4000121u}, /* svc #0x9 (StartThread) */
    {0x0CC, 0x2A1603E0u}, /* mov w0, w22 */
    {0x0D0, 0xD4000121u}, /* svc #0x9 (StartThread) */
    {0x0D4, 0xD2884800u}, /* movz x0, #0x4240 */
    {0x0D8, 0xF2A001E0u}, /* movk x0, #0xf, lsl #16  (1 ms) */
    {0x0DC, 0xD4000161u}, /* svc #0xb (SleepThread) */
    {0x0E0, 0xB9400262u}, /* ldr w2, [x19] */
    {0x0E4, 0xB9003A62u}, /* str w2, [x19, #0x38] */
    {0x0E8, 0x2A1503E0u}, /* mov w0, w21 */
    {0x0EC, 0xD40002C1u}, /* svc #0x16 (CloseHandle) */
    {0x0F0, 0x2A1603E0u}, /* mov w0, w22 */
    {0x0F4, 0xD40002C1u}, /* svc #0x16 (CloseHandle) */
    {0x0F8, 0xB9003E60u}, /* str w0, [x19, #0x3c] */
    {0x0FC, 0xD4000141u}, /* svc #0xa (ExitThread) */
    {0x100, 0x14000000u}, /* b . */
    {0x104, 0xAA0003F4u}, /* worker: mov x20, x0 */
    {0x108, 0x1000F7D3u}, /* adr x19, data */
    {0x10C, 0xB9400262u}, /* ldr w2, [x19] */
    {0x110, 0x11000443u}, /* add w3, w2, #1 */
    {0x114, 0xB9000263u}, /* str w3, [x19] */
    {0x118, 0x91002264u}, /* add x4, x19, #8 */
    {0x11C, 0xF8227894u}, /* str x20, [x4, x2, lsl #3] */
    {0x120, 0x52900001u}, /* movz w1, #0x8000 */
    {0x124, 0x72BFFFE1u}, /* movk w1, #0xffff, lsl #16 */
    {0x128, 0xD40004A1u}, /* svc #0x25 (GetThreadId) */
    {0x12C, 0x91006264u}, /* add x4, x19, #0x18 */
    {0x130, 0xF8227881u}, /* str x1, [x4, x2, lsl #3] */
    {0x134, 0xD4000201u}, /* svc #0x10 (GetCurrentProcessorNumber) */
    {0x138, 0x9100A264u}, /* add x4, x19, #0x28 */
    {0x13C, 0x38226880u}, /* strb w0, [x4, x2] */
    {0x140, 0xD4000141u}, /* svc #0xa (ExitThread) */
    {0x144, 0x14000000u}, /* b . */
};
#define THREADS_DATA_OFFSET 0x2000u /* `data` above */

static void put_word(uint8_t *at, uint32_t word) {
  at[0] = (uint8_t)word;
  at[1] = (uint8_t)(word >> 8);
  at[2] = (uint8_t)(word >> 16);
  at[3] = (uint8_t)(word >> 24);
}

/* emulator_load_program sniffs the NRO0 magic and runs the homebrew
 * path; on the interpreter the program runs to its SVC. */
/* Slices run at one fixed host time until the pacer reports IDLE; how
 * many it took (capped). */
static uint32_t slices_until_idle(Emulator *emu, uint64_t host_now_ns, uint32_t cap) {
  for (uint32_t n = 1; n <= cap; n++) {
    const Scheduler_Slice slice = emulator_run_slice(emu, 4, host_now_ns);
    if (slice.kind == SCHEDULER_SLICE_IDLE) return n;
    CHECK(slice.kind == SCHEDULER_SLICE_RUNNING);
  }
  return cap + 1;
}

/* §6 pause/resume under real pacing: after a long pause the scheduler
 * does not race to catch up the paused wall time - the pacing origin
 * restarts at resume, so it idles again within one frame's lead. */
static void test_pause_resume_pacing(const Byte_Source *source) {
  Emulator emu;
  CHECK_OK(emulator_create(&emu));
  CHECK(!emu.deterministic_time && !emu.paused);
  CHECK_OK(emulator_load_program(&emu, source, 0));
  const uint64_t ns_per_s = 1000000000u;
  const uint32_t frame_slices = 8; /* > one 1/60 s lead in 4 ms slices */
  CHECK(slices_until_idle(&emu, 0, frame_slices) <= frame_slices);
  emulator_pause(&emu);
  CHECK(emulator_run_slice(&emu, 4, 10 * ns_per_s).kind == SCHEDULER_SLICE_IDLE);
  emulator_resume(&emu);
  CHECK(slices_until_idle(&emu, 10 * ns_per_s, frame_slices) <= frame_slices);
  /* Resume without a pause is a no-op: the origin stays, so later wall
   * time is still owed. */
  emulator_resume(&emu);
  CHECK(slices_until_idle(&emu, 10 * ns_per_s + ns_per_s / 10, 2 * frame_slices) > frame_slices);
  emulator_destroy(&emu);
}

static void test_nro_end_to_end(void) {
  static uint8_t text[0x100];
  memset(text, 0, sizeof(text));
  for (size_t i = 0; i < sizeof(k_nro_program) / sizeof(k_nro_program[0]); i++) {
    put_word(text + k_nro_program[i].offset, k_nro_program[i].word);
  }
  uint8_t rodata[8];
  uint8_t data[16];
  memset(data, 0, sizeof(data));
  for (int i = 0; i < 8; i++) {
    rodata[i] = (uint8_t)(NRO_RODATA_VALUE >> (8 * i));
    data[i] = (uint8_t)(NRO_DATA_VALUE >> (8 * i));
  }
  Fixture_NRO_Params p;
  memset(&p, 0, sizeof(p));
  p.text = (Fixture_NRO_Segment){text, sizeof(text), 0};
  p.rodata = (Fixture_NRO_Segment){rodata, sizeof(rodata), NRO_RODATA_OFFSET};
  p.data = (Fixture_NRO_Segment){data, sizeof(data), NRO_DATA_OFFSET};
  p.bss_size = NRO_BSS_BYTES;
  p.with_assets = true; /* a real .nro carries ASET; it must not matter */
  p.nacp = (const uint8_t *)"nacp";
  p.nacp_size = 4;
  Fixture_Buffer image;
  fixture_build_nro(&p, &image);
  const Byte_Source source = byte_source_from_memory(image.bytes, image.size);

  Emulator emu;
  CHECK_OK(emulator_create(&emu));
  emu.deterministic_time = true;
  CHECK_OK(emulator_load_program(&emu, &source, 0));
  /* The main thread is the scheduler's, on the homebrew npdm's cores. */
  CHECK(emu.scheduler.thread_count == 1 && emu.scheduler.threads[0] == &emu.main_thread);
  CHECK(emu.main_thread.run_state == THREAD_RUNNABLE && emu.main_thread.cpu_state == emu.cpu_state);
  CHECK(emu.main_thread.priority == NPDM_HOMEBREW_MAIN_THREAD_PRIORITY);
  CHECK(emu.scheduler.config.core_mask == 0x7 && emu.scheduler.config.deterministic);
  CHECK(emu.hle.scheduler == &emu.scheduler);
  CHECK(emu.program_loaded);
  CHECK(emu.process.module_count == 1);
  CHECK(strcmp(emu.process.modules[0].name, EXEFS_FILE_MAIN) == 0);
  CHECK(strcmp(emu.process.npdm.name, NPDM_HOMEBREW_NAME) == 0);
  const uint64_t base = ADDRESS_SPACE_39_START;
  CHECK(emu.process.entry_point == base);
  const CPU_Backend *cpu = emu.cpu_backend;
  const CPU_Register_File *regs = cpu->get_register_file(emu.cpu_state);
  CHECK(regs->pc == base && regs->x[0] == 0 && regs->x[1] == PROCESS_MAIN_THREAD_HANDLE);

  /* One slice through the scheduler: the program reaches its SVC, then
   * spins on `b .` until the slice ends. */
  const Scheduler_Slice slice = emulator_run_slice(&emu, 4, 0);
  CHECK(slice.kind == SCHEDULER_SLICE_RUNNING);
  CHECK(emu.scheduler.vt == 4 * VT_QUANTUM_CYCLES);
  if (strcmp(cpu->name, "interpreter") == 0) {
    CHECK(emu.hle.svc_call_count == 1);
    regs = cpu->get_register_file(emu.cpu_state);
    CHECK(regs->pc == base + NRO_SVC_OFFSET + 4);
    CHECK(regs->x[19] == 0);                          /* entry X0 */
    CHECK(regs->x[20] == PROCESS_MAIN_THREAD_HANDLE); /* entry X1 */
    CHECK(regs->x[7] == 0);                           /* .bss read as zero */
    CHECK(regs->x[0] == HLE_RESULT_SUCCESS);
    const uint64_t sum = NRO_RODATA_VALUE + NRO_DATA_VALUE;
    const uint64_t data_gva = base + NRO_DATA_OFFSET;
    uint64_t value = 0;
    CHECK_OK(vmm_read_block(emu.vmm, data_gva, &value, sizeof(value)));
    CHECK(value == NRO_DATA_VALUE);
    CHECK_OK(vmm_read_block(emu.vmm, data_gva + 8, &value, sizeof(value)));
    CHECK(value == sum);
    CHECK_OK(vmm_read_block(emu.vmm, data_gva + 16, &value, sizeof(value)));
    CHECK(value == sum);
    /* QueryMemory on .text: one RX page at the image base. */
    HLE_Memory_Info info;
    CHECK_OK(vmm_read_block(emu.vmm, data_gva + 32, &info, sizeof(info)));
    CHECK(info.addr == base && info.size == VMM_PAGE_SIZE && info.perm == VMM_PERM_RX);
  }
  /* §6 host pause: nothing runs, the driver is told to wait forever; a
   * stop still wins once the program is gone (below). */
  emulator_pause(&emu);
  emulator_pause(&emu); /* idempotent */
  {
    const uint64_t vt_before = emu.scheduler.vt;
    const Scheduler_Slice paused = emulator_run_slice(&emu, 4, 0);
    CHECK(paused.kind == SCHEDULER_SLICE_IDLE && paused.timeout_ms == SCHEDULER_SLICE_WAIT_FOREVER);
    CHECK(emu.scheduler.vt == vt_before);
  }
  emulator_resume(&emu);
  CHECK(!emu.paused);
  CHECK(emulator_run_slice(&emu, 4, 0).kind == SCHEDULER_SLICE_RUNNING);
  /* .text is not writable by the guest. */
  VMM_Region_Info region;
  CHECK_OK(vmm_query(emu.vmm, base, &region));
  CHECK(region.is_mapped && region.perms == VMM_PERM_RX);
  emulator_unload_program(&emu);
  CHECK(emu.pages.used_bytes == 0);

  /* A corrupt NRO (bad version) fails cleanly; nothing stays mapped. */
  image.bytes[0x14] = 1;
  CHECK_CODE(emulator_load_program(&emu, &source, 0), RESULT_INVALID_ARGUMENT);
  CHECK(!emu.program_loaded);
  CHECK_OK(vmm_query(emu.vmm, base, &region));
  CHECK(!region.is_mapped);
  emulator_destroy(&emu);
  image.bytes[0x14] = 0; /* valid again, for a fresh Emulator (one at a time) */
  test_pause_resume_pacing(&source);
  fixture_buffer_free(&image);
}

static uint64_t read_u64(Emulator *emu, uint64_t gva) {
  uint64_t value = 0;
  CHECK_OK(vmm_read_block(emu->vmm, gva, &value, sizeof(value)));
  return value;
}

static uint32_t read_u32(Emulator *emu, uint64_t gva) {
  uint32_t value = 0;
  CHECK_OK(vmm_read_block(emu->vmm, gva, &value, sizeof(value)));
  return value;
}

static void test_threads_end_to_end(void) {
  static uint8_t text[0x1000];
  memset(text, 0, sizeof(text));
  for (size_t i = 0; i < sizeof(k_threads_program) / sizeof(k_threads_program[0]); i++) {
    put_word(text + k_threads_program[i].offset, k_threads_program[i].word);
  }
  static const uint8_t rodata[8] = {0};
  uint8_t data[16];
  memset(data, 0, sizeof(data));
  Fixture_NRO_Params p;
  memset(&p, 0, sizeof(p));
  p.text = (Fixture_NRO_Segment){text, sizeof(text), 0};
  p.rodata = (Fixture_NRO_Segment){rodata, sizeof(rodata), NRO_RODATA_OFFSET};
  p.data = (Fixture_NRO_Segment){data, sizeof(data), THREADS_DATA_OFFSET};
  p.bss_size = THREADS_BSS_BYTES;
  Fixture_Buffer image;
  fixture_build_nro(&p, &image);
  const Byte_Source source = byte_source_from_memory(image.bytes, image.size);

  Emulator emu;
  CHECK_OK(emulator_create(&emu));
  emu.deterministic_time = true;
  CHECK_OK(emulator_load_program(&emu, &source, 0));
  Scheduler_Slice slice;
  uint32_t slices = 0;
  do {
    slice = emulator_run_slice(&emu, 4, 0);
    slices++;
  } while (slice.kind != SCHEDULER_SLICE_STOPPED && slices < 16);

  const CPU_Backend *cpu = emu.cpu_backend;
  if (strcmp(cpu->name, "interpreter") == 0) {
    /* Everyone exited: the workers ran, then main woke and finished. */
    CHECK(slice.kind == SCHEDULER_SLICE_STOPPED);
    CHECK(slice.stop_reason == SCHEDULER_STOP_ALL_EXITED);
    const uint64_t log = ADDRESS_SPACE_39_START + THREADS_DATA_OFFSET;
    CHECK(read_u32(&emu, log + THREADS_LOG_RC_A) == HLE_RESULT_SUCCESS);
    CHECK(read_u32(&emu, log + THREADS_LOG_RC_B) == HLE_RESULT_SUCCESS);
    CHECK(read_u32(&emu, log + THREADS_LOG_COUNT) == 2);
    CHECK(read_u32(&emu, log + THREADS_LOG_SEEN) == 2);
    /* Priority order: the 50 worker (argument 2, the third thread) ran
     * before the 60 one (argument 1, the second), both on core 0. */
    CHECK(read_u64(&emu, log + THREADS_LOG_ARG) == 2);
    CHECK(read_u64(&emu, log + THREADS_LOG_ARG + 8) == 1);
    CHECK(read_u64(&emu, log + THREADS_LOG_ID) == THREAD_ID_FIRST + 2);
    CHECK(read_u64(&emu, log + THREADS_LOG_ID + 8) == THREAD_ID_FIRST + 1);
    uint8_t cores[2] = {0xFF, 0xFF};
    CHECK_OK(vmm_read_block(emu.vmm, log + THREADS_LOG_CORE, cores, sizeof(cores)));
    CHECK(cores[0] == 0 && cores[1] == 0);
    CHECK(read_u32(&emu, log + THREADS_LOG_CLOSE) == HLE_RESULT_SUCCESS);
    /* Every worker was reclaimed by the closes; main stays adopted. */
    uint32_t pooled = 0;
    for (uint32_t i = 0; i < THREAD_POOL_CAPACITY; i++) pooled += emu.threads.slots[i].thread ? 1u : 0u;
    CHECK(pooled == 1 && emu.hle.handles.count == 1);
  }
  emulator_unload_program(&emu);
  CHECK(emu.pages.used_bytes == 0);
  emulator_destroy(&emu);
  fixture_buffer_free(&image);
}

int main(void) {
  /* Build main.npdm, wrap it and two NSO stand-ins in a PFS0, put a RomFS
   * beside it, and wrap both sections in an NCA. */
  Fixture_NPDM_Params npdm_params;
  memset(&npdm_params, 0, sizeof(npdm_params));
  npdm_params.flags = 0x01 | (3 << 1);
  npdm_params.main_thread_priority = 44;
  npdm_params.main_thread_stack_size = 0x80000;
  npdm_params.name = "Smoke";
  npdm_params.program_id_min = PROGRAM_ID;
  npdm_params.program_id_max = PROGRAM_ID;
  npdm_params.acid_capabilities = k_caps;
  npdm_params.acid_capability_count = 2;
  npdm_params.program_id = PROGRAM_ID;
  npdm_params.aci0_capabilities = k_caps;
  npdm_params.aci0_capability_count = 2;
  Fixture_Buffer npdm_image;
  fixture_build_npdm(&npdm_params, &npdm_image);

  /* `rtld`: a tiny NSO (.text only); `main`: a compressed .text and a
   * raw .data. */
  for (size_t i = 0; i < sizeof(k_rtld_text); i++) k_rtld_text[i] = (uint8_t)(0xD4 + i % 5);
  Fixture_NSO_Params rtld_params;
  memset(&rtld_params, 0, sizeof(rtld_params));
  rtld_params.text = (Fixture_NSO_Segment){k_rtld_text, sizeof(k_rtld_text), 0, true, false};
  rtld_params.rodata = (Fixture_NSO_Segment){"", 0, 0x1000, false, false};
  rtld_params.data = (Fixture_NSO_Segment){"", 0, 0x1000, false, false};
  Fixture_Buffer rtld_nso_image;
  fixture_build_nso(&rtld_params, &rtld_nso_image);

  for (size_t i = 0; i < sizeof(k_main_text); i++) k_main_text[i] = (uint8_t)(i % 17);
  Fixture_NSO_Params nso_params;
  memset(&nso_params, 0, sizeof(nso_params));
  nso_params.text = (Fixture_NSO_Segment){k_main_text, sizeof(k_main_text), 0, true, true};
  nso_params.rodata = (Fixture_NSO_Segment){"", 0, 0x2000, false, false};
  nso_params.data = (Fixture_NSO_Segment){k_main_data, sizeof(k_main_data), 0x2000, false, false};
  nso_params.bss_size = 0x100;
  Fixture_Buffer main_nso_image;
  fixture_build_nso(&nso_params, &main_nso_image);

  const Fixture_File exefs_files[] = {
      {EXEFS_FILE_NPDM, npdm_image.bytes, npdm_image.size},
      {EXEFS_FILE_RTLD, rtld_nso_image.bytes, rtld_nso_image.size},
      {EXEFS_FILE_MAIN, main_nso_image.bytes, main_nso_image.size},
  };
  Fixture_Buffer exefs_image;
  fixture_build_pfs0(exefs_files, 3, &exefs_image);

  const Fixture_RomFS_Entry romfs_entries[] = {
      {"/textures", true, NULL, 0},
      {"/textures/sky.tex", false, k_texture, sizeof(k_texture) - 1},
  };
  Fixture_Buffer romfs_image;
  fixture_build_romfs(romfs_entries, 2, 0, &romfs_image);

  Fixture_NCA_Section sections[4];
  memset(sections, 0, sizeof(sections));
  sections[0] = (Fixture_NCA_Section){true, FIXTURE_NCA_FS_TYPE_PFS0, FIXTURE_NCA_HASH_SHA256, 3, &exefs_image, 0x200};
  sections[1] = (Fixture_NCA_Section){true, FIXTURE_NCA_FS_TYPE_ROMFS, FIXTURE_NCA_HASH_IVFC, 3, &romfs_image, 0x200};
  Fixture_Buffer nca_image;
  fixture_build_nca(NCA_MAGIC_NCA3, 0, PROGRAM_ID, sections, &nca_image);

  /* --- The bootstrap path. --- */
  Byte_Source file = byte_source_from_memory(nca_image.bytes, nca_image.size);
  Arena arena;
  CHECK(arena_create(&arena, ARENA_BYTES));

  NCA_File nca;
  CHECK_OK(nca_open(&file, &nca));
  CHECK(nca.header.content_type == NCA_CONTENT_PROGRAM);
  CHECK(nca.header.program_id == PROGRAM_ID);

  const int exefs_index = nca_find_section(&nca, NCA_FS_PARTITION_FS);
  CHECK(exefs_index == 0);
  CHECK_OK(nca_probe_section(&nca, (uint32_t)exefs_index));
  ExeFS exefs;
  CHECK_OK(exefs_open(nca_section_source(&nca, (uint32_t)exefs_index), &arena, &exefs));
  CHECK(exefs.file_count == 3);

  const ExeFS_Entry *npdm_entry = exefs_find(&exefs, EXEFS_FILE_NPDM);
  CHECK(npdm_entry != NULL);
  uint8_t *npdm_bytes = ARENA_ALLOC_ARRAY(&arena, uint8_t, npdm_entry->size);
  CHECK(npdm_bytes != NULL);
  CHECK_OK(exefs_read(&exefs, npdm_entry, 0, npdm_bytes, npdm_entry->size));
  NPDM npdm;
  CHECK_OK(npdm_parse(npdm_bytes, npdm_entry->size, &npdm));
  CHECK(strcmp(npdm.name, "Smoke") == 0);
  CHECK(npdm.address_space == NPDM_ADDRESS_SPACE_64_BIT_39);
  CHECK(npdm.main_thread_stack_size == 0x80000);
  CHECK(npdm.program_id == nca.header.program_id);
  CHECK(npdm_svc_allowed(&npdm, 7) && !npdm_svc_allowed(&npdm, 8));

  /* `main` through the ExeFS slice: header, then a decompressed segment
   * staged in the shared arena, then a raw one. */
  Byte_Source_Slice main_nso_source;
  CHECK_OK(exefs_entry_source(&exefs, exefs_find(&exefs, EXEFS_FILE_MAIN), &main_nso_source));
  NSO main_nso;
  CHECK_OK(nso_open(&main_nso_source.source, &main_nso));
  CHECK(main_nso.segments[NSO_SEGMENT_TEXT].is_compressed);
  CHECK(main_nso.segments[NSO_SEGMENT_TEXT].memory_size == sizeof(k_main_text));
  CHECK(main_nso.image_size == 0x3000);
  uint8_t *text = ARENA_ALLOC_ARRAY(&arena, uint8_t, sizeof(k_main_text));
  CHECK(text != NULL);
  CHECK_OK(nso_read_segment(&main_nso, NSO_SEGMENT_TEXT, &arena, text, sizeof(k_main_text)));
  CHECK(memcmp(text, k_main_text, sizeof(k_main_text)) == 0);
  char probe[32];
  CHECK_OK(nso_read_segment(&main_nso, NSO_SEGMENT_DATA, NULL, (uint8_t *)probe, sizeof(probe)));
  CHECK(memcmp(probe, k_main_data, sizeof(k_main_data)) == 0);

  const int romfs_index = nca_find_section(&nca, NCA_FS_ROMFS);
  CHECK(romfs_index == 1);
  CHECK_OK(nca_probe_section(&nca, (uint32_t)romfs_index));
  RomFS romfs;
  CHECK_OK(romfs_open(nca_section_source(&nca, (uint32_t)romfs_index), &arena, &romfs));
  RomFS_File_Entry sky;
  CHECK_OK(romfs_find_file(&romfs, "/textures/sky.tex", &sky));
  CHECK(sky.data_size == sizeof(k_texture) - 1);
  CHECK_OK(romfs_read_file(&romfs, &sky, 0, probe, sky.data_size));
  CHECK(memcmp(probe, k_texture, sky.data_size) == 0);
  /* And through the NCA file itself: the slice chain resolves to the
   * right absolute offset. */
  CHECK(memcmp(nca_image.bytes + nca.header.sections[1].data_offset + (sky.data_offset), k_texture,
               sky.data_size) == 0);

  /* --- Steps 1-4 through the emulator: "load a game". --- */
  Emulator emu;
  CHECK_OK(emulator_create(&emu));
  CHECK(!emu.program_loaded);
  CHECK_OK(emulator_load_program(&emu, &file, 0));
  CHECK(emu.program_loaded);
  CHECK(emu.process.module_count == 2);
  CHECK(strcmp(emu.process.modules[0].name, EXEFS_FILE_RTLD) == 0);
  CHECK(strcmp(emu.process.modules[1].name, EXEFS_FILE_MAIN) == 0);
  CHECK(emu.process.entry_point == ADDRESS_SPACE_39_START);
  CHECK(emu.process.modules[1].base_gva == ADDRESS_SPACE_39_START + 0x1000);
  CHECK(strcmp(emu.process.npdm.name, "Smoke") == 0);
  /* rtld's bytes are in guest memory, executable, and the main thread
   * is parked on them. */
  uint8_t rtld_probe[sizeof(k_rtld_text)];
  CHECK_OK(vmm_read_block(emu.vmm, emu.process.entry_point, rtld_probe, sizeof(rtld_probe)));
  CHECK(memcmp(rtld_probe, k_rtld_text, sizeof(k_rtld_text)) == 0);
  VMM_Region_Info info;
  CHECK_OK(vmm_query(emu.vmm, emu.process.entry_point, &info));
  CHECK(info.is_mapped && info.perms == VMM_PERM_RX);
  const CPU_Register_File *regs = emu.cpu_backend->get_register_file(emu.cpu_state);
  CHECK(regs->pc == emu.process.entry_point);
  CHECK(regs->x[0] == 0 && regs->x[1] == PROCESS_MAIN_THREAD_HANDLE);
  CHECK(regs->sp == emu.process.main_thread_stack.base + npdm.main_thread_stack_size);
  CHECK(emu.cpu_backend->get_sys_reg(emu.cpu_state, CPU_SYSREG_TPIDRRO_EL0) ==
        emu.process.main_thread_tls_gva);
  /* The noop backend still honors the bounded-run contract on it. A real
   * backend executes the fixture's placeholder bytes instead, which are not
   * valid A64, so it faults on the first instruction, at the entry point,
   * and the scheduler stops on the main thread. */
  {
    const Scheduler_Slice slice = emulator_run_slice(&emu, 4, 0);
    if (strcmp(emu.cpu_backend->name, "noop") == 0) {
      CHECK(slice.kind == SCHEDULER_SLICE_RUNNING);
    } else {
      CHECK(slice.kind == SCHEDULER_SLICE_STOPPED && slice.stop_reason == SCHEDULER_STOP_FAULT);
      CHECK(slice.stop_thread == &emu.main_thread);
      CHECK(emu.cpu_backend->get_fault_address(emu.cpu_state) == emu.process.entry_point);
    }
  }
  /* emulator_run is still the direct pass-through. */
  CHECK(emulator_run(&emu, 100) == (strcmp(emu.cpu_backend->name, "noop") == 0 ? CPU_EXIT_CYCLES_ELAPSED
                                                                                 : CPU_EXIT_FAULT));
  /* One program at a time; unload then reload works. */
  CHECK_CODE(emulator_load_program(&emu, &file, 0), RESULT_INVALID_ARGUMENT);
  emulator_unload_program(&emu);
  CHECK(!emu.program_loaded);
  CHECK(emu.scheduler.thread_count == 0 && !emu.scheduler.stopped);
  CHECK(emulator_run_slice(&emu, 4, 0).stop_reason == SCHEDULER_STOP_ALL_EXITED);
  /* Paused with nothing loaded: still STOPPED, never a silent idle. */
  emulator_pause(&emu);
  CHECK(emulator_run_slice(&emu, 4, 0).kind == SCHEDULER_SLICE_STOPPED);
  emulator_resume(&emu);
  CHECK_OK(vmm_query(emu.vmm, ADDRESS_SPACE_39_START, &info));
  CHECK(!info.is_mapped);
  CHECK(emu.pages.used_bytes == 0);
  CHECK_OK(emulator_load_program(&emu, &file, 0));
  CHECK(emu.program_loaded);

  /* --- The §1.6 user-facing path survives the composition. --- */
  memset(nca_image.bytes + FIXTURE_NCA_OFFSET_MAGIC, 0x5A, 4);
  NCA_File encrypted;
  Error err = nca_open(&file, &encrypted);
  CHECK(err.code == RESULT_ENCRYPTED_INPUT);
  CHECK(strstr(err.message, "docs/DUMP.md") != NULL);
  /* ...and through the emulator entry point, with the old program still
   * intact (the failure happens before anything is touched). */
  emulator_unload_program(&emu);
  err = emulator_load_program(&emu, &file, 0);
  CHECK(err.code == RESULT_ENCRYPTED_INPUT);
  CHECK(strstr(err.message, "docs/DUMP.md") != NULL);
  CHECK(!emu.program_loaded);
  emulator_destroy(&emu);

  arena_destroy(&arena);
  fixture_buffer_free(&nca_image);
  fixture_buffer_free(&romfs_image);
  fixture_buffer_free(&exefs_image);
  fixture_buffer_free(&main_nso_image);
  fixture_buffer_free(&rtld_nso_image);
  fixture_buffer_free(&npdm_image);
  test_nro_end_to_end();
  test_threads_end_to_end();
  printf("[loader_smoke] passed\n");
  return 0;
}
