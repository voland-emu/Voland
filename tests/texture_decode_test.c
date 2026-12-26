/**
 * core/gpu/texture/decode.h: headers and samplers as deko3d writes them and as
 * nobody should, where mip levels lie, and the hash.
 */
#define CHECK_NAME "texture_decode_test"
#include "check.h"

#include <string.h>

#include "gpu/texture/decode.h"

#define VA 0x1234567800ull
#define UNORM 02222u
#define SNORM 01111u
#define FLOAT 07777u
#define RGBA 05432u /* octal digits: red's source is the lowest */
/* texture_hash of what test_hash makes. */
#define HASH_NOTHING 0xA513AAEE6C48A62Bull
#define HASH_ALL 0x1522E49F64B25D2Bull
#define HASH_33 0x7FC0AC4DB43E24A3ull

typedef struct Words {
  uint32_t w[TEXTURE_DESCRIPTOR_WORDS];
} Words;

/* Block-linear, two-dimensional, one level, RGBA8. */
static Words header(uint32_t width, uint32_t height, uint32_t block_height, uint32_t levels) {
  return (Words){{0x08 | UNORM << 7 | RGBA << 19, (uint32_t)VA, (uint32_t)(VA >> 32) | 3u << 21,
                  block_height << 3 | (levels - 1) << 28, (width - 1) | 1u << 23,
                  (height - 1) | 1u << 31, 0, (levels - 1) << 4}};
}

static Words with(Words words, uint32_t word, uint32_t clear, uint32_t set) {
  words.w[word] = (words.w[word] & ~clear) | set;
  return words;
}

static Words with_format(Words words, uint32_t number, uint32_t types) {
  return with(words, 0, 0x7FFFF, number | types << 7);
}

static Texture_Info decode(Words words) {
  Texture_Info info;
  uint32_t failed;
  const Error error = texture_decode_header(words.w, &info, &failed);
  if (!error_is_ok(error)) fprintf(stderr, "%s: 0x%x\n", error.message, failed);
  CHECK_OK(error);
  return info;
}

static void test_header(void) {
  Words words = header(300, 200, 4, 5);
  words = with(words, 6, 0, (uint32_t)(-384 & 0x1FFF) << 6 | 7u << 27);
  words = with(words, 7, 0xFF, 1 | 3u << 4);
  const Texture_Info info = decode(words);
  Texture_Info expected;
  memset(&expected, 0, sizeof expected);
  expected.gpu_va = VA;
  expected.width = 300;
  expected.height = 200;
  expected.first_level = 1;
  expected.level_count = 3;
  expected.block_height_log2 = 4;
  expected.lod_bias = -384;
  expected.format = TEXTURE_FORMAT_RGBA8_UNORM;
  for (uint8_t i = 0; i < 4; i++) expected.swizzle[i] = i;
  CHECK(memcmp(&info, &expected, sizeof info) == 0); /* whole: it is a key */

  Texture_Info largest = decode(header(8192, 1, 0, 14));
  CHECK(largest.width == 8192 && largest.height == 1 && largest.level_count == 14);
  largest = decode(with(header(1, 8192, 5, 1), 6, 0, 0xFFFu << 6));
  CHECK(largest.height == 8192 && largest.block_height_log2 == 5 && largest.lod_bias == 0xFFF);
  CHECK(decode(with(header(4, 4, 0, 1), 4, 0xFu << 23, 7u << 23)).level_count == 1);
  /* The low bits of an address are not its own. */
  CHECK(decode(with(header(4, 4, 0, 1), 1, 0, 0x1FF)).gpu_va == VA);
  CHECK(decode(with(header(4, 4, 0, 1), 2, 0xFFFF, 0xFFFF)).gpu_va == 0xFFFF34567800ull);

  /* Pitch: bits 5 on, in units of 32 bytes. */
  Words pitch = with(with(header(100, 50, 0, 1), 2, 7u << 21, 2u << 21), 3, UINT32_MAX, 416 / 32);
  pitch = with(pitch, 1, 0, 0x60);
  const Texture_Info linear = decode(pitch);
  CHECK(linear.pitch == 416 && linear.gpu_va == VA + 0x60 && linear.level_count == 1 &&
        linear.block_height_log2 == 0);
  CHECK(decode(with(pitch, 3, UINT32_MAX, 0xFFFF)).pitch == 0xFFFFu * 32);

  /* Components. */
  const Texture_Info mixed = decode(with(header(4, 4, 0, 1), 0, 07777u << 19, 02705u << 19));
  CHECK(mixed.swizzle[0] == TEXTURE_SWIZZLE_ALPHA && mixed.swizzle[1] == TEXTURE_SWIZZLE_ZERO &&
        mixed.swizzle[2] == TEXTURE_SWIZZLE_ONE && mixed.swizzle[3] == TEXTURE_SWIZZLE_RED);
}

static const struct {
  uint32_t number, types;
  Texture_Format format;
  uint32_t block_size, block_bytes;
  bool has_srgb;
} k_formats[] = {
    {0x1D, UNORM, TEXTURE_FORMAT_R8_UNORM, 1, 1, false},
    {0x1D, SNORM, TEXTURE_FORMAT_R8_SNORM, 1, 1, false},
    {0x18, UNORM, TEXTURE_FORMAT_RG8_UNORM, 1, 2, false},
    {0x18, SNORM, TEXTURE_FORMAT_RG8_SNORM, 1, 2, false},
    {0x08, UNORM, TEXTURE_FORMAT_RGBA8_UNORM, 1, 4, true},
    {0x08, SNORM, TEXTURE_FORMAT_RGBA8_SNORM, 1, 4, false},
    {0x09, UNORM, TEXTURE_FORMAT_RGB10A2_UNORM, 1, 4, false},
    {0x21, FLOAT, TEXTURE_FORMAT_RG11B10_FLOAT, 1, 4, false},
    {0x20, FLOAT, TEXTURE_FORMAT_RGB9E5_FLOAT, 1, 4, false},
    {0x1B, FLOAT, TEXTURE_FORMAT_R16_FLOAT, 1, 2, false},
    {0x0C, FLOAT, TEXTURE_FORMAT_RG16_FLOAT, 1, 4, false},
    {0x03, FLOAT, TEXTURE_FORMAT_RGBA16_FLOAT, 1, 8, false},
    {0x24, UNORM, TEXTURE_FORMAT_BC1_UNORM, 4, 8, true},
    {0x25, UNORM, TEXTURE_FORMAT_BC2_UNORM, 4, 16, true},
    {0x26, UNORM, TEXTURE_FORMAT_BC3_UNORM, 4, 16, true},
    {0x27, UNORM, TEXTURE_FORMAT_BC4_UNORM, 4, 8, false},
    {0x27, SNORM, TEXTURE_FORMAT_BC4_SNORM, 4, 8, false},
    {0x28, UNORM, TEXTURE_FORMAT_BC5_UNORM, 4, 16, false},
    {0x28, SNORM, TEXTURE_FORMAT_BC5_SNORM, 4, 16, false},
    {0x10, FLOAT, TEXTURE_FORMAT_BC6H_FLOAT, 4, 16, false},
    {0x11, FLOAT, TEXTURE_FORMAT_BC6H_UFLOAT, 4, 16, false},
    {0x17, UNORM, TEXTURE_FORMAT_BC7_UNORM, 4, 16, true},
};
#define FORMATS (sizeof k_formats / sizeof k_formats[0])

static void test_formats(void) {
  Texture_Info info;
  uint32_t failed;
  CHECK(FORMATS == TEXTURE_FORMAT_COUNT - 1);
  for (size_t i = 0; i < FORMATS; i++) {
    const Words words = with_format(header(64, 64, 0, 1), k_formats[i].number, k_formats[i].types);
    info = decode(words);
    CHECK(info.format == k_formats[i].format && !info.is_srgb);
    CHECK(texture_format_block_size(k_formats[i].format) == k_formats[i].block_size);
    CHECK(texture_format_block_bytes(k_formats[i].format) == k_formats[i].block_bytes);
    const Error error = texture_decode_header(with(words, 4, 0, 1u << 22).w, &info, &failed);
    CHECK(error.code == (k_formats[i].has_srgb ? RESULT_OK : RESULT_NOT_IMPLEMENTED));
    CHECK(!k_formats[i].has_srgb || info.is_srgb == 1);
  }
  CHECK(texture_format_block_size(TEXTURE_FORMAT_NONE) == 0 &&
        texture_format_block_bytes(TEXTURE_FORMAT_NONE) == 0 &&
        texture_format_block_bytes(TEXTURE_FORMAT_COUNT) == 0);
  /* Every number with every type: only those in the table. */
  uint32_t accepted = 0;
  for (uint32_t number = 0; number < 128; number++) {
    for (uint32_t type = 0; type < 8; type++) {
      const Words words = with_format(header(64, 64, 0, 1), number, type * 01111u);
      const Error error = texture_decode_header(words.w, &info, &failed);
      CHECK(error.code == RESULT_OK || error.code == RESULT_NOT_IMPLEMENTED);
      accepted += error_is_ok(error);
    }
  }
  CHECK(accepted == FORMATS);
}

static void refuses(Words words, Result code) {
  Texture_Info info;
  uint32_t failed;
  const Error error = texture_decode_header(words.w, &info, &failed);
  if (error.code != code) {
    fprintf(stderr, "header %x %x %x %x %x %x %x %x: %d\n", words.w[0], words.w[1], words.w[2],
            words.w[3], words.w[4], words.w[5], words.w[6], words.w[7], (int)error.code);
  }
  CHECK(error.code == code && error.message != NULL);
}

static void test_refused_headers(void) {
  const Words good = header(64, 32, 2, 3);
  (void)decode(good);
  for (uint32_t kind = 0; kind < 16; kind++) {
    if (kind != 1 && kind != 7) {
      refuses(with(good, 4, 0xFu << 23, kind << 23), RESULT_NOT_IMPLEMENTED);
    }
  }
  refuses(with(good, 4, 0xFu << 23, 7u << 23), RESULT_NOT_IMPLEMENTED); /* one level, and three */
  for (uint32_t version = 0; version < 8; version++) {
    if (version != 2 && version != 3) {
      refuses(with(good, 2, 7u << 21, version << 21), RESULT_NOT_IMPLEMENTED);
    }
  }
  refuses(with(good, 2, 0, 1u << 16), RESULT_NOT_IMPLEMENTED); /* layers */
  refuses(with(good, 2, 0, 1u << 29), RESULT_NOT_IMPLEMENTED);
  refuses(with(good, 4, 0, 1u << 16), RESULT_NOT_IMPLEMENTED);
  refuses(with(good, 3, 0, 1u << 0), RESULT_NOT_IMPLEMENTED); /* blocks */
  refuses(with(good, 3, 0, 1u << 6), RESULT_NOT_IMPLEMENTED);
  refuses(with(good, 3, 0, 1u << 10), RESULT_NOT_IMPLEMENTED);
  refuses(with(good, 3, 0, 1u << 13), RESULT_NOT_IMPLEMENTED);
  refuses(with(good, 3, 7u << 3, 6u << 3), RESULT_NOT_IMPLEMENTED);
  refuses(with(good, 5, 0, 1u << 30), RESULT_NOT_IMPLEMENTED);        /* sparse */
  refuses(with(good, 5, 1u << 31, 0), RESULT_NOT_IMPLEMENTED);        /* in pixels */
  refuses(with(good, 7, 0, 1u << 8), RESULT_NOT_IMPLEMENTED);         /* samples */
  refuses(with(good, 7, 0, 1u << 12), RESULT_NOT_IMPLEMENTED);        /* minimum level */
  refuses(with(good, 4, 0xFFFF, 8192), RESULT_NOT_IMPLEMENTED);       /* 8193 wide */
  refuses(with(good, 5, 0xFFFF, 0xFFFF), RESULT_NOT_IMPLEMENTED);
  refuses(with(good, 0, 0, 1u << 31), RESULT_NOT_IMPLEMENTED);        /* packed otherwise */
  refuses(with(good, 0, 07777u << 19, 05431u << 19), RESULT_NOT_IMPLEMENTED);
  refuses(with(good, 0, 07777u << 19, 06432u << 19), RESULT_NOT_IMPLEMENTED); /* integer one */
  refuses(with_format(good, 0x08, 02221), RESULT_NOT_IMPLEMENTED);    /* mixed types */
  refuses(with_format(good, 0x08, 04444), RESULT_NOT_IMPLEMENTED);    /* integers */
  refuses(with(good, 7, 0xFF, 2 | 1u << 4), RESULT_INVALID_ARGUMENT); /* levels */
  refuses(with(good, 7, 0xFF, 3u << 4), RESULT_INVALID_ARGUMENT);
  refuses(header(64, 32, 2, 8), RESULT_INVALID_ARGUMENT);
  const Words pitch = with(with(header(100, 50, 0, 1), 2, 7u << 21, 2u << 21), 3, UINT32_MAX, 13);
  (void)decode(pitch);
  refuses(with(pitch, 3, UINT32_MAX, 12), RESULT_INVALID_ARGUMENT);
  refuses(with(pitch, 3, UINT32_MAX, 0), RESULT_INVALID_ARGUMENT);
  refuses(with(pitch, 7, 0xFF, 1u << 4), RESULT_INVALID_ARGUMENT);

  Texture_Info info;
  Texture_Sampler sampler;
  uint32_t failed;
  CHECK_CODE(texture_decode_header(NULL, &info, &failed), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(texture_decode_header(good.w, NULL, &failed), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(texture_decode_header(good.w, &info, NULL), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(texture_decode_sampler(NULL, &sampler, &failed), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(texture_decode_header(with_format(good, 0x7E, UNORM).w, &info, &failed),
             RESULT_NOT_IMPLEMENTED);
  CHECK(failed == 0x7E);
}

/* The sizes were worked out by hand from the rule, and again by a script that
 * shares nothing with decode.c. */
typedef struct Chain {
  uint32_t width, height, block_height, number, types, levels;
  struct {
    uint32_t offset, row_bytes, rows, pitch, block_height;
  } level[TEXTURE_MAX_LEVELS];
  uint32_t end;
} Chain;

static const Chain k_chains[] = {
#include "texture_chains.inc"
};

static void test_levels(void) {
  for (size_t i = 0; i < sizeof k_chains / sizeof k_chains[0]; i++) {
    const Chain *chain = &k_chains[i];
    const Texture_Info info =
        decode(with_format(header(chain->width, chain->height, chain->block_height, chain->levels),
                           chain->number, chain->types));
    uint64_t end = 0;
    for (uint32_t l = 0; l < chain->levels; l++) {
      Texture_Level level;
      texture_level(&info, l, &level);
      if (level.offset != chain->level[l].offset || level.row_bytes != chain->level[l].row_bytes ||
          level.rows != chain->level[l].rows || level.pitch != chain->level[l].pitch ||
          level.block_height_log2 != chain->level[l].block_height) {
        fprintf(stderr, "chain %zu, level %u: at %llu, %u x %u, pitch %u, block %u\n", i, l,
                (unsigned long long)level.offset, level.row_bytes, level.rows, level.pitch,
                level.block_height_log2);
        CHECK(false);
      }
      CHECK(level.offset == end && level.offset % 512 == 0); /* one behind the other */
      CHECK(level.width == (chain->width >> l ? chain->width >> l : 1) &&
            level.height == (chain->height >> l ? chain->height >> l : 1));
      end = level.offset + level.bytes;
    }
    CHECK(end == chain->end);
  }
  const Words pitch = with(with(header(100, 50, 0, 1), 2, 7u << 21, 2u << 21), 3, UINT32_MAX, 13);
  const Texture_Info info = decode(pitch);
  Texture_Level level;
  texture_level(&info, 0, &level);
  CHECK(level.offset == 0 && level.pitch == 416 && level.row_bytes == 400 && level.rows == 50 &&
        level.bytes == 416 * 50 && level.block_height_log2 == 0);
}

static Words sampler(void) {
  return (Words){{1u << 13, 1 | 1u << 4 | 1u << 6, 0xFFFu << 12, 0, 0, 0, 0, 0}};
}

static void test_samplers(void) {
  Texture_Sampler s;
  uint32_t failed;
  CHECK_OK(texture_decode_sampler(sampler().w, &s, &failed));
  Texture_Sampler expected;
  memset(&expected, 0, sizeof expected);
  expected.max_anisotropy = 1;
  expected.converts_srgb = 1;
  expected.lod_maximum = 0xFFF;
  CHECK(memcmp(&s, &expected, sizeof s) == 0);
  for (uint32_t i = 0; i < 64; i++) {
    const uint32_t u = i & 7, v = i >> 3;
    const Error error = texture_decode_sampler(with(sampler(), 0, 077, u | v << 3 | 7u << 6).w, &s,
                                               &failed); /* what `p` says does not matter */
    CHECK(error.code == (u < 3 && v < 3 ? RESULT_OK : RESULT_NOT_IMPLEMENTED));
    if (error_is_ok(error)) CHECK(s.wrap_u == u && s.wrap_v == v);
    else CHECK(failed == (u < 3 ? v : u));
  }
  for (uint32_t i = 0; i < 64; i++) {
    const uint32_t magnify = i & 3, minify = i >> 2 & 3, levels = i >> 4;
    const Words words = with(sampler(), 1, 0xFF, magnify | minify << 4 | levels << 6);
    const bool good = (magnify == 1 || magnify == 2) && (minify == 1 || minify == 2) && levels != 0;
    CHECK_CODE(texture_decode_sampler(words.w, &s, &failed), good ? RESULT_OK : RESULT_NOT_IMPLEMENTED);
    CHECK(!good || (s.magnify_linear == magnify - 1 && s.minify_linear == minify - 1 &&
                    s.has_levels == (levels > 1) && s.levels_linear == (levels == 3)));
  }
  static const uint8_t k_anisotropy[] = {1, 2, 4, 6, 8, 10, 12, 16};
  for (uint32_t i = 0; i < 8; i++) {
    CHECK_OK(texture_decode_sampler(with(sampler(), 0, 0, i << 20).w, &s, &failed));
    CHECK(s.max_anisotropy == k_anisotropy[i]);
  }
  for (uint32_t i = 1; i < 4; i++) { /* minimum, maximum */
    CHECK_CODE(texture_decode_sampler(with(sampler(), 1, 0, i << 10).w, &s, &failed),
               RESULT_NOT_IMPLEMENTED);
  }
  CHECK_OK(texture_decode_sampler(with(sampler(), 0, 1u << 13, 1u << 9 | 3u << 10).w, &s, &failed));
  CHECK(!s.converts_srgb); /* a comparison is not looked at */
  CHECK_OK(texture_decode_sampler(with(sampler(), 1, 0, 0x1FFFu << 12).w, &s, &failed));
  CHECK(s.lod_bias == -1);
  CHECK_OK(texture_decode_sampler(with(sampler(), 1, 0, 0x0FFFu << 12).w, &s, &failed));
  CHECK(s.lod_bias == 4095);
  CHECK_OK(texture_decode_sampler(with(sampler(), 2, 0xFFFFFF, 0x120 | 0x380u << 12).w, &s, &failed));
  CHECK(s.lod_minimum == 0x120 && s.lod_maximum == 0x380);
  CHECK_OK(texture_decode_sampler(with(sampler(), 2, 0xFFFFFF, 0x380 | 0x120u << 12).w, &s, &failed));
  CHECK(s.lod_minimum == 0x380 && s.lod_maximum == 0x380);
}

static uint64_t next(uint64_t *state) {
  *state ^= *state << 13;
  *state ^= *state >> 7;
  return *state ^= *state << 17;
}

/* Any words: refused, or something that keeps its promises. */
static void test_noise(void) {
  uint64_t state = 0x9E3779B97F4A7C15ull;
  uint32_t accepted = 0;
  for (uint32_t i = 0; i < 200000; i++) {
    Words words = header(1 + (uint32_t)(next(&state) % 8192), 1 + (uint32_t)(next(&state) % 8192),
                         (uint32_t)(next(&state) % 6), 1);
    words = with_format(words, k_formats[next(&state) % FORMATS].number, UNORM);
    words = with(words, 3, 0, (uint32_t)(next(&state) % 16) << 28);
    words = with(words, 7, 0, (uint32_t)(next(&state) & 0xFF));
    for (uint32_t k = (uint32_t)(next(&state) % 3); k > 0; k--) {
      words.w[next(&state) % 8] ^= 1u << next(&state) % 32;
    }
    if (i % 10 == 0) {
      for (uint32_t k = 0; k < 8; k++) words.w[k] = (uint32_t)next(&state);
    }
    Texture_Info info;
    Texture_Sampler any;
    uint32_t failed;
    (void)texture_decode_sampler(words.w, &any, &failed);
    if (!error_is_ok(texture_decode_header(words.w, &info, &failed))) continue;
    accepted++;
    CHECK(info.width >= 1 && info.width <= TEXTURE_MAX_SIZE && info.height >= 1 &&
          info.height <= TEXTURE_MAX_SIZE && info.level_count >= 1 &&
          info.first_level + info.level_count <= TEXTURE_MAX_LEVELS);
    uint64_t end = 0;
    for (uint32_t l = 0; l < info.first_level + info.level_count; l++) {
      Texture_Level level;
      texture_level(&info, l, &level);
      CHECK(level.offset == end && level.bytes >= (uint64_t)level.row_bytes * level.rows &&
            level.pitch >= level.row_bytes && level.block_height_log2 <= info.block_height_log2);
      end += level.bytes;
    }
  }
  if (accepted < 5000) fprintf(stderr, "%u accepted\n", accepted);
  CHECK(accepted >= 5000);
}

static void test_hash(void) {
  static uint8_t bytes[200];
  for (uint32_t i = 0; i < sizeof bytes; i++) bytes[i] = (uint8_t)(i * 7 + 1);
  /* The same on every host: worked out by a script. */
  CHECK(texture_hash(0, bytes, 0) == HASH_NOTHING);
  CHECK(texture_hash(0, bytes, 200) == HASH_ALL);
  CHECK(texture_hash(5, bytes, 33) == HASH_33);
  /* Any byte, any size, and the seed count. */
  for (uint32_t size = 0; size <= sizeof bytes; size++) {
    const uint64_t hash = texture_hash(1, bytes, size);
    CHECK(texture_hash(2, bytes, size) != hash);
    for (uint32_t i = 0; i < size; i++) {
      for (uint32_t bit = 0; bit < 8; bit += 7) {
        bytes[i] ^= (uint8_t)(1u << bit);
        CHECK(texture_hash(1, bytes, size) != hash);
        bytes[i] ^= (uint8_t)(1u << bit);
      }
    }
  }
  static const uint8_t k_zeros[96];
  for (uint32_t size = 1; size <= sizeof k_zeros; size++) {
    CHECK(texture_hash(0, k_zeros, size) != texture_hash(0, k_zeros, size - 1));
  }
  /* The bytes need not be aligned. */
  static uint8_t moved[208];
  memcpy(moved + 3, bytes, sizeof bytes);
  CHECK(texture_hash(0, moved + 3, sizeof bytes) == HASH_ALL);
}

int main(void) {
  test_header();
  test_formats();
  test_refused_headers();
  test_levels();
  test_samplers();
  test_noise();
  test_hash();
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
