/**
 * Surfaces in guest memory: rows of bytes, in pitch or block-linear layout,
 * over physical ranges. See docs/DESIGN.md section 13.
 *
 * Taken out of executor.c, unchanged, because the renderer needs the same
 * for loading and storing what it draws to. For whoever consumes command
 * records: a view checks every range against guest RAM when it is opened,
 * and a rectangle has to be checked before it is moved.
 */
#ifndef SWITCH_GPU_SURFACE_H
#define SWITCH_GPU_SURFACE_H

#include <stdbool.h>
#include <stdint.h>

#include "gpu/command_stream.h"

typedef struct Gpu_Surface_View {
  const Gpu_Surface *surface;
  const Gpu_Range *ranges;
  uint64_t size; /* of all ranges */
  /* The range used last, and where it starts in the surface's memory. */
  uint32_t current;
  uint64_t current_start;
} Gpu_Surface_View;

/* `ranges` are the record's, `record_ranges` of them. Both pointers must
 * outlive the view. False if a range is not guest RAM or not the record's. */
bool gpu_surface_open(const Gpu_Surface *surface, const Gpu_Range *ranges, uint32_t record_ranges,
                      Gpu_Surface_View *out);
/* Whether a rectangle, which is not empty, lies in the surface's memory. */
bool gpu_surface_contains(const Gpu_Surface_View *view, const Gpu_Rect *rect);
/* Whether its rows do not overlap in memory. */
bool gpu_surface_rows_are_apart(const Gpu_Surface_View *view, const Gpu_Rect *rect);

/* `bytes` of row `y` from byte `x`, inside a rectangle that is contained. */
void gpu_surface_read(Gpu_Surface_View *view, uint32_t x, uint32_t y, uint8_t *out,
                      uint32_t bytes);
void gpu_surface_write(Gpu_Surface_View *view, uint32_t x, uint32_t y, const uint8_t *data,
                       uint32_t bytes);

/* Bytes that physical ranges hold together, from `offset` on. Zeros, and
 * false, for what is past their end or not guest RAM. */
bool gpu_ranges_read(const Gpu_Range *ranges, uint32_t count, uint64_t offset, void *out,
                     uint64_t bytes);
bool gpu_ranges_overlap(const Gpu_Range *a, uint32_t a_count, const Gpu_Range *b,
                        uint32_t b_count);

#endif /* SWITCH_GPU_SURFACE_H */
