/**
 * The Tier 1 renderer: one C renderer against the standard webgpu.h
 * (docs/DESIGN.md section 13, "GPU backend interface").
 *
 * Built apart from the core library, and never linked into the core module:
 *
 *   web      its own WebAssembly module in the GPU worker, on the core's
 *            memory, in the range layout.h reserves for it (web_module.h)
 *   native   a static library that voland-cli links next to the core
 *
 * What it does so far:
 *   - carries out the GPU command ring's records: draws itself
 *     (guest_draw.h), the others with executor.h. On web, and on native when
 *     voland-cli runs with a WebGPU adapter; without one the core does it,
 *     and nothing is drawn. Then `drains_ring` is false;
 *   - draws the newest frame from the framebuffer slots.
 *
 * Every call belongs to the thread that owns the device. None waits, for the
 * GPU or for the core. The caller makes the device, because making one is
 * asynchronous and differs by platform.
 */
#ifndef SWITCH_GPU_RENDERER_H
#define SWITCH_GPU_RENDERER_H

#include <stdbool.h>
#include <stdint.h>

#include <webgpu/webgpu.h>

#include "common/result.h"

typedef struct Renderer Renderer;

typedef struct Renderer_Config {
  WGPUDevice device;               /* the renderer takes its own reference */
  WGPUTextureFormat target_format; /* of the views renderer_draw_frame gets */
  bool drains_ring;                /* whether this is the ring's consumer */
  /* When WebGPU may call back. Native: AllowProcessEvents, and the caller
   * runs wgpuInstanceProcessEvents on this thread. Web: AllowSpontaneous,
   * which there means from the worker's event loop. */
  WGPUCallbackMode callback_mode;
} Renderer_Config;

/* A layout must be live (layout_create, or layout_adopt in the web module).
 *   RESULT_INVALID_ARGUMENT  NULL argument or device, or no layout
 *   RESULT_OUT_OF_MEMORY     no room
 * A shader or pipeline that WebGPU rejects is reported by the device, later:
 * the owner listens for uncaptured errors. *out is NULL after a failure. */
Error renderer_create(const Renderer_Config *config, Renderer **out);
void renderer_destroy(Renderer *renderer); /* NULL is a no-op */

/* Records carried out per call of renderer_drain, so the worker gets back to
 * its event loop. */
#define RENDERER_DRAIN_RECORDS 1024u

typedef enum Renderer_Drain {
  /* Wait for the ring's write index to change from what it was BEFORE the
   * call. Always this without `drains_ring`. */
  RENDERER_DRAIN_EMPTY = 0,
  /* The limit was reached, or the completion ring is full: call again after
   * a turn of the event loop. */
  RENDERER_DRAIN_MORE = 1,
  /* The next record needs pixels the GPU has not finished: call again once it
   * has done what was submitted. */
  RENDERER_DRAIN_WAITS_FOR_GPU = 2,
} Renderer_Drain;

/* Carries out up to RENDERER_DRAIN_RECORDS records. Goes on after the device
 * is lost: draws are then skipped, and the rest only touches memory, so
 * programs keep running. */
Renderer_Drain renderer_drain(Renderer *renderer);
/* How many records it has carried out so far. */
uint64_t renderer_drained_records(const Renderer *renderer);

typedef struct Renderer_Frame {
  uint32_t width, height;
  uint32_t ticket; /* for framebuffer_consume(), by way of renderer_draw_frame */
} Renderer_Frame;

/* The newest frame nobody has drawn yet; false if there is none. The caller
 * sizes its target to it, then draws it. */
bool renderer_next_frame(Renderer *renderer, Renderer_Frame *out);

/* Uploads the frame, draws it over all of `target` (width x height), submits,
 * and frees its slot. One texel per pixel, no filtering, no color
 * conversion, alpha 1.
 *   RESULT_INVALID_ARGUMENT  NULL target, or a frame that is not the one
 *                            renderer_next_frame gave last
 *   RESULT_OUT_OF_MEMORY     WebGPU gave no texture; the slot is freed */
Error renderer_draw_frame(Renderer *renderer, const Renderer_Frame *frame, WGPUTextureView target);

#endif /* SWITCH_GPU_RENDERER_H */
