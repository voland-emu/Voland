/**
 * Carries out command records in software. See docs/DESIGN.md section 13.
 *
 * The command ring's first consumer, on the CPU worker. It is what makes the
 * GPU's memory work real everywhere at once: fences, semaphores, uploads,
 * copies and color clears, with no graphics API, in the noop, headless and
 * web builds alike. A frame that was only cleared or copied then reaches the
 * screen through vi:'s existing copy.
 *
 * It does not draw and never will. When the WebGPU renderer lands it becomes
 * the ring's consumer, and this code moves with it for the records that only
 * touch memory; builds without a GPU keep using it alone. Until then its
 * output is also the reference the renderer's clears are compared with.
 */
#ifndef SWITCH_GPU_EXECUTOR_H
#define SWITCH_GPU_EXECUTOR_H

#include <stdbool.h>
#include <stdint.h>

#include "common/vmm.h"
#include "gpu/command_stream.h"

/* Carries out records until the ring is empty, or the completion ring is full
 * (a SYNCPOINT record then stays where it is). True if it did any.
 *
 * Every range is checked against guest RAM, every rectangle against its
 * surface; a record that fails is logged and skipped. */
bool gpu_executor_run(VMM_Context *vmm);

#define GPU_COLOR_MAX_PIXEL_BYTES 4u

/* A clear value as the bytes of one pixel. */
typedef struct Gpu_Clear_Pixel {
  uint32_t size; /* bytes */
  uint8_t bytes[GPU_COLOR_MAX_PIXEL_BYTES];
  uint8_t mask[GPU_COLOR_MAX_PIXEL_BYTES]; /* bits to write, from GPU_CLEAR_* */
} Gpu_Clear_Pixel;

/* False for a format that cannot be cleared yet (maxwell.h lists those that
 * can). Floats are clamped to [0, 1], NaN is 0, and rounded to nearest; sRGB
 * formats encode red, green and blue. The same bits on every host: no libm
 * in the result. */
bool gpu_clear_pixel(uint32_t format, const uint32_t value[4], uint32_t channels,
                     Gpu_Clear_Pixel *out);

#endif /* SWITCH_GPU_EXECUTOR_H */
