/**
 * Tests for the §6 driver FFI in core/stubs/wasm_entry.c, built natively:
 * this file includes the entry translation unit with VOLAND_WASM_ENTRY_TEST,
 * which drops its native main() and lets a Byte_Source stand in for the
 * worker's FileReaderSync. Covers emulator_run_slice_ffi and its getters,
 * pause/resume, the host-clock conversion, and the numeric values that
 * platform/web/bindings/core.ts mirrors (SliceKind, StopReason).
 */
#define VOLAND_WASM_ENTRY_TEST 1
#include "stubs/wasm_entry.c"

#include "gpu/command_stream.h"
#include "gpu/executor.h"
#include "hle/kernel/scheduler.h"
#include "loader_fixtures.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                              \
  do {                                                                           \
    if (!(cond)) {                                                               \
      fprintf(stderr, "[wasm_entry_test] FAIL %s:%d: %s\n", __FILE__, __LINE__, \
              #cond);                                                            \
      exit(1);                                                                   \
    }                                                                            \
  } while (0)

#define A64_B_SELF 0x14000000u /* b . */
#define A64_UDF_0 0x00000000u  /* udf #0: permanently undefined */
/* The NRO header overlays .text from byte 4 (word 0 is the entry
 * branch), so code after word 0 starts past it. */
#define CODE_OFFSET 0x80u
#define A64_B_CODE 0x14000020u /* b #0x80 */
#define A64_NOP 0xD503201Fu
#define FAULT_OFFSET (CODE_OFFSET + 8u) /* the udf follows two nops */
#define TEXT_BYTES 0x100u
#define SLICE_MS 4u
#define SLICE_CAP 64u

#define NRO_PAGE 0x1000u

static uint8_t g_text[TEXT_BYTES];
static uint8_t g_data[8];
static Fixture_Buffer g_image;
static Byte_Source g_source;

static void put_word(uint8_t *at, uint32_t word) {
  for (int i = 0; i < 4; i++) at[i] = (uint8_t)(word >> (8 * i));
}

/* An NRO whose .text starts with `entry` and holds `words` from
 * CODE_OFFSET, padded with zeros. */
static void build_nro(uint32_t entry, const uint32_t *words, size_t count) {
  memset(g_text, 0, sizeof(g_text));
  for (size_t i = 0; i < count; i++) put_word(g_text + CODE_OFFSET + 4 * i, words[i]);
  Fixture_NRO_Params p;
  memset(&p, 0, sizeof(p));
  p.text = g_text + FIXTURE_NRO_HEADER_SIZE;
  p.text_size = sizeof(g_text) - FIXTURE_NRO_HEADER_SIZE;
  p.rodata = g_data; /* occupies the second page, so .data is the third */
  p.rodata_size = sizeof(g_data);
  p.data = g_data;
  p.data_size = sizeof(g_data);
  fixture_buffer_free(&g_image);
  fixture_build_nro(&p, &g_image);
  put_word(g_image.bytes, entry); /* over the builder's start branch */
  g_source = byte_source_from_memory(g_image.bytes, g_image.size);
  g_test_source = &g_source;
}

/* Slices at one host time until one is not RUNNING; how many (capped). */
static uint32_t slices_until_not_running(double host_now_ms) {
  for (uint32_t n = 1; n <= SLICE_CAP; n++) {
    if (emulator_run_slice_ffi(SLICE_MS, host_now_ms) != SCHEDULER_SLICE_RUNNING) return n;
  }
  return SLICE_CAP + 1;
}

static void load_ok(void) {
  const int code = emulator_load_program_ffi((double)g_image.size, 0);
  if (code != RESULT_OK) fprintf(stderr, "[wasm_entry_test] load: %s\n", emulator_last_error_ffi());
  CHECK(code == RESULT_OK);
}

/* The heartbeat word (layout.h LAYOUT_CONTROL_VT_MS_WORD). */
static uint32_t heartbeat(void) {
  const _Atomic uint32_t *words =
      (const _Atomic uint32_t *)(uintptr_t)layout_get()->control_region_base;
  return atomic_load(&words[LAYOUT_CONTROL_VT_MS_WORD]);
}

static uint32_t vt_ms(void) {
  return (uint32_t)(g_emulator.scheduler.vt / VT_CYCLES_PER_MILLISECOND);
}

static void test_abi_values(void) {
  /* bindings/core.ts hardcodes these; changing one is an ABI change. */
  CHECK(SCHEDULER_SLICE_RUNNING == 0 && SCHEDULER_SLICE_IDLE == 1 && SCHEDULER_SLICE_STOPPED == 2);
  CHECK(SCHEDULER_STOP_NONE == 0 && SCHEDULER_STOP_FAULT == 1 && SCHEDULER_STOP_HALT == 2 &&
        SCHEDULER_STOP_BREAKPOINT == 3 && SCHEDULER_STOP_ALL_EXITED == 4);
  CHECK(SCHEDULER_SLICE_WAIT_FOREVER == UINT32_MAX);
}

static void test_without_emulator(void) {
  CHECK(emulator_run_slice_ffi(SLICE_MS, 0) == SCHEDULER_SLICE_STOPPED);
  CHECK(emulator_slice_stop_reason_ffi() == SCHEDULER_STOP_ALL_EXITED);
  CHECK(emulator_slice_stop_pc_ffi() == 0);
  CHECK(emulator_set_external_gpu_ffi(1) == RESULT_INVALID_ARGUMENT);
  CHECK(emulator_is_gpu_idle_ffi() == 1);
  emulator_unload_program_ffi();
  emulator_pause_ffi(); /* no-ops, not crashes */
  emulator_resume_ffi();
}

static void test_running_pause_resume(void) {
  CHECK(emulator_create_ffi() == 1);
  /* Created, nothing loaded: stopped, and a pause does not hide that. */
  CHECK(emulator_run_slice_ffi(SLICE_MS, 0) == SCHEDULER_SLICE_STOPPED);
  emulator_pause_ffi();
  CHECK(emulator_run_slice_ffi(SLICE_MS, 0) == SCHEDULER_SLICE_STOPPED);
  emulator_resume_ffi();

  build_nro(A64_B_SELF, NULL, 0);
  load_ok();
  CHECK(!g_emulator.deterministic_time); /* the web paces against the host */

  /* Paced: one frame's lead, then IDLE with a finite wait. */
  CHECK(emulator_run_slice_ffi(SLICE_MS, 0) == SCHEDULER_SLICE_RUNNING);
  const uint32_t n = slices_until_not_running(0);
  CHECK(n <= SLICE_CAP);
  CHECK(g_last_slice.kind == SCHEDULER_SLICE_IDLE);
  const uint32_t timeout = emulator_slice_timeout_ms_ffi();
  CHECK(timeout >= 1 && timeout <= 17);

  /* The host clock is milliseconds: one second later is owed in full, so
   * far more than a frame's worth of slices run before the next idle. */
  CHECK(slices_until_not_running(1000.0) > SLICE_CAP);
  /* Every slice publishes the virtual time it reached. */
  CHECK(heartbeat() == vt_ms());
  CHECK(heartbeat() >= SLICE_CAP * SLICE_MS);
  /* A clock that went backwards, negative or NaN, is not a crash. */
  (void)emulator_run_slice_ffi(SLICE_MS, -5.0);
  (void)emulator_run_slice_ffi(SLICE_MS, NAN);

  emulator_pause_ffi();
  const uint32_t paused_at = heartbeat();
  CHECK(emulator_run_slice_ffi(SLICE_MS, 2000.0) == SCHEDULER_SLICE_IDLE);
  CHECK(heartbeat() == paused_at); /* paused: still */
  CHECK(emulator_slice_timeout_ms_ffi() == SCHEDULER_SLICE_WAIT_FOREVER);
  emulator_resume_ffi();
  /* Resumed at 60 s: the pause is not caught up. */
  CHECK(slices_until_not_running(60000.0) <= SLICE_CAP);
  CHECK(g_last_slice.kind == SCHEDULER_SLICE_IDLE);
  CHECK(heartbeat() == vt_ms() && heartbeat() > paused_at);
}

/* Date.now() / 1000 reaches the guest's clocks; what is no time does not. */
static void test_wall_clock(void) {
  build_nro(A64_B_SELF, NULL, 0);
  load_ok();
  const Time_Context *time = g_emulator.time;
  CHECK(time->clock.offset == TIME_DEFAULT_EPOCH);
  emulator_set_wall_clock_ffi(1700000000.75);
  CHECK(time->clock.offset + time->clock.timestamp.seconds == 1700000000);
  const int64_t offset = time->clock.offset;
  const double bad[] = {-1.0, NAN, INFINITY, 1e300}; /* NAN is no constant on MSVC */
  for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) emulator_set_wall_clock_ffi(bad[i]);
  CHECK(time->clock.offset == offset);
  load_ok(); /* a new program: the worker sends it again */
  CHECK(time->clock.offset == TIME_DEFAULT_EPOCH);
}

static void test_fault_reports_pc(void) {
  const uint32_t prog[] = {A64_NOP, A64_NOP, A64_UDF_0};
  build_nro(A64_B_CODE, prog, 3);
  /* Reloading replaces the program (and forgets the last slice). */
  load_ok();
  CHECK(emulator_slice_stop_pc_ffi() == 0);
  const uint32_t kind = emulator_run_slice_ffi(SLICE_MS, 0);
  if (strcmp(g_emulator.cpu_backend->name, "noop") == 0) {
    CHECK(kind == SCHEDULER_SLICE_RUNNING); /* noop executes nothing */
  } else {
    CHECK(kind == SCHEDULER_SLICE_STOPPED);
    CHECK(emulator_slice_stop_reason_ffi() == SCHEDULER_STOP_FAULT);
    CHECK(emulator_slice_stop_pc_ffi() ==
          (double)(g_emulator.process.entry_point + FAULT_OFFSET));
    /* A stop outranks a pause. */
    emulator_pause_ffi();
    CHECK(emulator_run_slice_ffi(SLICE_MS, 0) == SCHEDULER_SLICE_STOPPED);
    emulator_resume_ffi();
    /* A reload forgets the stop: its thread belongs to the old program. */
    load_ok();
    CHECK(emulator_slice_stop_pc_ffi() == 0);
  }
  emulator_destroy_ffi();
  CHECK(emulator_slice_stop_pc_ffi() == 0);
  CHECK(emulator_run_slice_ffi(SLICE_MS, 0) == SCHEDULER_SLICE_STOPPED);
}

/* The diagnostic frame goes through the real handoff (§6), with one colour
 * per quadrant: red, green / blue, white. */
static void test_test_frame(void) {
  CHECK(emulator_publish_test_frame_ffi() == 0); /* no emulator */
  CHECK(emulator_create_ffi() == 1);
  CHECK(emulator_publish_test_frame_ffi() == 1);
  Framebuffer_Info info;
  const uint8_t *pixels = NULL;
  uint32_t ticket = 0;
  CHECK(framebuffer_acquire(&info, &pixels, &ticket));
  CHECK(info.width == 1280 && info.height == 720 && info.format == FRAMEBUFFER_FORMAT_RGBA8);
  const uint8_t expected[4][4] = {
      {255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255}, {255, 255, 255, 255}};
  const uint32_t corners[4] = {0, 1279, 719 * 1280, 720 * 1280 - 1};
  for (int i = 0; i < 4; i++) CHECK(memcmp(pixels + 4 * corners[i], expected[i], 4) == 0);
  CHECK(emulator_publish_test_frame_ffi() == 1);
  CHECK(emulator_publish_test_frame_ffi() == 0); /* both slots taken */
  emulator_destroy_ffi();
}

static uint32_t g_reads;
static Error counting_read(void *user, uint64_t offset, void *out, uint64_t size) {
  (void)user;
  g_reads++;
  return g_source.read(g_source.user, offset, out, size);
}

/* The program reads its RomFS from the file after the load, and any next
 * load, even one that is refused, lets go of it (§15). */
static void test_file_stays_readable(void) {
  static const char k_romfs[] = "the RomFS image";
  CHECK(emulator_create_ffi() == 1);
  Fixture_NRO_Params p;
  memset(&p, 0, sizeof(p));
  p.text = g_text;
  p.text_size = sizeof(g_text);
  p.append_assets = true;
  p.romfs = k_romfs;
  p.romfs_size = sizeof k_romfs;
  fixture_buffer_free(&g_image);
  fixture_build_nro(&p, &g_image);
  g_source = byte_source_from_memory(g_image.bytes, g_image.size);
  const Byte_Source counting = {.size = g_image.size, .read = counting_read};
  g_test_source = &counting;
  load_ok();
  const uint32_t reads = g_reads;
  char got[sizeof k_romfs];
  CHECK(g_emulator.content.romfs != NULL);
  CHECK(error_is_ok(byte_source_read(g_emulator.content.romfs, 0, got, sizeof got)));
  CHECK(memcmp(got, k_romfs, sizeof got) == 0 && g_reads > reads);
  CHECK(emulator_load_program_ffi(0, 0) == RESULT_INVALID_ARGUMENT);
  CHECK(!g_emulator.program_loaded && g_emulator.content.romfs == NULL);
  load_ok();
  g_test_source = NULL; /* a file that cannot be read */
  CHECK(emulator_load_program_ffi((double)g_image.size, 0) == RESULT_IO_ERROR);
  CHECK(!g_emulator.program_loaded && g_emulator.content.romfs == NULL);
  emulator_destroy_ffi();
}

/* The renderer as the GPU: agreed on between programs, and a program stays
 * loaded until the renderer is done with its commands. */
static void test_external_gpu(void) {
  CHECK(emulator_create_ffi() == 1);
  build_nro(A64_B_SELF, NULL, 0);
  load_ok();
  CHECK(emulator_set_external_gpu_ffi(1) == RESULT_INVALID_ARGUMENT); /* one is loaded */
  emulator_unload_program_ffi();
  CHECK(!g_emulator.program_loaded);
  CHECK(emulator_set_external_gpu_ffi(1) == RESULT_OK);
  load_ok();
  CHECK(emulator_is_gpu_idle_ffi() == 1);
  Gpu_Command_Semaphore *record = gpu_ring_reserve(GPU_COMMAND_SEMAPHORE, sizeof *record);
  CHECK(record != NULL);
  gpu_ring_commit();
  CHECK(emulator_is_gpu_idle_ffi() == 0);
  emulator_unload_program_ffi();
  CHECK(g_emulator.program_loaded);
  CHECK(emulator_load_program_ffi((double)g_image.size, 0) == RESULT_INVALID_ARGUMENT);
  CHECK(g_emulator.program_loaded && emulator_last_error_ffi()[0] != '\0');
  CHECK(gpu_executor_run(1) == 1 && emulator_is_gpu_idle_ffi() == 1);
  load_ok();
  emulator_unload_program_ffi();
  CHECK(emulator_set_external_gpu_ffi(0) == RESULT_OK);
  CHECK(!g_emulator.nvdrv->ring_consumer_is_external);
  emulator_destroy_ffi();
}

int main(void) {
  test_abi_values();
  test_test_frame();
  test_without_emulator();
  test_running_pause_resume();
  test_wall_clock();
  test_fault_reports_pc();
  test_file_stays_readable();
  test_external_gpu();
  fixture_buffer_free(&g_image);
  puts("[wasm_entry_test] passed");
  return 0;
}
