#include "frame_image.h"

#include <stdio.h>
#include <string.h>

#include "common/assert.h"

/* FIPS 180-4 sections 4.1.2, 4.2.2, 5.3.3 and 6.2. */
#define SHA_BLOCK_BYTES 64u
#define SHA_STATE_WORDS 8u
#define SHA_ROUNDS 64u
#define SHA_LENGTH_OFFSET 56u /* the message length in bits ends the last block */
#define SHA_PAD_BYTE 0x80u

static const uint32_t k_round[SHA_ROUNDS] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u,
    0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu,
    0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu,
    0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
    0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u,
    0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u,
    0xc67178f2u};

typedef struct Sha {
  uint32_t state[SHA_STATE_WORDS];
  uint8_t block[SHA_BLOCK_BYTES];
  uint32_t used;   /* bytes of `block` filled */
  uint64_t length; /* bytes so far */
} Sha;

static uint32_t rotr(uint32_t x, uint32_t n) { return x >> n | x << (32u - n); }

static uint32_t load_be32(const uint8_t *p) {
  return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | (uint32_t)p[3];
}

static void store_be32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v >> 24);
  p[1] = (uint8_t)(v >> 16);
  p[2] = (uint8_t)(v >> 8);
  p[3] = (uint8_t)v;
}

static void sha_block(uint32_t state[SHA_STATE_WORDS], const uint8_t *block) {
  uint32_t w[SHA_ROUNDS];
  for (uint32_t t = 0; t < 16u; t++) w[t] = load_be32(block + 4u * t);
  for (uint32_t t = 16u; t < SHA_ROUNDS; t++) {
    const uint32_t s0 = rotr(w[t - 15u], 7) ^ rotr(w[t - 15u], 18) ^ w[t - 15u] >> 3;
    const uint32_t s1 = rotr(w[t - 2u], 17) ^ rotr(w[t - 2u], 19) ^ w[t - 2u] >> 10;
    w[t] = s1 + w[t - 7u] + s0 + w[t - 16u];
  }
  uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
  uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
  for (uint32_t t = 0; t < SHA_ROUNDS; t++) {
    const uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
    const uint32_t t1 = h + s1 + ((e & f) ^ (~e & g)) + k_round[t] + w[t];
    const uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
    const uint32_t t2 = s0 + ((a & b) ^ (a & c) ^ (b & c));
    h = g;
    g = f;
    f = e;
    e = d + t1;
    d = c;
    c = b;
    b = a;
    a = t1 + t2;
  }
  state[0] += a;
  state[1] += b;
  state[2] += c;
  state[3] += d;
  state[4] += e;
  state[5] += f;
  state[6] += g;
  state[7] += h;
}

static void sha_begin(Sha *sha) {
  static const uint32_t initial[SHA_STATE_WORDS] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u,
                                                    0xa54ff53au, 0x510e527fu, 0x9b05688cu,
                                                    0x1f83d9abu, 0x5be0cd19u};
  memset(sha, 0, sizeof *sha);
  memcpy(sha->state, initial, sizeof initial);
}

static void sha_update(Sha *sha, const void *data, size_t size) {
  const uint8_t *bytes = data;
  sha->length += size;
  while (size > 0) {
    const size_t space = SHA_BLOCK_BYTES - sha->used;
    const size_t take = size < space ? size : space;
    memcpy(sha->block + sha->used, bytes, take);
    sha->used += (uint32_t)take;
    bytes += take;
    size -= take;
    if (sha->used == SHA_BLOCK_BYTES) {
      sha_block(sha->state, sha->block);
      sha->used = 0;
    }
  }
}

static Frame_Hash sha_end(Sha *sha) {
  const uint64_t bits = sha->length * 8u;
  static const uint8_t padding[SHA_BLOCK_BYTES] = {SHA_PAD_BYTE};
  const uint32_t target = sha->used < SHA_LENGTH_OFFSET ? SHA_LENGTH_OFFSET
                                                        : SHA_BLOCK_BYTES + SHA_LENGTH_OFFSET;
  sha_update(sha, padding, target - sha->used);
  uint8_t length[8];
  store_be32(length, (uint32_t)(bits >> 32));
  store_be32(length + 4, (uint32_t)bits);
  sha_update(sha, length, sizeof length);
  Frame_Hash hash;
  for (uint32_t i = 0; i < SHA_STATE_WORDS; i++) store_be32(hash.bytes + 4u * i, sha->state[i]);
  return hash;
}

Frame_Hash frame_hash_bytes(const void *data, size_t size) {
  Sha sha;
  sha_begin(&sha);
  if (size > 0) sha_update(&sha, data, size);
  return sha_end(&sha);
}

#define PPM_HEADER_BYTES 40u /* "P6\n", two u32, "\n255\n" */
#define PPM_BYTES_PER_PIXEL 3u
#define CHUNK_PIXELS 1024u

typedef bool (*Emit)(void *sink, const void *data, size_t size);

/* The canonical image, piece by piece: one description of the format for
 * both the hash and the file. */
static bool emit_image(const Frame_Image *image, Emit emit, void *sink) {
  char header[PPM_HEADER_BYTES];
  const int length =
      snprintf(header, sizeof header, "P6\n%u %u\n255\n", image->width, image->height);
  if (!emit(sink, header, (size_t)length)) return false;
  uint8_t chunk[CHUNK_PIXELS * PPM_BYTES_PER_PIXEL];
  const uint8_t *pixel = image->pixels;
  uint64_t left = (uint64_t)image->width * image->height;
  while (left > 0) {
    const uint32_t count = left < CHUNK_PIXELS ? (uint32_t)left : CHUNK_PIXELS;
    for (uint32_t i = 0; i < count; i++) {
      memcpy(chunk + i * PPM_BYTES_PER_PIXEL, pixel, PPM_BYTES_PER_PIXEL);
      pixel += FRAME_IMAGE_BYTES_PER_PIXEL;
    }
    if (!emit(sink, chunk, (size_t)count * PPM_BYTES_PER_PIXEL)) return false;
    left -= count;
  }
  return true;
}

static bool emit_to_hash(void *sink, const void *data, size_t size) {
  sha_update(sink, data, size);
  return true;
}

static bool emit_to_file(void *sink, const void *data, size_t size) {
  return fwrite(data, 1, size, sink) == size;
}

static void check_image(const Frame_Image *image) {
  SWITCH_ASSERT_ALWAYS(image && image->pixels && image->width > 0 && image->height > 0,
                       "frame image without pixels");
}

Frame_Hash frame_image_hash(const Frame_Image *image) {
  check_image(image);
  Sha sha;
  sha_begin(&sha);
  (void)emit_image(image, emit_to_hash, &sha);
  return sha_end(&sha);
}

Error frame_image_write_ppm(const Frame_Image *image, const char *path) {
  check_image(image);
  FILE *file = fopen(path, "wb");
  if (!file) return ERR(RESULT_IO_ERROR, "the frame image cannot be created");
  const bool written = emit_image(image, emit_to_file, file);
  const bool closed = fclose(file) == 0;
  if (!written || !closed) return ERR(RESULT_IO_ERROR, "the frame image could not be written in full");
  return OK;
}

bool frame_hash_equal(const Frame_Hash *a, const Frame_Hash *b) {
  return memcmp(a->bytes, b->bytes, sizeof a->bytes) == 0;
}

void frame_hash_format(const Frame_Hash *hash, char out[FRAME_HASH_HEX_BYTES]) {
  static const char digits[] = "0123456789abcdef";
  for (uint32_t i = 0; i < FRAME_HASH_BYTES; i++) {
    out[2u * i] = digits[hash->bytes[i] >> 4];
    out[2u * i + 1u] = digits[hash->bytes[i] & 0xFu];
  }
  out[2u * FRAME_HASH_BYTES] = '\0';
}

static int hex_digit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

bool frame_hash_parse(const char *text, Frame_Hash *out) {
  if (strlen(text) != 2u * FRAME_HASH_BYTES) return false;
  for (uint32_t i = 0; i < FRAME_HASH_BYTES; i++) {
    const int high = hex_digit(text[2u * i]);
    const int low = hex_digit(text[2u * i + 1u]);
    if (high < 0 || low < 0) return false;
    out->bytes[i] = (uint8_t)(high << 4 | low);
  }
  return true;
}
