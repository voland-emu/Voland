# voland-cli (docs/DESIGN.md section 17): the headless runner. A library, so
# that the tests can drive the program in process, and a main().

add_library(voland_cli STATIC
  cli.c
  file_source.c
  frame_image.c
  options.c
  runner.c
)
target_include_directories(voland_cli PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(voland_cli PUBLIC switch_core)
target_compile_definitions(voland_cli PRIVATE $<$<C_COMPILER_ID:MSVC>:_CRT_SECURE_NO_WARNINGS>)

if(GPU_BACKEND STREQUAL "webgpu")
  include(Dawn.cmake)
  target_sources(voland_cli PRIVATE offscreen_webgpu.c)
  target_link_libraries(voland_cli PRIVATE dawn::webgpu_dawn)
else()
  target_sources(voland_cli PRIVATE offscreen_none.c)
endif()

add_executable(voland-cli main.c)
target_link_libraries(voland-cli PRIVATE voland_cli)
