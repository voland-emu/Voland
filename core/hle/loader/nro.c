/**
 * NRO reader. See nro.h for the layout.
 */
#include "hle/loader/nro.h"

#include "common/log.h"

#include <string.h>

/* Header field offsets (bytes from the start of the file). */
#define NRO_OFFSET_MOD0 ((uint64_t)0x04)
#define NRO_OFFSET_VERSION ((uint64_t)0x14)
#define NRO_OFFSET_SIZE ((uint64_t)0x18)
#define NRO_OFFSET_FLAGS ((uint64_t)0x1C)
#define NRO_OFFSET_TEXT_SEGMENT ((uint64_t)0x20)
#define NRO_OFFSET_RODATA_SEGMENT ((uint64_t)0x28)
#define NRO_OFFSET_DATA_SEGMENT ((uint64_t)0x30)
#define NRO_OFFSET_BSS_SIZE ((uint64_t)0x38)
#define NRO_OFFSET_MODULE_ID ((uint64_t)0x40)

/* Segment header: memory offset, size - 4 bytes each. */
#define NRO_SEGMENT_HEADER_OFFSET_SIZE ((uint64_t)0x4)

/* What nro_open reads of the asset section; nro_open_romfs reads the rest. */
#define NRO_ASSET_MAGIC_BYTES ((uint64_t)4)
#define NRO_ASSET_OFFSET_VERSION ((uint64_t)0x04)
#define NRO_ASSET_OFFSET_ROMFS ((uint64_t)0x28)
#define NRO_ASSET_VERSION ((uint32_t)0)

static const uint64_t k_segment_header_offsets[NRO_SEGMENT_COUNT] = {
    NRO_OFFSET_TEXT_SEGMENT, NRO_OFFSET_RODATA_SEGMENT, NRO_OFFSET_DATA_SEGMENT};

static uint64_t align_up(uint64_t value, uint64_t alignment) {
  return (value + alignment - 1) & ~(alignment - 1);
}

bool nro_probe(const Byte_Source *source) {
  if (!source || source->size < NRO_MAGIC_OFFSET + sizeof(uint32_t)) return false;
  uint8_t magic[sizeof(uint32_t)];
  if (!error_is_ok(byte_source_read(source, NRO_MAGIC_OFFSET, magic, sizeof(magic)))) return false;
  return byte_source_le32(magic) == NRO_MAGIC;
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
  const uint32_t version = byte_source_le32(header + NRO_OFFSET_VERSION);
  if (version != NRO_VERSION) {
    return ERR(RESULT_INVALID_ARGUMENT, "nro: unsupported version");
  }
  const uint32_t image_file_size = byte_source_le32(header + NRO_OFFSET_SIZE);
  if (image_file_size < NRO_HEADER_SIZE || image_file_size > source->size) {
    return ERR(RESULT_INVALID_ARGUMENT, "nro: image size outside source");
  }

  for (uint32_t i = 0; i < NRO_SEGMENT_COUNT; i++) {
    const uint8_t *raw = header + k_segment_header_offsets[i];
    NRO_Segment *segment = &out->segments[i];
    segment->memory_offset = byte_source_le32(raw);
    segment->size = byte_source_le32(raw + NRO_SEGMENT_HEADER_OFFSET_SIZE);

    if (segment->size > NRO_MAX_SEGMENT_BYTES) {
      return ERR(RESULT_INVALID_ARGUMENT, "nro: segment size over cap");
    }
    if (segment->memory_offset % NRO_SEGMENT_ALIGNMENT != 0) {
      return ERR(RESULT_INVALID_ARGUMENT, "nro: segment memory offset not page-aligned");
    }
    /* The file offset is the memory offset, so one bound serves both. */
    if (segment->memory_offset > image_file_size ||
        segment->size > image_file_size - segment->memory_offset) {
      return ERR(RESULT_INVALID_ARGUMENT, "nro: segment range outside image");
    }
  }

  const NRO_Segment *text = &out->segments[NRO_SEGMENT_TEXT];
  if (text->memory_offset != 0 || text->size < NRO_HEADER_SIZE) {
    return ERR(RESULT_INVALID_ARGUMENT, "nro: .text must start at 0 and cover the header");
  }
  for (uint32_t i = 1; i < NRO_SEGMENT_COUNT; i++) {
    const NRO_Segment *previous = &out->segments[i - 1];
    const NRO_Segment *current = &out->segments[i];
    const uint64_t previous_end = (uint64_t)previous->memory_offset + previous->size;
    if (current->memory_offset < previous_end) {
      return ERR(RESULT_INVALID_ARGUMENT, "nro: segments overlap or are out of order in memory");
    }
  }

  out->bss_size = byte_source_le32(header + NRO_OFFSET_BSS_SIZE);
  if (out->bss_size > NRO_MAX_SEGMENT_BYTES) {
    return ERR(RESULT_INVALID_ARGUMENT, "nro: bss size over cap");
  }

  out->version = version;
  out->flags = byte_source_le32(header + NRO_OFFSET_FLAGS);
  out->image_file_size = image_file_size;
  out->mod0_offset = byte_source_le32(header + NRO_OFFSET_MOD0);
  const NRO_Segment *data = &out->segments[NRO_SEGMENT_DATA];
  out->image_size = align_up((uint64_t)data->memory_offset + data->size + out->bss_size,
                             NRO_SEGMENT_ALIGNMENT);
  memcpy(out->module_id, header + NRO_OFFSET_MODULE_ID, NRO_MODULE_ID_SIZE);

  /* The asset section, if any, starts right where the image ends. */
  if (source->size - image_file_size >= NRO_ASSET_MAGIC_BYTES) {
    uint8_t magic[NRO_ASSET_MAGIC_BYTES];
    err = byte_source_read(source, image_file_size, magic, sizeof(magic));
    if (!error_is_ok(err)) return err;
    if (byte_source_le32(magic) == NRO_ASSET_MAGIC) {
      out->has_assets = true;
      out->asset_offset = image_file_size;
    }
  }

  out->source = source;
  log_debug("nro: opened, image %llu bytes, assets %s", (unsigned long long)out->image_size,
            out->has_assets ? "yes" : "no");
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
  return byte_source_read(nro->source, segment->memory_offset, out, segment->size);
}

Error nro_open_romfs(const NRO *nro, Byte_Source_Slice *out) {
  if (!nro || !nro->source || !out) {
    return ERR(RESULT_INVALID_ARGUMENT, "nro_open_romfs: NULL argument");
  }
  if (!nro->has_assets) return ERR(RESULT_NOT_FOUND, "nro: no asset section");
  /* nro_open found the magic there, so the offset is inside the source. */
  const uint64_t available = nro->source->size - nro->asset_offset;
  if (available < NRO_ASSET_HEADER_SIZE) {
    return ERR(RESULT_INVALID_ARGUMENT, "nro: asset section shorter than its header");
  }
  uint8_t header[NRO_ASSET_HEADER_SIZE];
  const Error err = byte_source_read(nro->source, nro->asset_offset, header, sizeof(header));
  if (!error_is_ok(err)) return err;
  if (byte_source_le32(header + NRO_ASSET_OFFSET_VERSION) != NRO_ASSET_VERSION) {
    return ERR(RESULT_INVALID_ARGUMENT, "nro: unsupported asset section version");
  }
  const uint64_t offset = byte_source_le64(header + NRO_ASSET_OFFSET_ROMFS);
  const uint64_t size = byte_source_le64(header + NRO_ASSET_OFFSET_ROMFS + sizeof(uint64_t));
  if (size == 0) return ERR(RESULT_NOT_FOUND, "nro: no RomFS in the asset section");
  if (offset > available || size > available - offset) {
    return ERR(RESULT_INVALID_ARGUMENT, "nro: RomFS range outside source");
  }
  return byte_source_slice(nro->source, nro->asset_offset + offset, size, out);
}

Error nro_module_id_hex(const NRO *nro, char *out) {
  if (!nro || !out) {
    return ERR(RESULT_INVALID_ARGUMENT, "nro_module_id_hex: NULL argument");
  }
  static const char k_digits[] = "0123456789abcdef";
  for (uint32_t i = 0; i < NRO_MODULE_ID_SIZE; i++) {
    out[i * 2] = k_digits[nro->module_id[i] >> 4];
    out[i * 2 + 1] = k_digits[nro->module_id[i] & 0xF];
  }
  out[NRO_MODULE_ID_SIZE * 2] = '\0';
  return OK;
}
