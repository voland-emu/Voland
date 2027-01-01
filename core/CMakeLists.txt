# Builds the platform-agnostic C11 emulator core. See docs/DESIGN.md section 2.

set(SWITCH_CORE_SOURCES
  common/log.c
  common/arena.c
  common/layout.c
  common/seqlock.c
  common/vmm.c
  cpu/cpu.c
  cpu/backends/noop/noop.c
  cpu/backends/interpreter/interpreter.c
  cpu/a64/gen/a64_decode.c
  cpu/a64/fp.c
  cpu/a64/crypto_ext.c
  audio/audio_ring.c
  audio/audio_dsp.c
  audio/audio_output.c
  gpu/framebuffer.c
  gpu/completion.c
  gpu/block_linear.c
  gpu/command_stream.c
  gpu/decoder.c
  gpu/executor.c
  gpu/surface.c
  gpu/macro.c
  gpu/memory/address_map.c
  gpu/memory/gmmu.c
  gpu/push_buffer.c
  gpu/shader/decompiler.c
  gpu/shader/backends/wgsl.c
  gpu/texture/decode.c
  hle/hle.c
  hle/kernel/page_allocator.c
  hle/kernel/address_space.c
  hle/kernel/process.c
  hle/kernel/svc_memory.c
  hle/kernel/svc_info.c
  hle/kernel/ipc.c
  hle/kernel/svc_ipc.c
  hle/kernel/handle_table.c
  hle/kernel/svc_thread.c
  hle/kernel/event.c
  hle/kernel/transfer_memory.c
  hle/kernel/shared_memory.c
  hle/kernel/svc_sync.c
  hle/kernel/tls.c
  hle/kernel/thread.c
  hle/kernel/scheduler.c
  hle/services/service_handles.c
  hle/services/sm/sm.c
  hle/services/set/set_sys.c
  hle/services/apm/apm.c
  hle/services/applet/applet.c
  hle/services/time/time_service.c
  hle/services/hid/input_region.c
  hle/services/hid/npad.c
  hle/services/hid/hid_shared_memory.c
  hle/services/hid/hid.c
  hle/services/audio/audout.c
  hle/services/audio/audio_renderer.c
  hle/services/audio/audren.c
  hle/services/fsp/fsp_srv.c
  hle/services/fsp/memory_fs.c
  hle/services/nvdrv/nvdrv.c
  hle/services/nvdrv/syncpoint.c
  hle/services/nvdrv/nvmap.c
  hle/services/nvdrv/nvhost_ctrl.c
  hle/services/nvdrv/nvhost_ctrl_gpu.c
  hle/services/nvdrv/nvhost_as_gpu.c
  hle/services/nvdrv/nvhost_gpu.c
  hle/services/nvdrv/nvhost_host1x.c
  hle/services/vi/vi.c
  hle/services/vi/buffer_queue.c
  hle/services/vi/parcel.c
  hle/services/vi/present.c
  hle/loader/byte_source.c
  hle/loader/nca_parse.c
  hle/loader/exefs.c
  hle/loader/romfs.c
  hle/loader/npdm.c
  hle/loader/nso.c
  hle/loader/nro.c
  emulator.c
)

#
# The ONLY third-party code in core/: single-file LZ4 (BSD-2) for NSO
# segment decompression (docs/DESIGN.md �12, �26). Built with every
# allocating entry point compiled out, so the object contains no
# malloc/calloc/free - the loader uses LZ4_decompress_safe over arena
# storage and tests use the stack-state LZ4_compress_default.
#
set(SWITCH_CORE_THIRD_PARTY_SOURCES
  third_party/lz4/lz4.c
)
# Upstream lz4.c defines one non-static helper without a prototype
# (LZ4_loadDict_internal); relax -Wmissing-prototypes for that file only.
# Every other project warning stays on and lz4.c is clean under them.
set_source_files_properties(${SWITCH_CORE_THIRD_PARTY_SOURCES} PROPERTIES
  COMPILE_DEFINITIONS "LZ4_STATIC_LINKING_ONLY_DISABLE_MEMORY_ALLOCATION;LZ4_HEAPMODE=0"
  COMPILE_OPTIONS "$<$<C_COMPILER_ID:GNU,Clang>:-Wno-missing-prototypes>"
)

set(SWITCH_CORE_PUBLIC_HEADERS
  common/log.h
  common/arena.h
  common/assert.h
  common/result.h
  common/layout.h
  common/seqlock.h
  common/vmm.h
  cpu/cpu.h
  cpu/backends/noop/noop.h
  cpu/backends/interpreter/interpreter.h
  cpu/a64/insn.h
  cpu/a64/decoder.h
  cpu/a64/decode_support.h
  cpu/a64/fp.h
  cpu/a64/crypto_ext.h
  cpu/a64/gen/a64_op.h
  common/virtual_time.h
  audio/audio_ring.h
  audio/audio_dsp.h
  audio/audio_output.h
  gpu/framebuffer.h
  gpu/completion.h
  gpu/block_linear.h
  gpu/command_stream.h
  gpu/decoder.h
  gpu/executor.h
  gpu/surface.h
  gpu/macro.h
  gpu/maxwell.h
  gpu/memory/address_map.h
  gpu/memory/gmmu.h
  gpu/push_buffer.h
  gpu/shader/decompiler.h
  gpu/shader/backends/wgsl.h
  gpu/texture/decode.h
  hle/hle.h
  hle/kernel/page_allocator.h
  hle/kernel/address_space.h
  hle/kernel/process.h
  hle/kernel/svc_memory.h
  hle/kernel/shared_memory.h
  hle/kernel/svc_info.h
  hle/kernel/ipc.h
  hle/kernel/svc_ipc.h
  hle/kernel/tls.h
  hle/kernel/thread.h
  hle/kernel/scheduler.h
  hle/services/service_handles.h
  hle/services/sm/sm.h
  hle/services/set/set_sys.h
  hle/services/apm/apm.h
  hle/services/applet/applet.h
  hle/services/time/time_service.h
  hle/services/hid/input_region.h
  hle/services/hid/npad.h
  hle/services/hid/hid_shared_memory.h
  hle/services/hid/hid.h
  hle/services/audio/audio_result.h
  hle/services/audio/audout.h
  hle/services/audio/audren_wire.h
  hle/services/audio/audio_renderer.h
  hle/services/audio/audren.h
  hle/services/fsp/fsp_srv.h
  hle/services/fsp/memory_fs.h
  hle/services/nvdrv/nvdrv.h
  hle/services/nvdrv/nv_device.h
  hle/services/nvdrv/syncpoint.h
  hle/services/nvdrv/nvmap.h
  hle/services/nvdrv/nvhost_ctrl.h
  hle/services/nvdrv/nvhost_ctrl_gpu.h
  hle/services/nvdrv/nvhost_as_gpu.h
  hle/services/nvdrv/nvhost_gpu.h
  hle/services/nvdrv/nvhost_host1x.h
  hle/services/vi/vi.h
  hle/services/vi/buffer_queue.h
  hle/services/vi/parcel.h
  hle/services/vi/present.h
  hle/loader/byte_source.h
  hle/loader/nca_parse.h
  hle/loader/exefs.h
  hle/loader/romfs.h
  hle/loader/npdm.h
  hle/loader/nso.h
  hle/loader/nro.h
  emulator.h
)

add_library(switch_core STATIC ${SWITCH_CORE_SOURCES} ${SWITCH_CORE_THIRD_PARTY_SOURCES})

target_include_directories(switch_core PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
)

# MSVC gates <stdatomic.h> (common/seqlock.h, §18) behind this flag; PUBLIC
# so the tests that include the header compile the same way.
target_compile_options(switch_core PUBLIC $<$<C_COMPILER_ID:MSVC>:/experimental:c11atomics>)

#
# Backend selection. Every backend obeys CPU_Backend; a single define wires
# cpu_get_active_backend() to the compiled-in choice. The noop and interpreter
# backends are always compiled in (tests link CPU_BACKEND_INTERPRETER directly
# whatever the active backend is); ballistic will add its own subdirectory.
#
if(CPU_BACKEND STREQUAL "noop")
  target_compile_definitions(switch_core PUBLIC SWITCH_CPU_BACKEND_NOOP=1)
elseif(CPU_BACKEND STREQUAL "interpreter")
  target_compile_definitions(switch_core PUBLIC SWITCH_CPU_BACKEND_INTERPRETER=1)
elseif(CPU_BACKEND STREQUAL "ballistic")
  message(FATAL_ERROR "ballistic backend is a Phase 5 deliverable, not yet built (§10)")
else()
  message(FATAL_ERROR "Unknown CPU_BACKEND '${CPU_BACKEND}'")
endif()

#
# Web build: expose the core as a WASM module directly from this target.
#
if(EMSCRIPTEN)
  add_executable(switch_core_wasm stubs/wasm_entry.c)
  target_link_libraries(switch_core_wasm PRIVATE switch_core)
  set_target_properties(switch_core_wasm PROPERTIES
    OUTPUT_NAME "switch_core"
    SUFFIX ".js"
  )
  target_link_options(switch_core_wasm PRIVATE ${VOLAND_CORE_MODULE_LINK_FLAGS})
endif()
