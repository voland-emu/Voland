/* web_module.h: exports, and the heap's limit. */
#include "gpu/renderer/web_module.h"

#include <emscripten/emscripten.h>
#include <emscripten/heap.h>
#include <errno.h>
#include <stdatomic.h>
#include <stddef.h>

#include "common/layout.h"
#include "common/log.h"
#include "gpu/renderer/renderer.h"

/* What bindings/renderer.ts passes as `format`. */
_Static_assert(WGPUTextureFormat_RGBA8Unorm == 0x16 && WGPUTextureFormat_BGRA8Unorm == 0x1B,
               "bindings/renderer.ts mirrors these two");

#define FRAME_WIDTH_SHIFT 16u
_Static_assert(LAYOUT_FRAMEBUFFER_MAX_WIDTH < (1u << FRAME_WIDTH_SHIFT) &&
                   LAYOUT_FRAMEBUFFER_MAX_HEIGHT < (1u << FRAME_WIDTH_SHIFT),
               "a frame's size must fit renderer_next_frame_ffi's result");

/* ---- The heap ends at LAYOUT_RENDERER_END (section 13, gate 3) --------- */

#define BREAK_ALIGNMENT 16u /* what malloc expects of sbrk */

extern char __heap_base; /* the linker's: where data and stack end */

static _Atomic uintptr_t g_break = (uintptr_t)&__heap_base;

/* These two replace Emscripten's, for malloc and everything else here. */
uintptr_t *emscripten_get_sbrk_ptr(void) { return (uintptr_t *)&g_break; }

void *sbrk(intptr_t increment);
void *sbrk(intptr_t increment) {
  uintptr_t old = atomic_load(&g_break);
  /* Growing only, like malloc asks; 0 reads the break. */
  if (increment < 0 || (uint64_t)increment > LAYOUT_RENDERER_END) {
    errno = ENOMEM;
    return (void *)-1; /* NOLINT: sbrk's contract */
  }
  const uint64_t bytes =
      ((uint64_t)increment + BREAK_ALIGNMENT - 1u) & ~(uint64_t)(BREAK_ALIGNMENT - 1u);
  do {
    if (old + bytes > LAYOUT_RENDERER_END) {
      errno = ENOMEM;
      return (void *)-1;
    }
  } while (!atomic_compare_exchange_weak(&g_break, &old, (uintptr_t)(old + bytes)));
  return (void *)old;
}

EMSCRIPTEN_KEEPALIVE uint32_t renderer_heap_left_ffi(void) {
  return (uint32_t)(LAYOUT_RENDERER_END - atomic_load(&g_break));
}

/* ---- The renderer ------------------------------------------------------ */

static Renderer *g_renderer;
static Renderer_Frame g_frame;

static int32_t report(Error error) {
  if (error.code != RESULT_OK) log_error("[renderer] %s", error.message);
  return (int32_t)error.code;
}

static Error create(uint32_t layout, WGPUDevice device, uint32_t format, bool drains_ring) {
  if (g_renderer) return ERR(RESULT_ALREADY_EXISTS, "one renderer per module");
  if (layout < LAYOUT_RENDERER_END) {
    return ERR(RESULT_INVALID_ARGUMENT, "the core does not leave the renderer its range");
  }
  const Error adopted = layout_adopt((const Memory_Layout *)(uintptr_t)layout);
  if (adopted.code != RESULT_OK) return adopted;
  const Renderer_Config config = {.device = device,
                                  .target_format = (WGPUTextureFormat)format,
                                  .drains_ring = drains_ring,
                                  .callback_mode = WGPUCallbackMode_AllowSpontaneous};
  const Error created = renderer_create(&config, &g_renderer);
  if (created.code != RESULT_OK) layout_destroy();
  return created;
}

EMSCRIPTEN_KEEPALIVE int32_t renderer_create_ffi(uint32_t layout, WGPUDevice device,
                                                 uint32_t format, uint32_t drains_ring) {
  const Error error = create(layout, device, format, drains_ring != 0);
  if (device) wgpuDeviceRelease(device);
  return report(error);
}

EMSCRIPTEN_KEEPALIVE int32_t renderer_drain_ffi(void) { return renderer_drain(g_renderer); }

EMSCRIPTEN_KEEPALIVE uint32_t renderer_next_frame_ffi(void) {
  if (!renderer_next_frame(g_renderer, &g_frame)) return 0;
  return g_frame.width << FRAME_WIDTH_SHIFT | g_frame.height;
}

EMSCRIPTEN_KEEPALIVE int32_t renderer_draw_frame_ffi(WGPUTextureView target) {
  const Error error = renderer_draw_frame(g_renderer, &g_frame, target);
  if (target) wgpuTextureViewRelease(target);
  return report(error);
}
