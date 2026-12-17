/**
 * NRO reader. See nro.h for the layout and the validation rules.
 */
#include "hle/loader/nro.h"

#include "common/log.h"

#include <string.h>

/* Header field offsets (bytes from the start of the file). */
#define NRO_OFFSET_MOD0 ((uint64_t)0x04)
#define NRO_OFFSET_VERSION ((uint64_t)0x14)
#define NRO_OFFSET_SIZE ((uint64_t)0x18)
#define NRO_OFFSET_FLAGS ((uint64_t)0x1C)
#define NRO_OFFSET_SEGMENTS ((uint64_t)0x20)
#define NRO_OFFSET_BSS_SIZE ((uint64_t)0x38)
#define NRO_OFFSET_MODULE_ID ((uint64_t)0x40)

/* Segment header: memory (= file) offset, size - 4 bytes each. */
#define NRO_SEGMENT_HEADER_BYTES ((uint64_t)0x8)
#define NRO_SEGMENT_HEADER_OFFSET_SIZE ((uint64_t)0x4)

/* Asset header fields, from the start of the asset header. */
#define NRO_ASSETS_OFFSET_VERSION ((uint64_t)0x04)
#define NRO_ASSETS_OFFSET_ICON ((uint64_t)0x08)
#define NRO_ASSETS_OFFSET_NACP ((uint64_t)0x18)
#define NRO_ASSETS_OFFSET_ROMFS ((uint64_t)0x28)
#define NRO_ASSET_RANGE_OFFSET_SIZE ((uint64_t)0x8)

#define NRO_MAGIC_BYTES ((uint64_t)4)

static uint64_t align_up(uint64_t value, uint64_t alignment) {
  return (value + alignment - 1) & ~(alignment - 1);
}

bool nro_is_nro(const Byte_Source *source) {
  if (!source) return false;
  uint8_t magic[NRO_MAGIC_BYTES]; /* a short source fails the read */
  if (!error_is_ok(byte_source_read(source, NRO_MAGIC_OFFSET, magic, NRO_MAGIC_BYTES))) return false;
  return byte_source_le32(magic) == NRO_MAGIC;
}

/* An asset range {offset from the asset header, size} must lie inside the
 * source; stored as an absolute range. */
static bool read_asset_range(const uint8_t *header, uint64_t at, uint64_t assets_base,
                             uint64_t source_size, NRO_Asset_Range *out) {
  const uint64_t offset = byte_source_le64(header + at);
  const uint64_t size = byte_source_le64(header + at + NRO_ASSET_RANGE_OFFSET_SIZE);
  const uint64_t room = source_size - assets_base;
  if (offset > room || size > room - offset) return false;
  out->offset = assets_base + offset;
  out->size = size;
  return true;
}

static Error open_assets(const Byte_Source *source, uint64_t assets_base, NRO_Assets *out) {
  memset(out, 0, sizeof(*out));
  if (source->size - assets_base < NRO_ASSETS_HEADER_SIZE) return OK; /* nothing follows */
  uint8_t header[NRO_ASSETS_HEADER_SIZE];
  Error err = byte_source_read(source, assets_base, header, NRO_ASSETS_HEADER_SIZE);
  if (!error_is_ok(err)) return err;
  if (byte_source_le32(header) != NRO_ASSETS_MAGIC) return OK; /* trailing bytes, not assets */
  if (byte_source_le32(header + NRO_ASSETS_OFFSET_VERSION) != NRO_ASSETS_VERSION) {
    return ERR(RESULT_INVALID_ARGUMENT, "nro: unsupported asset header version");
  }
  if (!read_asset_range(header, NRO_ASSETS_OFFSET_ICON, assets_base, source->size, &out->icon) ||
      !read_asset_range(header, NRO_ASSETS_OFFSET_NACP, assets_base, source->size, &out->nacp) ||
      !read_asset_range(header, NRO_ASSETS_OFFSET_ROMFS, assets_base, source->size, &out->romfs)) {
    return ERR(RESULT_INVALID_ARGUMENT, "nro: asset range outside source");
  }
  out->present = true;
  return OK;
}

Error nro_open(const Byte_Source *source, NRO *out) {
  if (!source || !out) {
    return ERR(RESULT_INVALID_ARGUMENT, "nro_open: NULL argument");
  }
  memset(out, 0, sizeof(*out));

  if (source->size < NRO_HEADER_SIZE) {
    return ERR(RESULT_INVALID_ARGUMENT, "nro: source shorter than header");
  }
  uint8_t header[NRO_HEADER_SIZE];
  Error err = byte_source_read(source, 0, header, NRO_HEADER_SIZE);
  if (!error_is_ok(err)) return err;

  if (byte_source_le32(header + NRO_MAGIC_OFFSET) != NRO_MAGIC) {
    return ERR(RESULT_INVALID_ARGUMENT, "nro: NRO0 magic missing");
  }
  if (byte_source_le32(header + NRO_OFFSET_VERSION) != NRO_VERSION) {
    return ERR(RESULT_INVALID_ARGUMENT, "nro: unsupported version");
  }
  const uint32_t size = byte_source_le32(header + NRO_OFFSET_SIZE);
  if (size < NRO_HEADER_SIZE || size > source->size) {
    return ERR(RESULT_INVALID_ARGUMENT, "nro: size field outside the source");
  }

  for (uint32_t i = 0; i < NRO_SEGMENT_COUNT; i++) {
    const uint8_t *raw = header + NRO_OFFSET_SEGMENTS + i * NRO_SEGMENT_HEADER_BYTES;
    NRO_Segment *segment = &out->segments[i];
    segment->offset = byte_source_le32(raw);
    segment->size = byte_source_le32(raw + NRO_SEGMENT_HEADER_OFFSET_SIZE);
    if (segment->offset % NRO_SEGMENT_ALIGNMENT != 0) {
      return ERR(RESULT_INVALID_ARGUMENT, "nro: segment offset not page-aligned");
    }
    if (segment->offset > size || segment->size > size - segment->offset) {
      return ERR(RESULT_INVALID_ARGUMENT, "nro: segment outside the image");
    }
  }
  const NRO_Segment *text = &out->segments[NRO_SEGMENT_TEXT];
  if (text->offset != 0 || text->size == 0) {
    return ERR(RESULT_INVALID_ARGUMENT, "nro: .text must start the image and be non-empty");
  }
  for (uint32_t i = 1; i < NRO_SEGMENT_COUNT; i++) {
    const NRO_Segment *previous = &out->segments[i - 1];
    if (out->segments[i].offset < (uint64_t)previous->offset + previous->size) {
      return ERR(RESULT_INVALID_ARGUMENT, "nro: segments overlap or are out of order");
    }
  }

  out->bss_size = byte_source_le32(header + NRO_OFFSET_BSS_SIZE);
  const NRO_Segment *data = &out->segments[NRO_SEGMENT_DATA];
  out->image_size =
      align_up((uint64_t)data->offset + data->size + out->bss_size, NRO_SEGMENT_ALIGNMENT);
  if (out->image_size > NRO_MAX_IMAGE_BYTES) {
    return ERR(RESULT_INVALID_ARGUMENT, "nro: image over size cap");
  }

  err = open_assets(source, size, &out->assets);
  if (!error_is_ok(err)) return err;

  out->size = size;
  out->flags = byte_source_le32(header + NRO_OFFSET_FLAGS);
  out->mod0_offset = byte_source_le32(header + NRO_OFFSET_MOD0);
  memcpy(out->module_id, header + NRO_OFFSET_MODULE_ID, NRO_MODULE_ID_SIZE);
  out->source = source;
  log_debug("nro: opened, image %llu bytes, assets %s", (unsigned long long)out->image_size,
            out->assets.present ? "present" : "absent");
  return OK;
}

Error nro_read_segment(const NRO *nro, NRO_Segment_Kind kind, uint8_t *out, uint64_t out_size) {
  if (!nro || !nro->source || !out) {
    return ERR(RESULT_INVALID_ARGUMENT, "nro_read_segment: NULL argument");
  }
  if ((uint32_t)kind >= NRO_SEGMENT_COUNT) {
    return ERR(RESULT_INVALID_ARGUMENT, "nro_read_segment: segment kind out of range");
  }
  const NRO_Segment *segment = &nro->segments[kind];
  if (out_size < segment->size) {
    return ERR(RESULT_INVALID_ARGUMENT, "nro_read_segment: output smaller than segment");
  }
  return byte_source_read(nro->source, segment->offset, out, segment->size);
}
