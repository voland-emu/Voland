/**
 * The renderer as a WebAssembly module: what the GPU worker's TypeScript
 * calls (docs/DESIGN.md sections 13 and 16). Web only.
 *
 * It runs in the core's memory without being linked with it. Its static
 * data, stack and heap are at [LAYOUT_RENDERER_BASE, LAYOUT_RENDERER_END) in
 * linear memory, below everything of the core's (-sGLOBAL_BASE for both).
 * Emscripten's own sbrk would let the heap grow on into the core, so this
 * module defines one that fails at LAYOUT_RENDERER_END.
 *
 * Handles are emdawnwebgpu's: the worker makes the device and the canvas's
 * view with the browser's API and imports them. Each call takes over the
 * handle it is given and releases it, also when it fails.
 */
#ifndef SWITCH_GPU_WEB_MODULE_H
#define SWITCH_GPU_WEB_MODULE_H

#include <stdint.h>

#include <webgpu/webgpu.h>

/* `layout`: the core's Memory_Layout, at the address its layout_get_ffi()
 * returned; RESULT_INVALID_ARGUMENT if it is inside this module's own range (a
 * core built without the reservation). `format`: a WGPUTextureFormat.
 * Returns an Error_Code; 0 is RESULT_OK. One renderer per module. */
int32_t renderer_create_ffi(uint32_t layout, WGPUDevice device, uint32_t format,
                            uint32_t drains_ring);

/* renderer_drain(): 1 if records are left, else 0. */
int32_t renderer_drain_ffi(void);

/* width << 16 | height of the frame to draw, 0 if there is none. */
uint32_t renderer_next_frame_ffi(void);
/* Draws that frame. Returns an Error_Code. */
int32_t renderer_draw_frame_ffi(WGPUTextureView target);

/* The bytes of the range its heap has not used, for the log and the tests. */
uint32_t renderer_heap_left_ffi(void);

#endif /* SWITCH_GPU_WEB_MODULE_H */
