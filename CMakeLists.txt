cmake_minimum_required(VERSION 3.24)
project(Voland
  VERSION 0.0.1
  DESCRIPTION "Nintendo Switch emulator, WASM-first C core"
  LANGUAGES C)

#
# Options (see docs/DESIGN.md section 24)
#
set(CPU_BACKEND "noop" CACHE STRING "CPU backend: noop|interpreter|ballistic")
set_property(CACHE CPU_BACKEND PROPERTY STRINGS noop interpreter ballistic)

# webgpu links the renderer and a pinned Dawn into voland-cli
# (cmake/Dawn.cmake). auto has no native renderer and downloads nothing. The
# web build has the renderer whatever this says.
set(GPU_BACKEND "auto" CACHE STRING "GPU backend: webgpu|vulkan|metal|d3d12|auto")
set_property(CACHE GPU_BACKEND PROPERTY STRINGS webgpu vulkan metal d3d12 auto)

set(AUDIO_BACKEND "auto" CACHE STRING "Audio backend: wasapi|coreaudio|pipewire|none|auto (web: none, §14)")
set_property(CACHE AUDIO_BACKEND PROPERTY STRINGS wasapi coreaudio pipewire none auto)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE "Debug" CACHE STRING "Debug|Release|RelWithDebInfo" FORCE)
endif()

#
# Language settings. Core is C11 strict, no C++ anywhere in core (§3).
#
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

#
# Strict warnings on the core. No exceptions-based error handling.
#
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
  add_compile_options(-Wall -Wextra -Wpedantic -Wshadow -Wstrict-prototypes
                      -Wmissing-prototypes -Wno-unused-parameter)
endif()

message(STATUS "Voland configuration")
message(STATUS "  CPU_BACKEND:   ${CPU_BACKEND}")
message(STATUS "  GPU_BACKEND:   ${GPU_BACKEND}")
message(STATUS "  AUDIO_BACKEND: ${AUDIO_BACKEND}")
message(STATUS "  Build type:    ${CMAKE_BUILD_TYPE}")

#
# WASM / Emscripten build flags (see docs/DESIGN.md section 24).
#
# The core module owns no memory of its own: the boot sequence (§16)
# creates ONE shared wasm32 WebAssembly.Memory and imports it in, sized
# to fit guest RAM + every layout.h region + Emscripten's own data/stack/
# heap. INITIAL_MEMORY here, TOTAL_MEMORY_PAGES in platform/web/src/
# memory.ts and LAYOUT_LINEAR_MEMORY_PAGES in core/common/layout.h must
# all equal 65535 pages (4_294_901_760 bytes, 4 GiB minus one page, §4) -
# growth is disabled, so a mismatch is an instantiation-time failure, not
# silent truncation. platform/web/tests/unit/memory.test.ts checks them.
#
if(EMSCRIPTEN)
  # Minimum toolchain (mirrors global.json). The flag spellings below are
  # verified against 6.0.9; refuse older SDKs here rather than let them fail
  # later with an opaque unknown-flag or wasm32/wasm64 link error.
  set(VOLAND_MIN_EMSCRIPTEN_VERSION 6.0.9)
  if(EMSCRIPTEN_VERSION VERSION_LESS VOLAND_MIN_EMSCRIPTEN_VERSION)
    message(FATAL_ERROR
      "Emscripten ${EMSCRIPTEN_VERSION} is too old; Voland requires "
      ">= ${VOLAND_MIN_EMSCRIPTEN_VERSION} (see global.json). "
      "Run: emsdk install latest && emsdk activate latest")
  endif()

  # pthreads change codegen (shared-memory atomics), not just link
  # behavior - the flags are REQUIRED on both the compile and link lines.
  #
  # Spellings are the ones emcc 6.0.9 accepts without -Wdeprecated:
  # -pthread (not -sUSE_PTHREADS=1). No -m64: the core is wasm32 since
  # v3.29 (§4); memory64 returns only with Switch 2 (§24 absent-flags table).
  set(VOLAND_WASM_CODEGEN_FLAGS
    -msimd128                 # REQUIRED: NEON -> WASM SIMD; ~4x slowdown without
    -pthread                   # implies SHARED_MEMORY (shared-memory atomics)
    -sSHARED_MEMORY=1          # redundant under -pthread; kept for explicitness
  )
  add_compile_options(${VOLAND_WASM_CODEGEN_FLAGS})
  add_link_options(
    ${VOLAND_WASM_CODEGEN_FLAGS}
    -sWASM=1
    -sIMPORTED_MEMORY=1        # host creates the single WebAssembly.Memory (§16)
    -sINITIAL_MEMORY=4294901760   # 65535 pages: 4 GiB minus one page (§4); must
                                  # equal the host's initial; with growth disabled
                                  # this IS the maximum, so no separate
                                  # MAXIMUM_MEMORY - views never go stale
    -sALLOW_MEMORY_GROWTH=0       # fixed at boot (§4); never enable
    -sMODULARIZE=1             # emits a factory function, not a self-executing script
    -sEXPORT_ES6=1             # ...as an ES module, so a worker can `import()` it
    -sENVIRONMENT=worker       # only ever instantiated inside a worker
  )
  # What only the core module gets (core/CMakeLists.txt). The renderer is a
  # second module in the same memory, and has the 64 MiB below the core's
  # static data to itself (§13): GLOBAL_BASE is LAYOUT_RENDERER_END of
  # core/common/layout.h.
  set(VOLAND_CORE_MODULE_LINK_FLAGS
    -sGLOBAL_BASE=67108864
    -sEXPORT_NAME=createVolandCoreModule
    "-sEXPORTED_FUNCTIONS=['_emulator_create_ffi','_emulator_destroy_ffi',
                            '_emulator_run_ffi','_emulator_step_ffi',
                            '_layout_get_ffi','_cpu_backend_id_ffi',
                            '_cpu_get_reg_ffi','_cpu_set_reg_ffi','_cpu_get_pc_ffi',
                            '_emulator_load_program_ffi','_emulator_last_error_ffi',
                            '_emulator_run_slice_ffi','_emulator_slice_timeout_ms_ffi',
                            '_emulator_slice_stop_reason_ffi','_emulator_slice_stop_pc_ffi',
                            '_emulator_pause_ffi','_emulator_resume_ffi','_emulator_set_wall_clock_ffi',
                            '_emulator_publish_test_frame_ffi','_emulator_set_external_gpu_ffi',
                            '_emulator_is_gpu_idle_ffi','_emulator_unload_program_ffi']"
    "-sEXPORTED_RUNTIME_METHODS=['ccall','cwrap']"
  )
  # The renderer module's (core/gpu/renderer/CMakeLists.txt): from
  # LAYOUT_RENDERER_BASE up.
  set(VOLAND_RENDERER_MODULE_LINK_FLAGS
    -sGLOBAL_BASE=1024
    -sEXPORT_NAME=createVolandRendererModule
    -sABORTING_MALLOC=0        # its heap has an end: malloc returns NULL there
    -sDEFAULT_TO_CXX=1         # emdawnwebgpu has a C++ part
    "-sEXPORTED_FUNCTIONS=['_renderer_create_ffi','_renderer_drain_ffi','_renderer_next_frame_ffi',
                            '_renderer_draw_frame_ffi','_renderer_heap_left_ffi',
                            '_malloc']"
    "-sEXPORTED_RUNTIME_METHODS=['WebGPU']"
  )
endif()

add_subdirectory(core)

# The renderer (section 13): always on the web, natively with
# GPU_BACKEND=webgpu. Dawn is a C++ library, so linking it needs a C++
# compiler; Voland has no C++ source.
if(EMSCRIPTEN OR GPU_BACKEND STREQUAL "webgpu")
  if(NOT EMSCRIPTEN)
    enable_language(CXX)
  endif()
  include(cmake/Dawn.cmake)
  add_subdirectory(core/gpu/renderer)
endif()

# voland-cli, the native headless runner (section 17).
if(NOT EMSCRIPTEN)
  add_subdirectory(platform/cli)
endif()

#
# Optional: tests (Phase 0 ships with a smoke test only)
#
option(SWITCH_EMU_BUILD_TESTS "Build test binaries" ON)
# Differential fuzzing of the A64 interpreter against Unicorn (DESIGN.md section
# 10). Off by default and never part of CI's default jobs: Unicorn is GPLv2, so
# the fuzzer is a developer-run test tool that is linked only into its own
# test binary and is never shipped. Needs libunicorn >= 2.0.1 and Python 3.
option(VOLAND_UNICORN_FUZZ "Build the Unicorn differential fuzzer (GPLv2 dependency, opt-in)" OFF)
if(SWITCH_EMU_BUILD_TESTS AND NOT EMSCRIPTEN)
  enable_testing()
  add_subdirectory(tests)
endif()
