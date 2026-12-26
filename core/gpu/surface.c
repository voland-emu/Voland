#include "gpu/surface.h"

#include <string.h>

#include "gpu/block_linear.h"

/* A GOB is 32 pieces of 16 bytes: the longest run of a row that is together
 * in memory. */
#define PIECE_BYTES 16u

bool gpu_surface_open(const Gpu_Surface *surface, const Gpu_Range *ranges, uint32_t record_ranges,
                      Gpu_Surface_View *out) {
  if (surface->range_count == 0 || surface->range_count > GPU_COMMAND_MAX_RANGES ||
      surface->first_range > record_ranges ||
      surface->range_count > record_ranges - surface->first_range) {
    return false;
  }
  *out = (Gpu_Surface_View){.surface = surface, .ranges = ranges + surface->first_range};
  for (uint32_t i = 0; i < surface->range_count; i++) {
    uint8_t *host = NULL;
    const Gpu_Range *range = &out->ranges[i];
    if (range->size == 0 ||
        vmm_layout_physical_to_host(range->guest_pa, range->size, &host).code != RESULT_OK) {
      return false;
    }
    out->size += range->size;
  }
  return true;
}

bool gpu_surface_contains(const Gpu_Surface_View *view, const Gpu_Rect *rect) {
  const Gpu_Surface *s = view->surface;
  if (rect->width_bytes == 0 || rect->rows == 0) return false;
  if (s->layout == GPU_SURFACE_PITCH) {
    const int64_t first = (int64_t)s->row_zero + (int64_t)rect->y * s->pitch + rect->x_bytes;
    const int64_t last = first + (int64_t)(rect->rows - 1u) * s->pitch;
    const int64_t low = first < last ? first : last;
    const int64_t high = first < last ? last : first;
    return low >= 0 && high <= (int64_t)view->size &&
           rect->width_bytes <= (uint64_t)((int64_t)view->size - high);
  }
  if (s->layout != GPU_SURFACE_BLOCK_LINEAR || s->pitch <= 0) return false;
  const uint64_t needed = block_linear_size((uint32_t)s->pitch, s->rows, s->block_height_log2);
  return needed != 0 && needed <= view->size &&
         (uint64_t)rect->x_bytes + rect->width_bytes <= (uint32_t)s->pitch &&
         (uint64_t)rect->y + rect->rows <= s->rows;
}

/* Rows that overlap would let a small record write without end. */
bool gpu_surface_rows_are_apart(const Gpu_Surface_View *view, const Gpu_Rect *rect) {
  const int64_t pitch = view->surface->pitch;
  return view->surface->layout == GPU_SURFACE_BLOCK_LINEAR || rect->rows == 1 ||
         (pitch < 0 ? -pitch : pitch) >= (int64_t)rect->width_bytes;
}

/* The host memory at `offset` of the surface's memory, and in *out_size how
 * much of the `wanted` bytes is together there. */
static uint8_t *memory_at(Gpu_Surface_View *view, uint64_t offset, uint32_t wanted,
                          uint32_t *out_size) {
  while (offset < view->current_start) {
    view->current--;
    view->current_start -= view->ranges[view->current].size;
  }
  while (offset - view->current_start >= view->ranges[view->current].size) {
    view->current_start += view->ranges[view->current].size;
    view->current++;
  }
  const Gpu_Range *range = &view->ranges[view->current];
  const uint64_t into = offset - view->current_start;
  *out_size = range->size - into < wanted ? (uint32_t)(range->size - into) : wanted;
  uint8_t *host = NULL;
  (void)vmm_layout_physical_to_host(range->guest_pa + into, *out_size, &host);
  return host;
}

/* Where byte `x` of row `y` is, and in *out_size how much of the row is
 * together from there. */
static uint64_t offset_of(const Gpu_Surface *s, uint32_t x, uint32_t y, uint32_t wanted,
                          uint32_t *out_size) {
  if (s->layout == GPU_SURFACE_PITCH) {
    *out_size = wanted;
    return (uint64_t)((int64_t)s->row_zero + (int64_t)y * s->pitch + x);
  }
  const uint32_t in_piece = x % PIECE_BYTES;
  *out_size = wanted < PIECE_BYTES - in_piece ? wanted : PIECE_BYTES - in_piece;
  return block_linear_gob_offset((uint32_t)s->pitch, s->block_height_log2, x, y) +
         block_linear_offset_in_gob(x % BLOCK_LINEAR_GOB_WIDTH_BYTES, y % BLOCK_LINEAR_GOB_ROWS);
}

/* The next bytes of a row that are together in memory. */
static uint8_t *next_run(Gpu_Surface_View *view, uint32_t x, uint32_t y, uint32_t wanted,
                         uint32_t *out_size) {
  uint32_t run = 0;
  const uint64_t offset = offset_of(view->surface, x, y, wanted, &run);
  return memory_at(view, offset, run, out_size);
}

void gpu_surface_read(Gpu_Surface_View *view, uint32_t x, uint32_t y, uint8_t *out,
                      uint32_t bytes) {
  for (uint32_t done = 0; done < bytes;) {
    uint32_t size = 0;
    const uint8_t *memory = next_run(view, x + done, y, bytes - done, &size);
    memcpy(out + done, memory, size);
    done += size;
  }
}

void gpu_surface_write(Gpu_Surface_View *view, uint32_t x, uint32_t y, const uint8_t *data,
                       uint32_t bytes) {
  for (uint32_t done = 0; done < bytes;) {
    uint32_t size = 0;
    uint8_t *memory = next_run(view, x + done, y, bytes - done, &size);
    memcpy(memory, data + done, size);
    done += size;
  }
}

/* ------------------------------------------------------------------ */
/* Plain ranges.                                                        */
/* ------------------------------------------------------------------ */

bool gpu_ranges_read(const Gpu_Range *ranges, uint32_t count, uint64_t offset, void *out,
                     uint64_t bytes) {
  uint8_t *to = out;
  bool complete = true;
  for (uint32_t i = 0; i < count && bytes > 0; i++) {
    const Gpu_Range *range = &ranges[i];
    if (offset >= range->size) {
      offset -= range->size;
      continue;
    }
    const uint64_t left = range->size - offset;
    const uint64_t size = left < bytes ? left : bytes;
    uint8_t *host = NULL;
    /* The whole range, so that the sum below cannot wrap around. */
    if (vmm_layout_physical_to_host(range->guest_pa, range->size, &host).code == RESULT_OK) {
      memcpy(to, host + offset, size);
    } else {
      memset(to, 0, size);
      complete = false;
    }
    to += size;
    bytes -= size;
    offset = 0;
  }
  if (bytes > 0) memset(to, 0, bytes);
  return complete && bytes == 0;
}

bool gpu_ranges_overlap(const Gpu_Range *a, uint32_t a_count, const Gpu_Range *b,
                        uint32_t b_count) {
  for (uint32_t i = 0; i < a_count; i++) {
    for (uint32_t j = 0; j < b_count; j++) {
      /* As distances: an end could wrap around. */
      const bool overlap = a[i].guest_pa <= b[j].guest_pa
                               ? b[j].guest_pa - a[i].guest_pa < a[i].size && b[j].size > 0
                               : a[i].guest_pa - b[j].guest_pa < b[j].size && a[i].size > 0;
      if (overlap) return true;
    }
  }
  return false;
}
