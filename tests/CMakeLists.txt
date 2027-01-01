# smoke_phase0 is the cross-subsystem integration path (emulator/cpu/hle/
# vmm wired together); layout_test and vmm_test are common/layout's (§4)
# and common/vmm's (§5) own unit tests. Further per-subsystem tests land
# alongside the subsystems they cover (CLAUDE.md: "every C subsystem
# ships tests in tests/").

add_executable(smoke_phase0 smoke_phase0.c)
target_link_libraries(smoke_phase0 PRIVATE switch_core)
add_test(NAME smoke_phase0 COMMAND smoke_phase0)

add_executable(layout_test layout_test.c)
target_link_libraries(layout_test PRIVATE switch_core)
add_test(NAME layout_test COMMAND layout_test)

# Seqlock + input/output regions (§18). The stress test spawns a writer
# thread on pthreads platforms; the core itself stays thread-free (§7).
find_package(Threads REQUIRED)
add_executable(input_region_test input_region_test.c)
target_link_libraries(input_region_test PRIVATE switch_core Threads::Threads)
add_test(NAME input_region_test COMMAND input_region_test)

# Framebuffer slots (§6): the stress test runs a producer thread.
add_executable(framebuffer_test framebuffer_test.c)
target_link_libraries(framebuffer_test PRIVATE switch_core Threads::Threads)
add_test(NAME framebuffer_test COMMAND framebuffer_test)

# core/audio (§14): the ring, the sample arithmetic, the 5 ms ticks.
foreach(audio_test audio_ring_test audio_dsp_test audio_output_test)
  add_executable(${audio_test} ${audio_test}.c)
  target_link_libraries(${audio_test} PRIVATE switch_core Threads::Threads)
  add_test(NAME ${audio_test} COMMAND ${audio_test})
endforeach()

# GPU completion ring (§13): the stress test runs a producer thread.
add_executable(completion_test completion_test.c)
target_link_libraries(completion_test PRIVATE switch_core Threads::Threads)
add_test(NAME completion_test COMMAND completion_test)

# GPU command ring (§13): the stress test runs a producer thread.
add_executable(command_stream_test command_stream_test.c)
target_link_libraries(command_stream_test PRIVATE switch_core Threads::Threads)
add_test(NAME command_stream_test COMMAND command_stream_test)

# The GPU command decoder, its pieces, and the executor (§13).
foreach(gpu_test gmmu_test push_buffer_test macro_test decoder_test executor_test
        shader_test shader_flow_test texture_decode_test address_map_test)
  add_executable(${gpu_test} ${gpu_test}.c)
  target_link_libraries(${gpu_test} PRIVATE switch_core)
  add_test(NAME ${gpu_test} COMMAND ${gpu_test})
endforeach()
if(NOT EMSCRIPTEN)
  find_library(MATH_LIBRARY m)
  if(MATH_LIBRARY)
    target_link_libraries(executor_test PRIVATE ${MATH_LIBRARY}) # pow
  endif()
endif()

add_executable(vmm_test vmm_test.c)
target_link_libraries(vmm_test PRIVATE switch_core)
add_test(NAME vmm_test COMMAND vmm_test)

#
# core/hle/loader (§1.6, §12): one unit test per parser over synthesized
# images from loader_fixtures.c, plus loader_smoke for the composed
# bootstrap path (NCA -> ExeFS -> npdm, NCA -> ExeFS -> NSO -> segment,
# NCA -> RomFS -> file).
#
add_library(loader_fixtures STATIC loader_fixtures.c)
target_include_directories(loader_fixtures PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
# NSO fixtures compress segments with the vendored LZ4 (core/third_party).
target_link_libraries(loader_fixtures PRIVATE switch_core)

foreach(loader_test byte_source_test exefs_test romfs_test npdm_test nca_parse_test nso_test nro_test loader_smoke)
  add_executable(${loader_test} ${loader_test}.c)
  target_link_libraries(${loader_test} PRIVATE switch_core loader_fixtures)
  add_test(NAME ${loader_test} COMMAND ${loader_test})
endforeach()

# voland-cli (§17): the parts, then whole commands in process.
foreach(cli_unit_test cli_options_test frame_image_test file_source_test runner_test cli_test)
  add_executable(${cli_unit_test} ${cli_unit_test}.c)
  target_link_libraries(${cli_unit_test} PRIVATE voland_cli loader_fixtures)
  target_compile_definitions(${cli_unit_test} PRIVATE
    $<$<C_COMPILER_ID:MSVC>:_CRT_SECURE_NO_WARNINGS>)
  add_test(NAME ${cli_unit_test} COMMAND ${cli_unit_test})
endforeach()

# The programs of gpu_program.h, gpu_loop_program.h, gpu_draw_program.h and
# tone_program.h as the browser tests read them (§13, §14). After changing one: gpu_program_test --write
add_executable(gpu_program_test gpu_program_test.c)
target_link_libraries(gpu_program_test PRIVATE switch_core loader_fixtures)
target_compile_definitions(gpu_program_test PRIVATE
  GPU_PROGRAM_TEXT="${CMAKE_CURRENT_SOURCE_DIR}/gpu_program.txt"
  GPU_LOOP_PROGRAM_TEXT="${CMAKE_CURRENT_SOURCE_DIR}/gpu_loop_program.txt"
  GPU_DRAW_PROGRAM_TEXT="${CMAKE_CURRENT_SOURCE_DIR}/gpu_draw_program.txt"
  TONE_LOOP_PROGRAM_TEXT="${CMAKE_CURRENT_SOURCE_DIR}/tone_loop_program.txt"
  $<$<C_COMPILER_ID:MSVC>:_CRT_SECURE_NO_WARNINGS>)
add_test(NAME gpu_program_test COMMAND gpu_program_test)

# The same picture through a real WebGPU adapter. Skipped where there is
# none; CI's native-cli job checks first that its runner has one.
if(GPU_BACKEND STREQUAL "webgpu")
  add_executable(renderer_test renderer_test.c)
  target_link_libraries(renderer_test PRIVATE switch_renderer)
  add_test(NAME renderer_test COMMAND renderer_test)
  set_tests_properties(renderer_test PROPERTIES SKIP_RETURN_CODE 77)
  add_executable(offscreen_test offscreen_test.c)
  target_link_libraries(offscreen_test PRIVATE voland_cli)
  add_test(NAME offscreen_test COMMAND offscreen_test)
  set_tests_properties(offscreen_test PROPERTIES SKIP_RETURN_CODE 77)
  add_executable(guest_draw_test guest_draw_test.c)
  target_link_libraries(guest_draw_test PRIVATE switch_renderer)
  add_test(NAME guest_draw_test COMMAND guest_draw_test)
  set_tests_properties(guest_draw_test PROPERTIES SKIP_RETURN_CODE 77)
  add_executable(shader_wgsl_test shader_wgsl_test.c)
  target_link_libraries(shader_wgsl_test PRIVATE switch_renderer)
  add_test(NAME shader_wgsl_test COMMAND shader_wgsl_test)
  set_tests_properties(shader_wgsl_test PROPERTIES SKIP_RETURN_CODE 77)
  # The program itself, against the golden hash; 8 is CLI_EXIT_NO_GPU.
  add_test(NAME voland_cli_webgpu COMMAND voland-cli test-frame --renderer webgpu
    --expect-hash 6056b7c29f70ea8661a50700a574faf45bb42d60bb44afe0ec64c90ba681b1e3)
  set_tests_properties(voland_cli_webgpu PROPERTIES SKIP_RETURN_CODE 8)
endif()

# The §6 driver FFI (core/stubs/wasm_entry.c), compiled natively: the test
# includes the entry translation unit itself (VOLAND_WASM_ENTRY_TEST).
add_executable(wasm_entry_test wasm_entry_test.c)
target_include_directories(wasm_entry_test PRIVATE ${PROJECT_SOURCE_DIR}/core)
target_link_libraries(wasm_entry_test PRIVATE switch_core loader_fixtures)
add_test(NAME wasm_entry_test COMMAND wasm_entry_test)

#
# core/hle/kernel (§12 process bootstrap): the page allocator and address
# space are pure units; process_test drives the bootstrap over a
# synthesized ExeFS and asserts through vmm.
#
add_executable(page_allocator_test page_allocator_test.c)
target_link_libraries(page_allocator_test PRIVATE switch_core)
add_test(NAME page_allocator_test COMMAND page_allocator_test)

add_executable(address_space_test address_space_test.c)
target_link_libraries(address_space_test PRIVATE switch_core)
add_test(NAME address_space_test COMMAND address_space_test)

add_executable(process_test process_test.c)
target_link_libraries(process_test PRIVATE switch_core loader_fixtures)
add_test(NAME process_test COMMAND process_test)

# Homebrew (§25 Phase 2): process_bootstrap_nro and emulator_load_nro over a
# synthesized NRO; runs the program end to end when the backend executes.
add_executable(nro_load_test nro_load_test.c)
target_link_libraries(nro_load_test PRIVATE switch_core loader_fixtures)
add_test(NAME nro_load_test COMMAND nro_load_test)

#
# core/hle/kernel TLS + threads (§12 "TLS is the transport"): tls_test
# drives the block allocator over a real vmm; thread_test arms threads
# through the noop backend and asserts the register file and
# tpidrro_el0 through the backend interface.
#
add_executable(tls_test tls_test.c)
target_link_libraries(tls_test PRIVATE switch_core)
add_test(NAME tls_test COMMAND tls_test)

add_executable(thread_test thread_test.c)
target_link_libraries(thread_test PRIVATE switch_core)
add_test(NAME thread_test COMMAND thread_test)

# core/hle/kernel/scheduler (§7): scheduler_test drives the scheduler
# with a scripted fake backend (exact rules, every preset) and, on the
# interpreter, with real A64 threads (cross-core spin, CNTVCT_EL0).
add_executable(scheduler_test scheduler_test.c)
target_link_libraries(scheduler_test PRIVATE switch_core)
add_test(NAME scheduler_test COMMAND scheduler_test)

#
# core/hle/kernel/svc_memory (§25 checkbox 5): SVC-path tests over a real
# process_bootstrap()'d Process, driven through hle_on_svc the way
# thread_test drives thread SVCs.
#
add_executable(svc_memory_test svc_memory_test.c)
target_link_libraries(svc_memory_test PRIVATE switch_core loader_fixtures)
add_test(NAME svc_memory_test COMMAND svc_memory_test)

# SetMemoryPermission and SetMemoryAttribute, through hle_on_svc over a
# loaded NRO.
add_executable(svc_memory_attribute_test svc_memory_attribute_test.c)
target_link_libraries(svc_memory_attribute_test PRIVATE switch_core loader_fixtures)
add_test(NAME svc_memory_attribute_test COMMAND svc_memory_attribute_test)

# core/hle/kernel/svc_info (§12 GetInfo): every type through hle_on_svc over
# a loaded NRO, and libnx's startup arithmetic on the answers.
add_executable(svc_info_test svc_info_test.c)
target_link_libraries(svc_info_test PRIVATE switch_core loader_fixtures)
add_test(NAME svc_info_test COMMAND svc_info_test)

#
# core/hle/kernel/ipc + core/hle/services/sm (§25 Phase 1 "Minimal IPC +
# sm: stub"): ipc_test and sm_test are pure unit tests (no vmm/CPU
# backend - ipc.h/sm.h's design goal); svc_ipc_test is the SVC-path test,
# driven through hle_on_svc like svc_memory_test.c.
#
add_executable(ipc_test ipc_test.c)
target_link_libraries(ipc_test PRIVATE switch_core)
add_test(NAME ipc_test COMMAND ipc_test)

add_executable(sm_test sm_test.c)
target_link_libraries(sm_test PRIVATE switch_core)
add_test(NAME sm_test COMMAND sm_test)

add_executable(svc_ipc_test svc_ipc_test.c)
target_link_libraries(svc_ipc_test PRIVATE switch_core loader_fixtures)
add_test(NAME svc_ipc_test COMMAND svc_ipc_test)

# nvdrv (§12 item 6, §13): syncpoint_test is a pure unit test; nvdrv_test
# is the SVC-path test over a loaded NRO, with libnx-shaped messages.
add_executable(syncpoint_test syncpoint_test.c)
target_link_libraries(syncpoint_test PRIVATE switch_core)
add_test(NAME syncpoint_test COMMAND syncpoint_test)

add_executable(nvdrv_test nvdrv_test.c)
target_link_libraries(nvdrv_test PRIVATE switch_core loader_fixtures Threads::Threads)
add_test(NAME nvdrv_test COMMAND nvdrv_test)

# vi:, the buffer queue and npads (§12 items 7 and 9, §13): pure unit tests, then
# the SVC-path test with libnx-shaped messages.
foreach(vi_unit_test block_linear_test parcel_test buffer_queue_test npad_test)
  add_executable(${vi_unit_test} ${vi_unit_test}.c)
  target_link_libraries(${vi_unit_test} PRIVATE switch_core)
  add_test(NAME ${vi_unit_test} COMMAND ${vi_unit_test})
endforeach()

# The services libnx opens before main (§12), and shared memory (§4).
foreach(startup_test shared_memory_test set_sys_test apm_test applet_test time_test
        fsp_test memory_fs_test hid_test audout_test audio_renderer_test audren_test)
  add_executable(${startup_test} ${startup_test}.c)
  target_link_libraries(${startup_test} PRIVATE switch_core loader_fixtures)
  add_test(NAME ${startup_test} COMMAND ${startup_test})
endforeach()

add_executable(vi_test vi_test.c)
target_link_libraries(vi_test PRIVATE switch_core loader_fixtures)
add_test(NAME vi_test COMMAND vi_test)

# The thread SVCs and CloseHandle (svc_thread.h, v3.49), driven through
# hle_on_svc like svc_ipc_test.
add_executable(svc_thread_test svc_thread_test.c)
target_link_libraries(svc_thread_test PRIVATE switch_core loader_fixtures)
add_test(NAME svc_thread_test COMMAND svc_thread_test)

# The sync SVCs (svc_sync.h, v3.50) and the event pool (event.h).
add_executable(svc_sync_test svc_sync_test.c)
target_link_libraries(svc_sync_test PRIVATE switch_core loader_fixtures)
add_test(NAME svc_sync_test COMMAND svc_sync_test)
add_executable(event_test event_test.c)
target_link_libraries(event_test PRIVATE switch_core)
add_test(NAME event_test COMMAND event_test)

# CreateTransferMemory (svc_memory.h) and its pool (transfer_memory.h).
add_executable(svc_transfer_memory_test svc_transfer_memory_test.c)
target_link_libraries(svc_transfer_memory_test PRIVATE switch_core loader_fixtures)
add_test(NAME svc_transfer_memory_test COMMAND svc_transfer_memory_test)
add_executable(transfer_memory_test transfer_memory_test.c)
target_link_libraries(transfer_memory_test PRIVATE switch_core)
add_test(NAME transfer_memory_test COMMAND transfer_memory_test)

#
# core/hle/kernel/handle_table (§12): the per-process handle table.
#
add_executable(handle_table_test handle_table_test.c)
target_link_libraries(handle_table_test PRIVATE switch_core)
add_test(NAME handle_table_test COMMAND handle_table_test)

#
# core/cpu/a64 + core/cpu/backends/interpreter (§25 Phase 2, §10): the
# generated decoder (a64_decode_test), data-driven instruction vectors
# (a64_vector_test) and backend behaviour that vectors cannot express -
# bounded execution, exits, precise faults, virtual time (interpreter_test).
# Encodings in the .inc tables are LLVM's assembly of the quoted text.
#
foreach(a64_test a64_decode_test a64_vector_test interpreter_test)
  add_executable(${a64_test} ${a64_test}.c)
  target_link_libraries(${a64_test} PRIVATE switch_core)
  add_test(NAME ${a64_test} COMMAND ${a64_test})
endforeach()

# The soft-float library (core/cpu/a64/fp.c): hand-checked vectors for
# everything the host cannot judge (FZ, DN, NaN order, min/max, compares),
# and a comparison with the host's IEEE 754 arithmetic in all four rounding
# modes (native only; it reports "skipped" elsewhere). -frounding-math stops
# the compiler from folding or reordering across fesetround.
add_executable(a64_fp_test a64_fp_test.c)
target_link_libraries(a64_fp_test PRIVATE switch_core)
add_test(NAME a64_fp_test COMMAND a64_fp_test)
# Cryptographic Extension and CRC32 semantics (core/cpu/a64/crypto_ext.c).
add_executable(a64_crypto_test a64_crypto_test.c)
target_link_libraries(a64_crypto_test PRIVATE switch_core)
add_test(NAME a64_crypto_test COMMAND a64_crypto_test)
add_executable(a64_fp_host_test a64_fp_host_test.c)
target_link_libraries(a64_fp_host_test PRIVATE switch_core)
if(NOT EMSCRIPTEN)
  find_library(MATH_LIBRARY m)
  if(MATH_LIBRARY)
    target_link_libraries(a64_fp_host_test PRIVATE ${MATH_LIBRARY})
  endif()
  if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(a64_fp_host_test PRIVATE -frounding-math -ffp-contract=off)
  endif()
endif()
add_test(NAME a64_fp_host_test COMMAND a64_fp_host_test)

# The decoder is generated from core/cpu/a64/forms/*.forms and the output is
# committed; this fails when the two disagree.
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
  add_test(NAME a64gen_check
           COMMAND ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/tools/a64gen/a64gen.py --check
           WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
endif()

#
# Differential fuzzing against Unicorn (DESIGN.md section 10). Opt-in:
# -DVOLAND_UNICORN_FUZZ=ON. Unicorn is GPLv2, so it links into this one test
# binary only (never switch_core, never anything shipped), and the target is
# absent unless the option is on. The fuzzer builds
# its instruction words from the encoding patterns of core/cpu/a64/forms/*.forms,
# regenerated into the build tree by tools/a64gen/fuzz_patterns.py.
#
if(VOLAND_UNICORN_FUZZ)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  find_path(UNICORN_INCLUDE_DIR unicorn/unicorn.h
            HINTS ENV UNICORN_ROOT PATH_SUFFIXES include)
  find_library(UNICORN_LIBRARY unicorn
               HINTS ENV UNICORN_ROOT PATH_SUFFIXES lib lib64)
  if(NOT UNICORN_INCLUDE_DIR OR NOT UNICORN_LIBRARY)
    message(FATAL_ERROR
      "VOLAND_UNICORN_FUZZ=ON but Unicorn was not found. Install libunicorn "
      "(>= 2.0.1; e.g. 'pacman -S unicorn', 'apt install libunicorn-dev') or "
      "point UNICORN_INCLUDE_DIR and UNICORN_LIBRARY at it.")
  endif()

  file(GLOB A64_FORMS_FILES CONFIGURE_DEPENDS
       ${PROJECT_SOURCE_DIR}/core/cpu/a64/forms/*.forms)
  set(A64_FUZZ_FORMS_INC ${CMAKE_CURRENT_BINARY_DIR}/a64_fuzz_forms.inc)
  add_custom_command(
    OUTPUT ${A64_FUZZ_FORMS_INC}
    COMMAND ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/tools/a64gen/fuzz_patterns.py
            --out ${A64_FUZZ_FORMS_INC}
    DEPENDS ${A64_FORMS_FILES}
            ${PROJECT_SOURCE_DIR}/tools/a64gen/fuzz_patterns.py
            ${PROJECT_SOURCE_DIR}/tools/a64gen/a64gen.py
    COMMENT "Generating A64 fuzz patterns from the forms")

  add_executable(a64_unicorn_fuzz a64_unicorn_fuzz.c ${A64_FUZZ_FORMS_INC})
  target_include_directories(a64_unicorn_fuzz PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
  target_include_directories(a64_unicorn_fuzz SYSTEM PRIVATE ${UNICORN_INCLUDE_DIR})
  target_link_libraries(a64_unicorn_fuzz PRIVATE switch_core ${UNICORN_LIBRARY})

  # A fixed seed and iteration count: a regression run, reproducible bit for
  # bit. Longer or differently seeded campaigns run the binary directly
  # (a64_unicorn_fuzz --help).
  add_test(NAME a64_unicorn_fuzz
           COMMAND a64_unicorn_fuzz --seed 1 --iterations 200000)
endif()
