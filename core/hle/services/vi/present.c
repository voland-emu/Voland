#include "hle/services/vi/present.h"

#include <string.h>

#include "common/layout.h"
#include "common/log.h"
#include "gpu/block_linear.h"
#include "gpu/framebuffer.h"

/* Pixels are fetched in tiles the size of a GOB, whatever the layout. */
#define TILE_BYTES_WIDE BLOCK_LINEAR_GOB_WIDTH_BYTES
#define TILE_ROWS BLOCK_LINEAR_GOB_ROWS
#define OPAQUE 0xFFu

/* The part of a surface to show, in pixels. */
typedef struct Region {
  uint32_t left, top, width, height;
} Region;

typedef struct Source {
  VMM_Context *vmm;
  uint64_t gva;
  uint32_t pitch;
  uint32_t rows;
  uint32_t row_bytes; /* bytes of a row that hold pixels */
  uint32_t bytes_per_pixel;
  uint32_t format;
  uint32_t block_height_log2;
  bool tiled;
} Source;

/* 0: not a format that can be shown. */
static uint32_t bytes_per_pixel(uint32_t format) {
  switch ((Pixel_Format)format) {
    case PIXEL_FORMAT_RGBA8888:
    case PIXEL_FORMAT_RGBX8888:
    case PIXEL_FORMAT_BGRA8888: return 4;
    case PIXEL_FORMAT_RGB565:
    case PIXEL_FORMAT_RGBA4444: return 2;
  }
  return 0;
}

/* A 4-, 5- or 6-bit channel to 8 bits, by repeating its top bits. */
static uint8_t widen(uint32_t value, uint32_t bits) {
  value &= (1u << bits) - 1u;
  return (uint8_t)(value << (8u - bits) | value >> (2u * bits - 8u));
}

static void convert_pixel(uint32_t format, const uint8_t *in, uint8_t *out) {
  const uint32_t packed = (uint32_t)in[0] | (uint32_t)in[1] << 8;
  out[3] = OPAQUE;
  switch ((Pixel_Format)format) {
    case PIXEL_FORMAT_RGBA8888:
    case PIXEL_FORMAT_RGBX8888: memcpy(out, in, 3); return;
    case PIXEL_FORMAT_BGRA8888:
      out[0] = in[2];
      out[1] = in[1];
      out[2] = in[0];
      return;
    case PIXEL_FORMAT_RGB565:
      out[0] = widen(packed >> 11, 5);
      out[1] = widen(packed >> 5, 6);
      out[2] = widen(packed, 5);
      return;
    case PIXEL_FORMAT_RGBA4444:
      out[0] = widen(packed, 4);
      out[1] = widen(packed >> 4, 4);
      out[2] = widen(packed >> 8, 4);
      return;
  }
}

/* The tile whose top left corner is byte column `x`, row `y`. */
static bool read_tile(const Source *source, uint32_t x, uint32_t y,
                      uint8_t tile[TILE_ROWS * TILE_BYTES_WIDE]) {
  if (source->tiled) {
    uint8_t gob[BLOCK_LINEAR_GOB_BYTES];
    const uint64_t offset = block_linear_gob_offset(source->pitch, source->block_height_log2, x, y);
    if (!error_is_ok(vmm_read_block(source->vmm, source->gva + offset, gob, sizeof gob))) {
      return false;
    }
    block_linear_untile_gob(gob, tile);
    return true;
  }
  const uint32_t left = source->row_bytes - x;
  const uint32_t wide = left < TILE_BYTES_WIDE ? left : TILE_BYTES_WIDE;
  for (uint32_t row = 0; row < TILE_ROWS && y + row < source->rows; row++) {
    const uint64_t gva = source->gva + (uint64_t)(y + row) * source->pitch + x;
    if (!error_is_ok(vmm_read_block(source->vmm, gva, tile + row * TILE_BYTES_WIDE, wide))) {
      return false;
    }
  }
  return true;
}

/* Converts the pixels of one tile that lie in `region`. */
static void put_tile(const Source *source, const uint8_t *tile, uint32_t tile_x, uint32_t tile_y,
                     const Region *region, uint32_t transform, uint8_t *out) {
  const uint32_t pixels_wide = TILE_BYTES_WIDE / source->bytes_per_pixel;
  const uint32_t first_x = tile_x / source->bytes_per_pixel;
  for (uint32_t row = 0; row < TILE_ROWS; row++) {
    /* Outside the region these wrap to huge values, or are past its end. */
    uint32_t y = tile_y + row - region->top;
    if (y >= region->height) continue;
    if (transform & BUFFER_TRANSFORM_FLIP_V) y = region->height - 1u - y;
    for (uint32_t column = 0; column < pixels_wide; column++) {
      uint32_t x = first_x + column - region->left;
      if (x >= region->width) continue;
      if (transform & BUFFER_TRANSFORM_FLIP_H) x = region->width - 1u - x;
      convert_pixel(source->format,
                    tile + row * TILE_BYTES_WIDE + column * source->bytes_per_pixel,
                    out + ((size_t)y * region->width + x) * LAYOUT_FRAMEBUFFER_BYTES_PER_PIXEL);
    }
  }
}

static bool copy_region(const Source *source, const Region *region, uint32_t transform,
                        uint8_t *out) {
  const uint32_t left = region->left * source->bytes_per_pixel / TILE_BYTES_WIDE * TILE_BYTES_WIDE;
  const uint32_t right = (region->left + region->width) * source->bytes_per_pixel;
  const uint32_t top = region->top / TILE_ROWS * TILE_ROWS;
  const uint32_t bottom = region->top + region->height;
  uint8_t tile[TILE_ROWS * TILE_BYTES_WIDE] = {0};
  for (uint32_t y = top; y < bottom; y += TILE_ROWS) {
    for (uint32_t x = left; x < right; x += TILE_BYTES_WIDE) {
      if (!read_tile(source, x, y, tile)) return false;
      put_tile(source, tile, x, y, region, transform, out);
    }
  }
  return true;
}

static Region shown_region(const Buffer_Slot *slot) {
  const Buffer_Queue_Rect *crop = &slot->input.crop;
  if (crop->right == 0) { /* buffer_queue_queue refuses every other empty crop */
    return (Region){.width = slot->header.width, .height = slot->header.height};
  }
  return (Region){.left = (uint32_t)crop->left,
                  .top = (uint32_t)crop->top,
                  .width = (uint32_t)(crop->right - crop->left),
                  .height = (uint32_t)(crop->bottom - crop->top)};
}

/* Bytes the surface takes from its first; 0 if its shape makes no sense. */
static uint64_t surface_size(const Source *source) {
  if (source->rows == 0 || source->pitch < source->row_bytes) return 0;
  if (source->tiled) {
    return block_linear_size(source->pitch, source->rows, source->block_height_log2);
  }
  return (uint64_t)source->pitch * (source->rows - 1u) + source->row_bytes;
}

Present_Result present_buffer(VMM_Context *vmm, const Buffer_Slot *slot,
                              const Nvmap_Object *object) {
  const Graphic_Buffer_Plane *plane = &slot->native.planes[0];
  const Region region = shown_region(slot);
  Source source = {.vmm = vmm,
                   .pitch = plane->pitch,
                   .rows = plane->height,
                   .format = slot->header.format,
                   .bytes_per_pixel = bytes_per_pixel(slot->header.format),
                   .block_height_log2 = plane->block_height_log2,
                   .tiled = plane->layout == SURFACE_LAYOUT_BLOCK_LINEAR};
  const bool inside = (uint64_t)region.left + region.width <= plane->width &&
                      (uint64_t)region.top + region.height <= plane->height;
  if (source.bytes_per_pixel == 0 || (!source.tiled && plane->layout != SURFACE_LAYOUT_PITCH) ||
      region.width == 0 || region.height == 0 || !inside ||
      region.width > LAYOUT_FRAMEBUFFER_MAX_WIDTH || region.height > LAYOUT_FRAMEBUFFER_MAX_HEIGHT ||
      plane->width > UINT32_MAX / source.bytes_per_pixel) {
    log_warn("[vi] cannot show a %ux%u frame: format %u, layout %u, plane %ux%u", region.width,
             region.height, slot->header.format, plane->layout, plane->width, plane->height);
    return PRESENT_UNSUPPORTED;
  }
  source.row_bytes = plane->width * source.bytes_per_pixel;
  const uint64_t size = surface_size(&source);
  if (size == 0) {
    log_warn("[vi] cannot show a frame with pitch %u and block height %u", plane->pitch,
             plane->block_height_log2);
    return PRESENT_UNSUPPORTED;
  }
  if (object->address == 0 || size > object->size || plane->offset > object->size - size) {
    log_warn("[vi] a frame lies outside its nvmap object");
    return PRESENT_BAD_MEMORY;
  }
  source.gva = object->address + plane->offset;

  uint8_t *pixels = framebuffer_begin();
  if (!pixels) return PRESENT_BUSY;
  if (slot->input.transform & BUFFER_TRANSFORM_ROTATE_90) {
    log_warn("[vi] a frame asks for a rotation; shown without it");
  }
  if (!copy_region(&source, &region, slot->input.transform, pixels)) {
    log_warn("[vi] a frame's memory at 0x%010llx is not readable", (unsigned long long)source.gva);
    return PRESENT_BAD_MEMORY;
  }
  const Framebuffer_Info info = {.width = region.width,
                                 .height = region.height,
                                 .format = FRAMEBUFFER_FORMAT_RGBA8,
                                 .guest_va = source.gva};
  /* The size and the free slot were checked above: BUSY only without a layout. */
  return error_is_ok(framebuffer_publish(&info)) ? PRESENT_OK : PRESENT_BUSY;
}
