/**
 * Thin Emscripten entry point. Exposes the emulator public API as exported
 * C functions so the CPU worker can call into the core over ccall/cwrap.
 * See docs/DESIGN.md section 24 (WASM build flags, EXPORTED_FUNCTIONS).
 *
 * Wrappers are `_ffi` suffixed rather than the bare core function names:
 * `emulator_create`/`emulator_run`/etc. already exist as real functions
 * taking an `Emulator*` the JS side has no way to name, so each wrapper
 * here operates on the single module-global instance instead. `layout_get`
 * needs no wrapper since it already takes no arguments.
 */
#include "common/layout.h"
#include "common/log.h"
#include "emulator.h"
#include "gpu/framebuffer.h"
#include "hle/kernel/scheduler.h"
#include "hle/loader/byte_source.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#define EXPORT EMSCRIPTEN_KEEPALIVE
#else
#define EXPORT
#endif

/* Prototypes for -Wmissing-prototypes: these are called from JS, never
 * from another C translation unit, so there is nowhere sensible to put a
 * shared header - but the project's own strict-warnings policy (§3) still
 * requires one. */
EXPORT int emulator_create_ffi(void);
EXPORT void emulator_destroy_ffi(void);
EXPORT int emulator_run_ffi(uint64_t cycle_budget);
EXPORT int emulator_step_ffi(void);
EXPORT uint64_t cpu_get_reg_ffi(uint32_t index);
EXPORT void cpu_set_reg_ffi(uint32_t index, uint64_t value);
EXPORT uint64_t cpu_get_pc_ffi(void);
EXPORT int cpu_backend_id_ffi(void);
EXPORT uint32_t emulator_run_slice_ffi(uint32_t slice_ms, double host_now_ms);
EXPORT uint32_t emulator_slice_timeout_ms_ffi(void);
EXPORT uint32_t emulator_slice_stop_reason_ffi(void);
EXPORT double emulator_slice_stop_pc_ffi(void);
EXPORT void emulator_pause_ffi(void);
EXPORT void emulator_resume_ffi(void);
EXPORT void emulator_set_wall_clock_ffi(double posix_seconds);
EXPORT int emulator_publish_test_frame_ffi(void);
EXPORT uintptr_t layout_get_ffi(void);
EXPORT int emulator_load_program_ffi(double size, uint32_t aslr_seed);
EXPORT const char *emulator_last_error_ffi(void);
EXPORT int emulator_set_external_gpu_ffi(int external);
EXPORT int emulator_is_gpu_idle_ffi(void);
EXPORT void emulator_unload_program_ffi(void);

static Emulator g_emulator;
static int g_initialised = 0;
/* The last emulator_run_slice_ffi result (defined with it below). */
static Scheduler_Slice g_last_slice;

EXPORT int emulator_create_ffi(void)
{
  if (g_initialised)
    return 1;
  const Error err = emulator_create(&g_emulator);
  if (err.code != RESULT_OK)
  {
    log_error("[wasm_entry] emulator_create failed: %s", err.message);
    return 0;
  }
  g_initialised = 1;
  return 1;
}

EXPORT void emulator_destroy_ffi(void)
{
  if (!g_initialised)
    return;
  emulator_destroy(&g_emulator);
  g_initialised = 0;
  memset(&g_last_slice, 0, sizeof g_last_slice); /* its stop_thread is gone */
}

/* Returns CPU_ExitReason as an int. Deprecated (v3.48): bypasses the
 * scheduler; the worker drives programs with emulator_run_slice_ffi. Kept
 * exported until the debugger (§23) decides whether it wants a raw run. */
EXPORT int emulator_run_ffi(uint64_t cycle_budget)
{
  if (!g_initialised)
    return -1;
  return (int)emulator_run(&g_emulator, cycle_budget);
}

EXPORT int emulator_step_ffi(void)
{
  if (!g_initialised)
    return -1;
  return (int)emulator_step(&g_emulator);
}

EXPORT uint64_t cpu_get_reg_ffi(uint32_t index)
{
  if (!g_initialised)
    return 0;
  return g_emulator.cpu_backend->get_reg(g_emulator.cpu_state, (uint8_t)index);
}

EXPORT void cpu_set_reg_ffi(uint32_t index, uint64_t value)
{
  if (!g_initialised)
    return;
  g_emulator.cpu_backend->set_reg(g_emulator.cpu_state, (uint8_t)index, value);
}

EXPORT uint64_t cpu_get_pc_ffi(void)
{
  if (!g_initialised)
    return 0;
  return g_emulator.cpu_backend->get_pc(g_emulator.cpu_state);
}

/* Numeric backend id rather than marshalling `name`/`version` C strings
 * across the FFI boundary - platform/web/bindings/core.ts keeps the
 * matching display-name table. Sidesteps string-pointer marshalling
 * entirely for a value that is fixed at compile time anyway
 * (CPU_BACKEND is a CMake configure-time choice, never a runtime one). */
EXPORT int cpu_backend_id_ffi(void)
{
#if defined(SWITCH_CPU_BACKEND_NOOP)
  return 0; /* CpuBackendId.Noop, bindings/core.ts */
#elif defined(SWITCH_CPU_BACKEND_INTERPRETER)
  return 1; /* CpuBackendId.Interpreter, bindings/core.ts */
#else
  return -1;
#endif
}

/* Returns a linear-memory pointer to the live Memory_Layout struct (§4) as
 * a plain integer, cast from the module's own address space: uintptr_t,
 * so under wasm32 it is an i32 and reaches JS as a Number (§24).
 * platform/web bindings/layout.ts mirrors the C struct field-for-field
 * and reads it back out of the shared WebAssembly.Memory at this offset. */
EXPORT uintptr_t layout_get_ffi(void)
{
  const Memory_Layout *layout = layout_get();
  return (uintptr_t)layout;
}

/* Loading (§12, §15). The image is a `File` the CPU worker holds; the core
 * reads it through a Byte_Source whose callback calls back into JS, which
 * does a synchronous FileReaderSync read of File.slice() straight into
 * linear memory. Offsets and sizes cross as doubles (exact below 2^53, far
 * beyond any title) so the call needs no BigInt. The JS side sets
 * Module.volandSource = { read(offset, outPtr, size) -> 0 on success }
 * before calling emulator_load_program_ffi, and leaves it there until the
 * next load: a program reads its RomFS from the file as it runs (§15). */
#ifdef __EMSCRIPTEN__
/* `>>> 0`: a pointer arrives as a signed i32, and the heap lies above guest
 * RAM, past 2 GiB (§4), where it would be negative. */
EM_JS(int, voland_source_read, (double offset, void *out, double size), {
  try {
    return Module.volandSource.read(offset, out >>> 0, size);
  } catch (e) {
    return 1;
  }
})
#endif

/* Room for the longest loader diagnostic (nca_parse.c's messages run to
 * roughly 200 bytes); longer text is truncated, never overrun. */
#define LOAD_ERROR_MESSAGE_BYTES 512u

static char g_last_error[LOAD_ERROR_MESSAGE_BYTES];

#if !defined(__EMSCRIPTEN__) && defined(VOLAND_WASM_ENTRY_TEST)
static const Byte_Source *g_test_source;
#endif

static Error web_source_read(void *user, uint64_t offset, void *out, uint64_t size)
{
  (void)user;
#ifdef __EMSCRIPTEN__
  if (voland_source_read((double)offset, out, (double)size) == 0)
    return OK;
  return ERR(RESULT_IO_ERROR, "reading the selected file failed");
#elif defined(VOLAND_WASM_ENTRY_TEST)
  /* tests/wasm_entry_test.c stands in for the JS file reader. */
  return g_test_source ? g_test_source->read(g_test_source->user, offset, out, size)
                       : ERR(RESULT_IO_ERROR, "no test source");
#else
  (void)offset;
  (void)out;
  (void)size;
  return ERR(RESULT_NOT_IMPLEMENTED, "file reads are provided by the web platform");
#endif
}

/* Who carries out GPU commands (emulator.h): 1 the renderer, 0 the core. A
 * Result code; refused while a program is loaded. */
EXPORT int emulator_set_external_gpu_ffi(int external)
{
  if (!g_initialised)
    return (int)RESULT_INVALID_ARGUMENT;
  return (int)emulator_set_external_gpu(&g_emulator, external != 0).code;
}

/* 0 while the renderer still has GPU commands of this program. */
EXPORT int emulator_is_gpu_idle_ffi(void)
{
  return !g_initialised || emulator_is_gpu_idle(&g_emulator);
}

/* Does nothing while emulator_is_gpu_idle_ffi() is 0. */
EXPORT void emulator_unload_program_ffi(void)
{
  if (!g_initialised || !emulator_is_gpu_idle(&g_emulator))
    return;
  emulator_unload_program(&g_emulator);
  memset(&g_last_slice, 0, sizeof g_last_slice); /* its stop_thread is gone */
}

/* Returns the Result code (0 = OK); the message is then available from
 * emulator_last_error_ffi(). Replaces any previously loaded program. */
EXPORT int emulator_load_program_ffi(double size, uint32_t aslr_seed)
{
  g_last_error[0] = '\0';
  if (!g_initialised)
    return (int)RESULT_INVALID_ARGUMENT;
  /* First, whatever comes of the new file: the worker has already put it in
   * the place of the old one, which a running program still reads (§15). If
   * the GPU is still busy with the old one, the load below is refused. */
  emulator_unload_program_ffi();
  if (!(size > 0))
    return (int)RESULT_INVALID_ARGUMENT;
  const Byte_Source source = {.user = NULL, .size = (uint64_t)size, .read = web_source_read};
  const Error err = emulator_load_program(&g_emulator, &source, aslr_seed);
  if (err.code != RESULT_OK && err.message)
  {
    strncpy(g_last_error, err.message, sizeof g_last_error - 1);
    g_last_error[sizeof g_last_error - 1] = '\0';
  }
  return (int)err.code;
}

/* NUL-terminated message for the last failed load (empty on success). The
 * pointer is stable until the next load. */
EXPORT const char *emulator_last_error_ffi(void)
{
  return g_last_error;
}

/* §6 driver entry. Runs one scheduler slice and returns its kind (the
 * Scheduler_Slice_Kind values, mirrored by bindings/core.ts SliceKind);
 * the rest of that slice is read back with the getters below, which
 * avoids marshalling a struct across the boundary. host_now_ms is the
 * worker's performance.now(): monotonic, fractional milliseconds, sent
 * as a double so no BigInt is needed; negative or NaN counts as 0. With
 * no emulator the slice is STOPPED (ALL_EXITED). */
#define FFI_NS_PER_MS 1000000.0

/* Heartbeat (layout.h LAYOUT_CONTROL_VT_MS_WORD): the scheduler's virtual
 * time in whole milliseconds, truncated to 32 bits. A plain atomic store
 * into the control region, which is host memory, not guest memory. */
static void publish_vt_ms(void)
{
  const Memory_Layout *layout = layout_get();
  if (!layout)
    return;
  _Atomic uint32_t *words = (_Atomic uint32_t *)(uintptr_t)layout->control_region_base;
  const uint32_t vt_ms = (uint32_t)(g_emulator.scheduler.vt / VT_CYCLES_PER_MILLISECOND);
  atomic_store(&words[LAYOUT_CONTROL_VT_MS_WORD], vt_ms);
}

EXPORT uint32_t emulator_run_slice_ffi(uint32_t slice_ms, double host_now_ms)
{
  if (!g_initialised)
  {
    memset(&g_last_slice, 0, sizeof g_last_slice);
    g_last_slice.kind = SCHEDULER_SLICE_STOPPED;
    g_last_slice.stop_reason = SCHEDULER_STOP_ALL_EXITED;
    return (uint32_t)g_last_slice.kind;
  }
  const uint64_t host_now_ns = host_now_ms > 0 ? (uint64_t)(host_now_ms * FFI_NS_PER_MS) : 0;
  g_last_slice = emulator_run_slice(&g_emulator, slice_ms, host_now_ns);
  publish_vt_ms();
  return (uint32_t)g_last_slice.kind;
}

/* IDLE: wall milliseconds to wait, SCHEDULER_SLICE_WAIT_FOREVER for no
 * timeout. A wasm i32 reaches JS signed, so JS reads it with `>>> 0`. */
EXPORT uint32_t emulator_slice_timeout_ms_ffi(void)
{
  return g_last_slice.timeout_ms;
}

/* STOPPED: the Scheduler_Stop_Reason (bindings/core.ts StopReason). */
EXPORT uint32_t emulator_slice_stop_reason_ffi(void)
{
  return (uint32_t)g_last_slice.stop_reason;
}

/* STOPPED by a thread: that thread's PC (the faulting or halting
 * instruction, for the log); 0 otherwise. A double: guest addresses are
 * below 2^39, exact in a double, and need no BigInt. */
EXPORT double emulator_slice_stop_pc_ffi(void)
{
  if (!g_initialised || !g_last_slice.stop_thread)
    return 0;
  return (double)g_emulator.cpu_backend->get_pc(g_last_slice.stop_thread->cpu_state);
}

/* Host pause / resume (emulator.h). The worker bumps the wake word after
 * either, so an idle wait notices at once. */
EXPORT void emulator_pause_ffi(void)
{
  if (g_initialised)
    emulator_pause(&g_emulator);
}

EXPORT void emulator_resume_ffi(void)
{
  if (g_initialised)
    emulator_resume(&g_emulator);
}

/* The wall clock for time:u (emulator.h), as Date.now() / 1000. NaN and
 * values no calendar reaches are ignored. */
#define FFI_MAX_POSIX_SECONDS 253402300799.0 /* 9999-12-31 23:59:59 UTC */

EXPORT void emulator_set_wall_clock_ffi(double posix_seconds)
{
  if (g_initialised && posix_seconds >= 0 && posix_seconds <= FFI_MAX_POSIX_SECONDS)
    emulator_set_wall_clock(&g_emulator, (int64_t)posix_seconds);
}

/* Diagnostic: publishes one 1280x720 test frame through the real §6
 * handoff, so the path to the screen can be checked before any guest can
 * draw (vi: is Phase 4). Quadrants: red, green / blue, white, which makes a
 * flipped image or swapped channels visible. Returns 1 if it was
 * published, 0 if both slots are taken or there is no emulator. */
EXPORT int emulator_publish_test_frame_ffi(void)
{
  return framebuffer_publish_test_frame().code == RESULT_OK;
}

#if !defined(__EMSCRIPTEN__) && !defined(VOLAND_WASM_ENTRY_TEST)
int main(void)
{
  log_info("[wasm_entry] native build, running smoke test");
  Emulator emu;
  const Error err = emulator_create(&emu);
  if (err.code != RESULT_OK)
  {
    log_error("emulator_create failed: %s", err.message);
    return 1;
  }
  const CPU_ExitReason reason = emulator_run(&emu, 1000);
  log_info("[wasm_entry] emulator_run exit reason=%d", (int)reason);
  emulator_destroy(&emu);
  return 0;
}
#endif
