# The Tier 1 renderer (docs/DESIGN.md section 13): a library over webgpu.h,
# and on web a WebAssembly module of its own. switch_core never links it.
#
# It links switch_core for the few files both sides share (layout, framebuffer
# slots, log): the linker takes only those out of the archive.

add_library(switch_renderer STATIC renderer.c guest_draw.c)
target_link_libraries(switch_renderer PUBLIC switch_core)

if(EMSCRIPTEN)
  target_compile_options(switch_renderer PUBLIC "${VOLAND_EMDAWNWEBGPU_PORT}")
  add_executable(switch_renderer_wasm web_module.c)
  target_link_libraries(switch_renderer_wasm PRIVATE switch_renderer)
  target_link_options(switch_renderer_wasm PRIVATE
    "${VOLAND_EMDAWNWEBGPU_PORT}" ${VOLAND_RENDERER_MODULE_LINK_FLAGS})
  # Next to switch_core.js, where the page's build picks both up.
  set_target_properties(switch_renderer_wasm PROPERTIES
    OUTPUT_NAME "switch_renderer"
    SUFFIX ".js"
    RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR}/core
  )
else()
  target_link_libraries(switch_renderer PUBLIC dawn::webgpu_dawn)
endif()
