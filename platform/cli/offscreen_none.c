/* offscreen.h for builds without a WebGPU library (GPU_BACKEND other than
 * webgpu). */
#include "offscreen.h"

#include <stddef.h>

static const Error k_unavailable = {
    .code = RESULT_NOT_IMPLEMENTED,
    .message = "this build has no WebGPU library; configure with the native-cli preset"};

bool offscreen_available(void) { return false; }

Error offscreen_create(const Offscreen_Config *config, Offscreen **out) {
  (void)config;
  if (out) *out = NULL;
  return k_unavailable;
}

void offscreen_destroy(Offscreen *offscreen) { (void)offscreen; }

const char *offscreen_adapter_name(const Offscreen *offscreen) {
  (void)offscreen;
  return "none";
}

Error offscreen_render(Offscreen *offscreen, uint32_t width, uint32_t height,
                       const uint8_t *pixels, const uint8_t **out_pixels) {
  (void)offscreen;
  (void)width;
  (void)height;
  (void)pixels;
  (void)out_pixels;
  return k_unavailable;
}

Error offscreen_run_gpu(Offscreen *offscreen, uint32_t *out_records) {
  (void)offscreen;
  if (out_records) *out_records = 0;
  return k_unavailable;
}
