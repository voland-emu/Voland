/**
 * A frame's canonical image and its hash, for golden tests
 * (docs/DESIGN.md §3, §17).
 *
 * The canonical image is a binary PPM: the ASCII header
 * "P6\n<width> <height>\n255\n", then R, G, B for each pixel, top row
 * first. Alpha is left out because the framebuffer ignores it
 * (gpu/framebuffer.h). The hash is the SHA-256 of exactly those bytes, so
 * for a dumped frame `shasum -a 256 frame.ppm` prints the golden value, and
 * two frames of different sizes never share one.
 *
 * SHA-256 (FIPS 180-4) is written here: it is a checksum of our own output
 * and involves no game data.
 */
#ifndef VOLAND_CLI_FRAME_IMAGE_H
#define VOLAND_CLI_FRAME_IMAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "common/result.h"

#define FRAME_HASH_BYTES 32u
#define FRAME_HASH_HEX_BYTES (2u * FRAME_HASH_BYTES + 1u) /* with the terminator */
#define FRAME_IMAGE_BYTES_PER_PIXEL 4u                    /* input: R, G, B, A */

typedef struct Frame_Hash {
  uint8_t bytes[FRAME_HASH_BYTES];
} Frame_Hash;

/* Tightly packed RGBA8 rows, top row first. Borrowed. */
typedef struct Frame_Image {
  uint32_t width;
  uint32_t height;
  const uint8_t *pixels; /* width * height * FRAME_IMAGE_BYTES_PER_PIXEL */
} Frame_Image;

/* SHA-256 of a byte string. */
Frame_Hash frame_hash_bytes(const void *data, size_t size);

/* The same for a string that comes in pieces: begin, any number of adds, one
 * end. */
#define FRAME_HASH_STATE_WORDS 8u
#define FRAME_HASH_BLOCK_BYTES 64u
typedef struct Frame_Hasher {
  uint32_t state[FRAME_HASH_STATE_WORDS];
  uint8_t block[FRAME_HASH_BLOCK_BYTES];
  uint32_t used;   /* bytes of `block` filled */
  uint64_t length; /* bytes so far */
} Frame_Hasher;
void frame_hasher_begin(Frame_Hasher *hasher);
void frame_hasher_add(Frame_Hasher *hasher, const void *data, size_t size);
Frame_Hash frame_hasher_end(Frame_Hasher *hasher);

/* The hash of the canonical image, without building it in memory. A zero
 * size or NULL pixels is a caller bug (asserted). */
Frame_Hash frame_image_hash(const Frame_Image *image);

/* Writes the canonical image, replacing the file. RESULT_IO_ERROR if it
 * cannot be written in full. */
Error frame_image_write_ppm(const Frame_Image *image, const char *path);

bool frame_hash_equal(const Frame_Hash *a, const Frame_Hash *b);
/* Lower-case hex, terminated. */
void frame_hash_format(const Frame_Hash *hash, char out[FRAME_HASH_HEX_BYTES]);
/* Exactly 64 hex digits in either case, nothing else. */
bool frame_hash_parse(const char *text, Frame_Hash *out);

#endif /* VOLAND_CLI_FRAME_IMAGE_H */
