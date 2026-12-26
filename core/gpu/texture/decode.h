/**
 * What the Tegra X1's texture units are told about a texture: its header, its
 * sampler, and where each mip level lies in memory. See docs/DESIGN.md section
 * 13 ("Textures").
 *
 * A program names a texture by a 32-bit handle: the index of a header in one
 * pool and of a sampler in another. Both are 32 bytes in guest memory.
 *
 * Pure: words in, structs out. No guest memory, no graphics API, and any words
 * are safe input. Whoever consumes draw records finds the words, reads the
 * levels with surface.h, and makes the host's texture.
 *
 * So far: two-dimensional textures of one layer and one sample, with mip
 * levels, in the formats of Texture_Format. Anything else is
 * RESULT_NOT_IMPLEMENTED and the draw is skipped. The error's message says
 * what it was, and `failed_value` its number.
 *
 * Fields are from NVIDIA's open-gpu-doc (clb197tex.h, MIT); format numbers and
 * the layout of mip levels were read from deko3d.
 */
#ifndef SWITCH_GPU_TEXTURE_DECODE_H
#define SWITCH_GPU_TEXTURE_DECODE_H

#include <stdbool.h>
#include <stdint.h>

#include "common/result.h"

#define TEXTURE_HEADER_BYTES 32u
#define TEXTURE_SAMPLER_BYTES 32u
#define TEXTURE_DESCRIPTOR_WORDS 8u
#define TEXTURE_MAX_LEVELS 14u /* down from 8192 pixels, the most WebGPU promises */
#define TEXTURE_MAX_SIZE 8192u

/* A handle's fields. */
#define TEXTURE_HANDLE_HEADER_MASK 0xFFFFFu
#define TEXTURE_HANDLE_SAMPLER_SHIFT 20u

/* Named by the components in memory, the first one in the lowest bits. Each
 * is a format WebGPU has too, so no texel is converted. */
typedef enum Texture_Format {
  TEXTURE_FORMAT_NONE = 0,
  TEXTURE_FORMAT_R8_UNORM,
  TEXTURE_FORMAT_R8_SNORM,
  TEXTURE_FORMAT_RG8_UNORM,
  TEXTURE_FORMAT_RG8_SNORM,
  TEXTURE_FORMAT_RGBA8_UNORM,
  TEXTURE_FORMAT_RGBA8_SNORM,
  TEXTURE_FORMAT_RGB10A2_UNORM,
  TEXTURE_FORMAT_RG11B10_FLOAT,
  TEXTURE_FORMAT_RGB9E5_FLOAT,
  TEXTURE_FORMAT_R16_FLOAT,
  TEXTURE_FORMAT_RG16_FLOAT,
  TEXTURE_FORMAT_RGBA16_FLOAT,
  /* Blocks of 4x4 pixels. The host may lack these. */
  TEXTURE_FORMAT_BC1_UNORM,
  TEXTURE_FORMAT_BC2_UNORM,
  TEXTURE_FORMAT_BC3_UNORM,
  TEXTURE_FORMAT_BC4_UNORM,
  TEXTURE_FORMAT_BC4_SNORM,
  TEXTURE_FORMAT_BC5_UNORM,
  TEXTURE_FORMAT_BC5_SNORM,
  TEXTURE_FORMAT_BC6H_FLOAT,
  TEXTURE_FORMAT_BC6H_UFLOAT,
  TEXTURE_FORMAT_BC7_UNORM,
  TEXTURE_FORMAT_COUNT,
} Texture_Format;

/* Pixels on each side of a block, 1 or 4, and the bytes it takes. 0 for NONE. */
uint32_t texture_format_block_size(Texture_Format format);
uint32_t texture_format_block_bytes(Texture_Format format);

/* What the shader gets as one component. */
typedef enum Texture_Swizzle {
  TEXTURE_SWIZZLE_RED = 0,
  TEXTURE_SWIZZLE_GREEN,
  TEXTURE_SWIZZLE_BLUE,
  TEXTURE_SWIZZLE_ALPHA,
  TEXTURE_SWIZZLE_ZERO,
  TEXTURE_SWIZZLE_ONE,
} Texture_Swizzle;

/* Zeroed where nothing is said, so two of them can be compared as bytes. */
typedef struct Texture_Info {
  uint64_t gpu_va; /* of level 0 */
  uint32_t width, height; /* of level 0, in pixels */
  uint32_t first_level, level_count; /* what the program can see of the chain */
  uint32_t pitch; /* bytes from row to row; 0: block-linear */
  uint32_t block_height_log2; /* block-linear: of level 0, in GOBs */
  int32_t lod_bias; /* in 1/256 levels */
  uint8_t format; /* Texture_Format */
  uint8_t is_srgb; /* red, green and blue are decoded; RGBA8, BC1 to 3, BC7 */
  uint8_t swizzle[4]; /* Texture_Swizzle, for red to alpha */
  uint8_t reserved[6];
} Texture_Info;

/* RESULT_NOT_IMPLEMENTED for another kind of texture, a format or component
 * types not listed, more than TEXTURE_MAX_SIZE pixels, sparse or multisampled
 * storage, blocks wider or deeper than one GOB, coordinates in pixels, or a
 * minimum level of detail of its own.
 * RESULT_INVALID_ARGUMENT for levels that do not exist, or a pitch too small. */
Error texture_decode_header(const uint32_t words[TEXTURE_DESCRIPTOR_WORDS], Texture_Info *out,
                            uint32_t *failed_value);

typedef enum Texture_Wrap {
  TEXTURE_WRAP_REPEAT = 0,
  TEXTURE_WRAP_MIRRORED_REPEAT,
  TEXTURE_WRAP_CLAMP_TO_EDGE,
} Texture_Wrap;

/* Whole numbers only, for the same reason as above. */
typedef struct Texture_Sampler {
  uint8_t wrap_u, wrap_v; /* Texture_Wrap */
  uint8_t magnify_linear, minify_linear; /* 0: nearest */
  uint8_t has_levels; /* 0: only the first level is used */
  uint8_t levels_linear; /* 0: the nearest level */
  uint8_t max_anisotropy; /* 1 to 16 */
  uint8_t converts_srgb; /* 0: sRGB textures are read as they are stored */
  uint16_t lod_minimum, lod_maximum; /* in 1/256 levels, in order */
  int32_t lod_bias; /* in 1/256 levels; the texture's is added to it */
} Texture_Sampler;

/* RESULT_NOT_IMPLEMENTED for the ways to wrap that WebGPU lacks (borders, "mirror
 * once", OpenGL's old clamp) and for minimum and maximum filters. A depth
 * comparison is not looked at: only instructions that ask for one use it. */
Error texture_decode_sampler(const uint32_t words[TEXTURE_DESCRIPTOR_WORDS], Texture_Sampler *out,
                             uint32_t *failed_value);

/* One level. A row is a row of blocks. */
typedef struct Texture_Level {
  uint64_t offset; /* from gpu_va */
  uint64_t bytes;
  uint32_t width, height; /* pixels, at least 1 */
  uint32_t row_bytes, rows; /* without padding */
  uint32_t pitch;
  uint32_t block_height_log2; /* less than level 0's where the level is low */
} Texture_Level;

/* `level` counts from level 0, whatever the program can see. The blocks of a
 * level, level 0 too, are halved in height for as long as half of one would
 * still hold all its rows. `info` must come from texture_decode_header and the
 * level be below first_level + level_count. */
void texture_level(const Texture_Info *info, uint32_t level, Texture_Level *out);

/* A 64-bit hash to notice that a texture has changed. Not cryptographic. The
 * same on every host. Start with 0, then pass each result on. */
uint64_t texture_hash(uint64_t seed, const uint8_t *bytes, uint64_t size);

_Static_assert(sizeof(Texture_Info) == 48 && sizeof(Texture_Sampler) == 16,
               "no padding: both are compared as bytes");

#endif /* SWITCH_GPU_TEXTURE_DECODE_H */
