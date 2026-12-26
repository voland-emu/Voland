#include "gpu/texture/decode.h"

#include <string.h>

/* The texture header, by word and bit (clb197tex.h). */
#define FORMAT_BITS 7u /* word 0 */
#define TYPE_BIT 7u    /* 3 bits for each of red to alpha */
#define SWIZZLE_BIT 19u
#define COMPONENT_BITS 3u
#define ALL_TYPES_MASK 0xFFFu
#define ALL_TYPES(type) ((type)*01111u)
#define PACK_BIT 31u /* the components of the format rearranged */
#define ADDRESS_HIGH_BITS 16u /* word 2 */
#define LAYER_BASE_MIDDLE_BIT 16u
#define LAYER_BASE_MIDDLE_BITS 5u
#define VERSION_BIT 21u
#define VERSION_BITS 3u
#define VERSION_PITCH 2u
#define VERSION_BLOCK_LINEAR 3u
#define LAYER_BASE_HIGH_BIT 29u
#define LAYER_BASE_HIGH_BITS 3u
#define BLOCK_WIDTH_BIT 0u /* word 3; all as powers of two, in GOBs */
#define BLOCK_HEIGHT_BIT 3u
#define BLOCK_DEPTH_BIT 6u
#define BLOCK_BITS 3u
#define TILE_WIDTH_BIT 10u /* sparse images only */
#define GOB_3D_BIT 13u
#define PITCH_BITS 16u /* word 3 of a pitch header */
#define PITCH_SHIFT 5u
#define LEVELS_BIT 28u /* the last one's number */
#define LEVEL_BITS 4u
#define SIZE_BITS 16u /* words 4 and 5; less one */
#define LAYER_BASE_LOW_BIT 16u
#define LAYER_BASE_LOW_BITS 3u
#define SRGB_BIT 22u
#define KIND_BIT 23u
#define KIND_BITS 4u
#define KIND_2D 1u
#define KIND_2D_ONE_LEVEL 7u
#define SPARSE_BIT 30u
#define NORMALIZED_BIT 31u
#define HEADER_BIAS_BIT 6u /* word 6 */
#define BIAS_BITS 13u
#define VIEW_FIRST_BIT 0u /* word 7 */
#define VIEW_LAST_BIT 4u
#define SAMPLES_BIT 8u
#define SAMPLES_BITS 4u
#define MINIMUM_LOD_BIT 12u
#define LOD_BITS 12u

#define ADDRESS_ALIGNMENT_BLOCK_LINEAR 512u
#define ADDRESS_ALIGNMENT_PITCH 32u

/* The header's component types and swizzles. */
#define TYPE_SNORM 1u
#define TYPE_UNORM 2u
#define TYPE_FLOAT 7u
#define SOURCE_ZERO 0u
#define SOURCE_RED 2u
#define SOURCE_ALPHA 5u
#define SOURCE_ONE_FLOAT 7u

/* The sampler. */
#define WRAP_U_BIT 0u /* word 0 */
#define WRAP_V_BIT 3u
#define WRAP_BITS 3u
#define SRGB_CONVERSION_BIT 13u
#define ANISOTROPY_BIT 20u
#define ANISOTROPY_BITS 3u
#define MAGNIFY_BIT 0u /* word 1 */
#define MINIFY_BIT 4u
#define LEVEL_FILTER_BIT 6u
#define FILTER_BITS 2u
#define FILTER_NEAREST 1u
#define FILTER_LINEAR 2u
#define LEVEL_FILTER_NONE 1u
#define LEVEL_FILTER_NEAREST 2u
#define LEVEL_FILTER_LINEAR 3u
#define REDUCTION_BIT 10u
#define REDUCTION_BITS 2u
#define SAMPLER_BIAS_BIT 12u
#define LOD_MINIMUM_BIT 0u /* word 2 */
#define LOD_MAXIMUM_BIT 12u

#define GOB_BYTES 512u
#define GOB_WIDTH 64u
#define GOB_ROWS 8u
#define MAX_BLOCK_HEIGHT_LOG2 5u

static uint32_t field(uint32_t word, uint32_t bit, uint32_t bits) {
  return word >> bit & ((1u << bits) - 1u);
}

static int32_t signed_field(uint32_t word, uint32_t bit, uint32_t bits) {
  const uint32_t value = field(word, bit, bits);
  const uint32_t sign = 1u << (bits - 1u);
  return (int32_t)(value ^ sign) - (int32_t)sign;
}

typedef struct Format_Row {
  uint8_t format; /* Texture_Format */
  uint8_t number, type; /* the header's */
  uint8_t has_srgb;
  uint8_t block_size, block_bytes;
} Format_Row;

static const Format_Row k_formats[] = {
    {TEXTURE_FORMAT_R8_UNORM, 0x1D, TYPE_UNORM, 0, 1, 1},
    {TEXTURE_FORMAT_R8_SNORM, 0x1D, TYPE_SNORM, 0, 1, 1},
    {TEXTURE_FORMAT_RG8_UNORM, 0x18, TYPE_UNORM, 0, 1, 2},
    {TEXTURE_FORMAT_RG8_SNORM, 0x18, TYPE_SNORM, 0, 1, 2},
    {TEXTURE_FORMAT_RGBA8_UNORM, 0x08, TYPE_UNORM, 1, 1, 4},
    {TEXTURE_FORMAT_RGBA8_SNORM, 0x08, TYPE_SNORM, 0, 1, 4},
    {TEXTURE_FORMAT_RGB10A2_UNORM, 0x09, TYPE_UNORM, 0, 1, 4},
    {TEXTURE_FORMAT_RG11B10_FLOAT, 0x21, TYPE_FLOAT, 0, 1, 4},
    {TEXTURE_FORMAT_RGB9E5_FLOAT, 0x20, TYPE_FLOAT, 0, 1, 4},
    {TEXTURE_FORMAT_R16_FLOAT, 0x1B, TYPE_FLOAT, 0, 1, 2},
    {TEXTURE_FORMAT_RG16_FLOAT, 0x0C, TYPE_FLOAT, 0, 1, 4},
    {TEXTURE_FORMAT_RGBA16_FLOAT, 0x03, TYPE_FLOAT, 0, 1, 8},
    {TEXTURE_FORMAT_BC1_UNORM, 0x24, TYPE_UNORM, 1, 4, 8},
    {TEXTURE_FORMAT_BC2_UNORM, 0x25, TYPE_UNORM, 1, 4, 16},
    {TEXTURE_FORMAT_BC3_UNORM, 0x26, TYPE_UNORM, 1, 4, 16},
    {TEXTURE_FORMAT_BC4_UNORM, 0x27, TYPE_UNORM, 0, 4, 8},
    {TEXTURE_FORMAT_BC4_SNORM, 0x27, TYPE_SNORM, 0, 4, 8},
    {TEXTURE_FORMAT_BC5_UNORM, 0x28, TYPE_UNORM, 0, 4, 16},
    {TEXTURE_FORMAT_BC5_SNORM, 0x28, TYPE_SNORM, 0, 4, 16},
    {TEXTURE_FORMAT_BC6H_FLOAT, 0x10, TYPE_FLOAT, 0, 4, 16},
    {TEXTURE_FORMAT_BC6H_UFLOAT, 0x11, TYPE_FLOAT, 0, 4, 16},
    {TEXTURE_FORMAT_BC7_UNORM, 0x17, TYPE_UNORM, 1, 4, 16},
};
#define FORMAT_ROWS (sizeof k_formats / sizeof k_formats[0])
_Static_assert(FORMAT_ROWS == TEXTURE_FORMAT_COUNT - 1, "one row per format, in order");

static const Format_Row *row_of(Texture_Format format) {
  return format > TEXTURE_FORMAT_NONE && format < TEXTURE_FORMAT_COUNT ? &k_formats[format - 1]
                                                                       : NULL;
}

uint32_t texture_format_block_size(Texture_Format format) {
  const Format_Row *row = row_of(format);
  return row ? row->block_size : 0;
}

uint32_t texture_format_block_bytes(Texture_Format format) {
  const Format_Row *row = row_of(format);
  return row ? row->block_bytes : 0;
}

static uint32_t divide_up(uint32_t value, uint32_t by) { return (value + by - 1u) / by; }

static uint32_t level_count_of(uint32_t width, uint32_t height) {
  uint32_t count = 1;
  for (uint32_t size = width > height ? width : height; size > 1; size >>= 1) count++;
  return count;
}

static Error not_yet(uint32_t *failed, uint32_t value, const char *what) {
  *failed = value;
  return ERR(RESULT_NOT_IMPLEMENTED, what);
}

static Error invalid(uint32_t *failed, uint32_t value, const char *what) {
  *failed = value;
  return ERR(RESULT_INVALID_ARGUMENT, what);
}

static Error decode_format(uint32_t word, bool is_srgb, Texture_Info *out,
                           uint32_t *failed) {
  const uint32_t number = field(word, 0, FORMAT_BITS);
  const uint32_t types = word >> TYPE_BIT & ALL_TYPES_MASK;
  if (field(word, PACK_BIT, 1)) {
    return not_yet(failed, word, "texture format with rearranged components");
  }
  bool known = false;
  for (size_t i = 0; i < FORMAT_ROWS; i++) {
    const Format_Row *row = &k_formats[i];
    if (row->number != number) continue;
    known = true;
    if (types != ALL_TYPES(row->type)) continue;
    if (is_srgb && !row->has_srgb) return not_yet(failed, number, "sRGB texture format");
    out->format = row->format;
    out->is_srgb = is_srgb;
    break;
  }
  if (!known) return not_yet(failed, number, "texture format");
  if (out->format == TEXTURE_FORMAT_NONE) {
    return not_yet(failed, types, "component types of a texture");
  }
  for (uint32_t i = 0; i < 4; i++) {
    const uint32_t source = field(word, SWIZZLE_BIT + i * COMPONENT_BITS, COMPONENT_BITS);
    if (source >= SOURCE_RED && source <= SOURCE_ALPHA) {
      out->swizzle[i] = (uint8_t)(TEXTURE_SWIZZLE_RED + (source - SOURCE_RED));
    } else if (source == SOURCE_ZERO || source == SOURCE_ONE_FLOAT) {
      out->swizzle[i] = source == SOURCE_ZERO ? TEXTURE_SWIZZLE_ZERO : TEXTURE_SWIZZLE_ONE;
    } else {
      return not_yet(failed, source, "component order of a texture");
    }
  }
  return OK;
}

static Error decode_layout(const uint32_t *words, Texture_Info *out, uint32_t *failed) {
  const uint32_t version = field(words[2], VERSION_BIT, VERSION_BITS);
  const uint64_t address = (uint64_t)field(words[2], 0, ADDRESS_HIGH_BITS) << 32 | words[1];
  if (version == VERSION_PITCH) {
    out->gpu_va = address & ~(uint64_t)(ADDRESS_ALIGNMENT_PITCH - 1u);
    out->pitch = field(words[3], 0, PITCH_BITS) << PITCH_SHIFT;
    const uint32_t row_bytes =
        divide_up(out->width, texture_format_block_size((Texture_Format)out->format)) *
        texture_format_block_bytes((Texture_Format)out->format);
    if (out->pitch < row_bytes) {
      return invalid(failed, out->pitch, "pitch of a texture too small");
    }
    return OK;
  }
  if (version != VERSION_BLOCK_LINEAR) return not_yet(failed, version, "kind of texture header");
  out->gpu_va = address & ~(uint64_t)(ADDRESS_ALIGNMENT_BLOCK_LINEAR - 1u);
  out->block_height_log2 = field(words[3], BLOCK_HEIGHT_BIT, BLOCK_BITS);
  if (field(words[3], BLOCK_WIDTH_BIT, BLOCK_BITS) ||
      field(words[3], BLOCK_DEPTH_BIT, BLOCK_BITS) ||
      field(words[3], TILE_WIDTH_BIT, BLOCK_BITS) ||
      field(words[3], GOB_3D_BIT, 1) ||
      out->block_height_log2 > MAX_BLOCK_HEIGHT_LOG2) {
    return not_yet(failed, words[3], "block size of a texture");
  }
  return OK;
}

static Error decode_header(const uint32_t *words, Texture_Info *out, uint32_t *failed) {
  const uint32_t kind = field(words[4], KIND_BIT, KIND_BITS);
  if (kind != KIND_2D && kind != KIND_2D_ONE_LEVEL) return not_yet(failed, kind, "kind of texture");
  if (field(words[2], LAYER_BASE_MIDDLE_BIT, LAYER_BASE_MIDDLE_BITS) ||
      field(words[2], LAYER_BASE_HIGH_BIT, LAYER_BASE_HIGH_BITS) ||
      field(words[4], LAYER_BASE_LOW_BIT, LAYER_BASE_LOW_BITS)) {
    return not_yet(failed, words[2], "layer of a texture");
  }
  if (field(words[5], SPARSE_BIT, 1)) return not_yet(failed, words[5], "sparse texture");
  if (!field(words[5], NORMALIZED_BIT, 1)) {
    return not_yet(failed, words[5], "texture coordinates in pixels");
  }
  if (field(words[7], SAMPLES_BIT, SAMPLES_BITS)) {
    return not_yet(failed, words[7], "multisampled texture");
  }
  if (field(words[7], MINIMUM_LOD_BIT, LOD_BITS)) {
    return not_yet(failed, words[7], "minimum level of a texture");
  }
  out->width = field(words[4], 0, SIZE_BITS) + 1u;
  out->height = field(words[5], 0, SIZE_BITS) + 1u;
  if (out->width > TEXTURE_MAX_SIZE || out->height > TEXTURE_MAX_SIZE) {
    return not_yet(failed, out->width > out->height ? out->width : out->height,
                   "size of a texture");
  }
  Error error = decode_format(words[0], field(words[4], SRGB_BIT, 1) != 0, out, failed);
  if (error_is_ok(error)) error = decode_layout(words, out, failed);
  if (!error_is_ok(error)) return error;

  /* In a pitch header, this is where nothing is. */
  const uint32_t stored = out->pitch != 0 ? 0 : field(words[3], LEVELS_BIT, LEVEL_BITS);
  const uint32_t first = field(words[7], VIEW_FIRST_BIT, LEVEL_BITS);
  const uint32_t last = field(words[7], VIEW_LAST_BIT, LEVEL_BITS);
  if (first > last || last > stored || stored >= level_count_of(out->width, out->height)) {
    return invalid(failed, words[7], "levels of a texture");
  }
  if (kind == KIND_2D_ONE_LEVEL && last > 0) {
    return not_yet(failed, words[7], "levels of a one-level texture");
  }
  out->first_level = first;
  out->level_count = last - first + 1u;
  out->lod_bias = signed_field(words[6], HEADER_BIAS_BIT, BIAS_BITS);
  return OK;
}

Error texture_decode_header(const uint32_t words[TEXTURE_DESCRIPTOR_WORDS], Texture_Info *out,
                            uint32_t *failed) {
  if (!words || !out || !failed) {
    return ERR(RESULT_INVALID_ARGUMENT, "texture_decode_header: NULL argument");
  }
  memset(out, 0, sizeof *out);
  *failed = 0;
  return decode_header(words, out, failed);
}

static Error decode_wrap(uint32_t value, uint8_t *out, uint32_t *failed) {
  _Static_assert(TEXTURE_WRAP_REPEAT == 0 && TEXTURE_WRAP_MIRRORED_REPEAT == 1 &&
                     TEXTURE_WRAP_CLAMP_TO_EDGE == 2,
                 "the sampler's numbers");
  if (value > TEXTURE_WRAP_CLAMP_TO_EDGE) return not_yet(failed, value, "way to wrap a texture");
  *out = (uint8_t)value;
  return OK;
}

static Error decode_sampler(const uint32_t *words, Texture_Sampler *out, uint32_t *failed) {
  static const uint8_t k_anisotropy[1u << ANISOTROPY_BITS] = {1, 2, 4, 6, 8, 10, 12, 16};
  Error error = decode_wrap(field(words[0], WRAP_U_BIT, WRAP_BITS), &out->wrap_u, failed);
  if (error_is_ok(error)) {
    error = decode_wrap(field(words[0], WRAP_V_BIT, WRAP_BITS), &out->wrap_v, failed);
  }
  if (!error_is_ok(error)) return error;
  const uint32_t magnify = field(words[1], MAGNIFY_BIT, FILTER_BITS);
  const uint32_t minify = field(words[1], MINIFY_BIT, FILTER_BITS);
  const uint32_t levels = field(words[1], LEVEL_FILTER_BIT, FILTER_BITS);
  if ((magnify != FILTER_NEAREST && magnify != FILTER_LINEAR) ||
      (minify != FILTER_NEAREST && minify != FILTER_LINEAR) || levels < LEVEL_FILTER_NONE ||
      field(words[1], REDUCTION_BIT, REDUCTION_BITS) != 0) {
    return not_yet(failed, words[1], "texture filter");
  }
  out->magnify_linear = magnify == FILTER_LINEAR;
  out->minify_linear = minify == FILTER_LINEAR;
  out->has_levels = levels != LEVEL_FILTER_NONE;
  out->levels_linear = levels == LEVEL_FILTER_LINEAR;
  out->max_anisotropy = k_anisotropy[field(words[0], ANISOTROPY_BIT, ANISOTROPY_BITS)];
  out->converts_srgb = field(words[0], SRGB_CONVERSION_BIT, 1) != 0;
  out->lod_minimum = (uint16_t)field(words[2], LOD_MINIMUM_BIT, LOD_BITS);
  out->lod_maximum = (uint16_t)field(words[2], LOD_MAXIMUM_BIT, LOD_BITS);
  if (out->lod_maximum < out->lod_minimum) out->lod_maximum = out->lod_minimum;
  out->lod_bias = signed_field(words[1], SAMPLER_BIAS_BIT, BIAS_BITS);
  return OK;
}

Error texture_decode_sampler(const uint32_t words[TEXTURE_DESCRIPTOR_WORDS], Texture_Sampler *out,
                             uint32_t *failed) {
  if (!words || !out || !failed) {
    return ERR(RESULT_INVALID_ARGUMENT, "texture_decode_sampler: NULL argument");
  }
  memset(out, 0, sizeof *out);
  *failed = 0;
  return decode_sampler(words, out, failed);
}

static uint32_t level_size(uint32_t size, uint32_t level) {
  return size >> level > 0 ? size >> level : 1u;
}

/* A level, but for its offset. */
static void measure_level(const Texture_Info *info, uint32_t level, Texture_Level *out) {
  const uint32_t block = texture_format_block_size((Texture_Format)info->format);
  out->width = level_size(info->width, level);
  out->height = level_size(info->height, level);
  out->row_bytes = divide_up(out->width, block) *
                   texture_format_block_bytes((Texture_Format)info->format);
  out->rows = divide_up(out->height, block);
  if (info->pitch != 0) {
    out->pitch = info->pitch;
    out->bytes = (uint64_t)info->pitch * out->rows;
    return;
  }
  out->pitch = divide_up(out->row_bytes, GOB_WIDTH) * GOB_WIDTH;
  out->block_height_log2 = info->block_height_log2;
  while (out->block_height_log2 > 0 && out->rows <= GOB_ROWS << (out->block_height_log2 - 1u)) {
    out->block_height_log2--;
  }
  out->bytes = (uint64_t)(out->pitch / GOB_WIDTH) *
               divide_up(out->rows, GOB_ROWS << out->block_height_log2) *
               (GOB_BYTES << out->block_height_log2);
}

void texture_level(const Texture_Info *info, uint32_t level, Texture_Level *out) {
  uint64_t offset = 0;
  for (uint32_t i = 0; i < level; i++) {
    Texture_Level before = {0};
    measure_level(info, i, &before);
    offset += before.bytes;
  }
  memset(out, 0, sizeof *out);
  measure_level(info, level, out);
  out->offset = offset;
}

/* Every step is one to one in the word it takes in and in the state before
 * it, so a single changed word always shows. Four lanes, because each waits
 * for its own multiplication only. */
#define HASH_LANES 4u
#define HASH_MULTIPLIER 0x9E3779B97F4A7C15ull /* odd: 2^64 over the golden ratio */
#define HASH_ROTATE 29u

static uint64_t hash_step(uint64_t state, uint64_t word) {
  const uint64_t product = (state ^ word) * HASH_MULTIPLIER;
  return product << HASH_ROTATE | product >> (64u - HASH_ROTATE);
}

uint64_t texture_hash(uint64_t seed, const uint8_t *bytes, uint64_t size) {
  uint64_t lanes[HASH_LANES];
  for (uint32_t i = 0; i < HASH_LANES; i++) lanes[i] = hash_step(seed, i + 1u);
  uint64_t done = 0;
  for (; size - done >= sizeof lanes; done += sizeof lanes) {
    uint64_t words[HASH_LANES]; /* every host is little-endian */
    memcpy(words, bytes + done, sizeof words);
    for (uint32_t i = 0; i < HASH_LANES; i++) lanes[i] = hash_step(lanes[i], words[i]);
  }
  if (done < size) {
    uint64_t words[HASH_LANES] = {0};
    memcpy(words, bytes + done, (size_t)(size - done));
    for (uint32_t i = 0; i < HASH_LANES; i++) lanes[i] = hash_step(lanes[i], words[i]);
  }
  uint64_t hash = hash_step(seed, size);
  for (uint32_t i = 0; i < HASH_LANES; i++) hash = hash_step(hash, lanes[i]);
  return hash ^ hash >> 32;
}
