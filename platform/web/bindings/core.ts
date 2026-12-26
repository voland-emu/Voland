/**
 * Typed surface of the WASM core's exported functions. The actual module
 * is produced by `emcmake cmake ... && cmake --build build`, which emits
 * `switch_core.js` + `switch_core.wasm` (see CMakeLists.txt EXPORTED_
 * FUNCTIONS, mirrored 1:1 below). Every export is `_ffi` suffixed because
 * the real core functions take an `Emulator*` the JS side has no way to
 * name; each wrapper operates on the module-global instance instead.
 *
 * wasm32 (v3.29, §4/§24): pointers are i32 and cross as `number`;
 * uint64_t values (guest registers, cycle budgets) are still i64 and cross
 * as `bigint` (WASM_BIGINT is on by default). A raw i32 export result is
 * signed, so a pointer at or above 2 GiB comes back negative: callers
 * normalise with `>>> 0` (see cpu.worker.ts's layout read).
 */

export interface SwitchCoreExports {
  readonly _emulator_create_ffi:  () => number;
  readonly _emulator_destroy_ffi: () => void;
  /* Deprecated (v3.48): bypasses the scheduler; use the slice FFI below. */
  readonly _emulator_run_ffi:     (cycleBudget: bigint) => number; /* CPU_ExitReason */
  readonly _emulator_step_ffi:    () => number;                    /* CPU_ExitReason */

  readonly _layout_get_ffi:      () => number; /* Memory_Layout* in linear memory */
  readonly _cpu_backend_id_ffi:  () => number; /* CpuBackendId */

  readonly _cpu_get_reg_ffi: (index: number) => bigint;
  readonly _cpu_set_reg_ffi: (index: number, value: bigint) => void;
  readonly _cpu_get_pc_ffi:  () => bigint;

  /* Loads the image served by `volandSource` (below); returns a ResultCode.
   * `size` is the file size in bytes (a double: exact below 2^53). */
  readonly _emulator_load_program_ffi: (size: number, aslrSeed: number) => number;
  /* Pointer to the NUL-terminated message for the last failed load. */
  readonly _emulator_last_error_ffi:   () => number;

  /* §6 driver (src/driver.ts): one scheduler slice; returns a SliceKind.
   * hostNowMs is performance.now(). The rest of that slice is read back
   * with the getters. The timeout is an unsigned i32: read it `>>> 0`. */
  readonly _emulator_run_slice_ffi:         (sliceMs: number, hostNowMs: number) => number;
  readonly _emulator_slice_timeout_ms_ffi:  () => number;
  readonly _emulator_slice_stop_reason_ffi: () => number; /* StopReason */
  readonly _emulator_slice_stop_pc_ffi:     () => number; /* a double: exact below 2^53 */
  readonly _emulator_pause_ffi:  () => void;
  readonly _emulator_resume_ffi: () => void;
  /* The guest's clocks: POSIX seconds, Date.now() / 1000. After every load
   * and resume; ignored with no program loaded. */
  readonly _emulator_set_wall_clock_ffi: (posixSeconds: number) => void;

  /* Diagnostic: publishes one test frame through the §6 slots. 1 if it was
   * published, 0 if both slots are taken or there is no emulator. */
  readonly _emulator_publish_test_frame_ffi: () => number;

  /* Who carries out GPU commands (§13): 1 the renderer, 0 the core. Returns a
   * ResultCode; refused while a program is loaded. */
  readonly _emulator_set_external_gpu_ffi: (external: number) => number;
  /* 0 while the renderer still has commands of the loaded program. Until it
   * is idle, unloading does nothing and loading is refused. */
  readonly _emulator_is_gpu_idle_ffi: () => number;
  readonly _emulator_unload_program_ffi: () => void;

  /* Read by the core's EM_JS voland_source_read (core/stubs/wasm_entry.c):
   * copy `size` bytes at `offset` of the selected file into linear memory
   * at `outPtr` synchronously; return 0 on success, non-zero on failure.
   * Stays set until the next load: a program reads its RomFS as it runs. */
  volandSource: { read: (offset: number, outPtr: number, size: number) => number } | null;
}

/* Result codes, mirrors core/common/result.h. */
export const enum ResultCode {
  Ok               = 0,
  OutOfMemory      = 1,
  InvalidArgument  = 2,
  NotFound         = 3,
  IoError          = 4,
  NotImplemented   = 5,
  MemoryFault      = 6,
  NotContiguous    = 7,
  EncryptedInput   = 8,
  AlreadyExists    = 9,
}

/* Mirrors the #if ladder in core/stubs/wasm_entry.c's cpu_backend_id_ffi -
 * CPU_BACKEND is a CMake configure-time choice, never a runtime one, so
 * this sidesteps marshalling the backend's `name`/`version` C strings
 * across the FFI boundary for a value fixed at build time. */
export const enum CpuBackendId {
  Noop = 0,
  Interpreter = 1,
  Ballistic = 2,
}

export const CPU_BACKEND_DISPLAY_NAMES: Readonly<Record<number, string>> = {
  [CpuBackendId.Noop]:        "noop",
  [CpuBackendId.Interpreter]: "interpreter",
  [CpuBackendId.Ballistic]:   "ballistic",
};

/* CPU_ExitReason, mirrors core/cpu/cpu.h. */
export const enum CpuExitReason {
  CyclesElapsed = 0,
  Svc           = 1,
  Halt          = 2,
  Breakpoint    = 3,
  Fault         = 4,
}

/* ARM64 general-purpose register indices. Mirrors core/cpu/cpu.h.
 * Index 31 does not exist at this interface - there is no XZR/SP constant
 * here; SP has its own accessor and XZR is not architectural state. */
export const CPU_REG_X0  = 0;
export const CPU_REG_X29 = 29;
export const CPU_REG_X30 = 30;
