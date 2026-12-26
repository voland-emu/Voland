/**
 * Carries out command records in software. See docs/DESIGN.md section 13.
 *
 * The command ring's consumer: on the CPU worker, or inside the renderer
 * (renderer.h) in the GPU worker, never both. It is what makes the
 * GPU's memory work real everywhere at once: fences, semaphores, uploads,
 * copies and color clears, with no graphics API, in the noop, headless and
 * web builds alike. A frame that was only cleared or copied then reaches the
 * screen through vi:'s existing copy.
 *
 * It does not draw and never will. The renderer uses it for the records that
 * only touch memory; builds without a GPU use it alone, and then a DRAW is
 * logged once and skipped, and a BARRIER does nothing.
 */
#ifndef SWITCH_GPU_EXECUTOR_H
#define SWITCH_GPU_EXECUTOR_H

#include <stdbool.h>
#include <stdint.h>

#include "gpu/command_stream.h"

/* Carries out up to `max_records` records, fewer if the ring runs empty or the
 * completion ring is full (a SYNCPOINT record then stays where it is). Returns
 * how many it did.
 *
 * Every range is checked against guest RAM, every rectangle against its
 * surface; a record that fails is logged and skipped. */
uint32_t gpu_executor_run(uint32_t max_records);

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
