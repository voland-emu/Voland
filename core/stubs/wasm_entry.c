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
#include "hle/loader/byte_source.h"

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
EXPORT uintptr_t layout_get_ffi(void);
EXPORT int emulator_load_program_ffi(double size, uint32_t aslr_seed);
EXPORT const char *emulator_last_error_ffi(void);

static Emulator g_emulator;
static int g_initialised = 0;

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
}

/* Returns CPU_ExitReason as an int; scheduler_tick (§7) replaces this
 * caller once Phase 2 lands. */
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
 * before calling emulator_load_program_ffi. */
#ifdef __EMSCRIPTEN__
EM_JS(int, voland_source_read, (double offset, void *out, double size), {
  try {
    return Module.volandSource.read(offset, out, size);
  } catch (e) {
    return 1;
  }
})
#endif

/* Room for the longest loader diagnostic (nca_parse.c's messages run to
 * roughly 200 bytes); longer text is truncated, never overrun. */
#define LOAD_ERROR_MESSAGE_BYTES 512u

static char g_last_error[LOAD_ERROR_MESSAGE_BYTES];

static Error web_source_read(void *user, uint64_t offset, void *out, uint64_t size)
{
  (void)user;
#ifdef __EMSCRIPTEN__
  if (voland_source_read((double)offset, out, (double)size) == 0)
    return OK;
  return ERR(RESULT_IO_ERROR, "reading the selected file failed");
#else
  (void)offset;
  (void)out;
  (void)size;
  return ERR(RESULT_NOT_IMPLEMENTED, "file reads are provided by the web platform");
#endif
}

/* Returns the Result code (0 = OK); the message is then available from
 * emulator_last_error_ffi(). Replaces any previously loaded program. */
EXPORT int emulator_load_program_ffi(double size, uint32_t aslr_seed)
{
  g_last_error[0] = '\0';
  if (!g_initialised)
    return (int)RESULT_INVALID_ARGUMENT;
  if (!(size > 0))
    return (int)RESULT_INVALID_ARGUMENT;
  if (g_emulator.program_loaded)
    emulator_unload_program(&g_emulator);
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

#ifndef __EMSCRIPTEN__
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
