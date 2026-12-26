/**
 * Offscreen WebGPU: draws a frame into a texture and reads it back
 * (docs/DESIGN.md §17 "offscreen render-to-texture via Dawn").
 *
 * The drawing is the renderer's (gpu/renderer/renderer.h), the one the web
 * page uses, fed through the framebuffer slots like there: one texel per
 * pixel, no filtering or colour conversion. So the colours read back equal
 * the frame's on every conforming adapter, which is what the golden test
 * asserts; alpha comes back as 255 whatever it was. This file makes the
 * device and the target, and waits for the result.
 *
 * Written against the standard webgpu.h (string views, futures). It waits
 * with wgpuInstanceProcessEvents only, which Dawn and wgpu-native both
 * implement. No webgpu.h type appears here, so a build without a WebGPU
 * library compiles the callers unchanged: offscreen_available() is then
 * false and offscreen_create() fails.
 *
 * Every call belongs to the thread that created the context. Waiting for
 * the GPU blocks the host thread between slices; nothing in HLE does.
 */
#ifndef VOLAND_CLI_OFFSCREEN_H
#define VOLAND_CLI_OFFSCREEN_H

#include <stdbool.h>
#include <stdint.h>

#include "common/result.h"

#define OFFSCREEN_ADAPTER_NAME_BYTES 128u
/* Longest wait for one GPU operation; past it, RESULT_IO_ERROR. */
#define OFFSCREEN_TIMEOUT_MS 30000u

typedef struct Offscreen Offscreen;

typedef struct Offscreen_Config {
  bool software_adapter; /* forceFallbackAdapter */
} Offscreen_Config;

/* Was this build linked with a WebGPU library? */
bool offscreen_available(void);

/* Requests an adapter and a device.
 *   RESULT_NOT_IMPLEMENTED   built without WebGPU
 *   RESULT_NOT_FOUND         no adapter of that kind on this machine
 *   RESULT_IO_ERROR          the device failed
 *   RESULT_OUT_OF_MEMORY     the context could not be allocated
 * *out is NULL after a failure. */
Error offscreen_create(const Offscreen_Config *config, Offscreen **out);
void offscreen_destroy(Offscreen *offscreen); /* NULL is a no-op */

/* The adapter's name, for logs. */
const char *offscreen_adapter_name(const Offscreen *offscreen);

/* Draws `pixels` (tightly packed RGBA8, top row first) and waits for the
 * result. Needs a live layout: the pixels go through a framebuffer slot, and
 * a published frame that nobody has taken is dropped. *out_pixels has the
 * same layout and size, and stays valid until the next render or destroy.
 *   RESULT_INVALID_ARGUMENT  NULL argument, no live layout, or a size
 *                            that is 0 or above LAYOUT_FRAMEBUFFER_MAX_WIDTH / _HEIGHT
 *   RESULT_OUT_OF_MEMORY     no room for the result
 *   RESULT_IO_ERROR          WebGPU validation error, lost device, failed
 *                            map or timeout; the message says which. The
 *                            context can then only be destroyed. */
Error offscreen_render(Offscreen *offscreen, uint32_t width, uint32_t height,
                       const uint8_t *pixels, const uint8_t **out_pixels);

/* Carries out every command in the GPU command ring (renderer_drain) and
 * waits for the GPU where that has to. Needs a live layout. *out_records: how
 * many it did. offscreen_render's errors. */
Error offscreen_run_gpu(Offscreen *offscreen, uint32_t *out_records);

#endif /* VOLAND_CLI_OFFSCREEN_H */
