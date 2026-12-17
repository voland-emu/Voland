/*
 * Cryptographic Extension and CRC32 semantics. See crypto_ext.h: one
 * instruction's data operation per function, from the Arm ARM pseudocode,
 * FIPS-197 and FIPS 180-4. Guest CPU semantics, allowed by DESIGN.md
 * section 1.6.
 */
#include "cpu/a64/crypto_ext.h"

#include <string.h>

#define AES_SBOX_SIZE 256u
#define AES_ROWS 4u
#define AES_COLUMNS 4u
#define AES_REDUCTION 0x1Bu   /* x^8 = x^4 + x^3 + x + 1 in GF(2^8) */
#define BYTE_TOP_BIT 0x80u
#define BITS_PER_BYTE 8u
#define WORD_BITS 32u
#define DOUBLEWORD_BITS 64u

/* FIPS-197 figure 7 and figure 14, generated from the definition (the
 * multiplicative inverse in GF(2^8) followed by the affine map); the
 * a64_crypto_test regenerates and compares every entry. */
static const uint8_t AES_SBOX[AES_SBOX_SIZE] = {
    0x63, 0x7C, 0x77, 0x7B, 0xF2, 0x6B, 0x6F, 0xC5, 0x30, 0x01, 0x67, 0x2B, 0xFE, 0xD7, 0xAB, 0x76,
    0xCA, 0x82, 0xC9, 0x7D, 0xFA, 0x59, 0x47, 0xF0, 0xAD, 0xD4, 0xA2, 0xAF, 0x9C, 0xA4, 0x72, 0xC0,
    0xB7, 0xFD, 0x93, 0x26, 0x36, 0x3F, 0xF7, 0xCC, 0x34, 0xA5, 0xE5, 0xF1, 0x71, 0xD8, 0x31, 0x15,
    0x04, 0xC7, 0x23, 0xC3, 0x18, 0x96, 0x05, 0x9A, 0x07, 0x12, 0x80, 0xE2, 0xEB, 0x27, 0xB2, 0x75,
    0x09, 0x83, 0x2C, 0x1A, 0x1B, 0x6E, 0x5A, 0xA0, 0x52, 0x3B, 0xD6, 0xB3, 0x29, 0xE3, 0x2F, 0x84,
    0x53, 0xD1, 0x00, 0xED, 0x20, 0xFC, 0xB1, 0x5B, 0x6A, 0xCB, 0xBE, 0x39, 0x4A, 0x4C, 0x58, 0xCF,
    0xD0, 0xEF, 0xAA, 0xFB, 0x43, 0x4D, 0x33, 0x85, 0x45, 0xF9, 0x02, 0x7F, 0x50, 0x3C, 0x9F, 0xA8,
    0x51, 0xA3, 0x40, 0x8F, 0x92, 0x9D, 0x38, 0xF5, 0xBC, 0xB6, 0xDA, 0x21, 0x10, 0xFF, 0xF3, 0xD2,
    0xCD, 0x0C, 0x13, 0xEC, 0x5F, 0x97, 0x44, 0x17, 0xC4, 0xA7, 0x7E, 0x3D, 0x64, 0x5D, 0x19, 0x73,
    0x60, 0x81, 0x4F, 0xDC, 0x22, 0x2A, 0x90, 0x88, 0x46, 0xEE, 0xB8, 0x14, 0xDE, 0x5E, 0x0B, 0xDB,
    0xE0, 0x32, 0x3A, 0x0A, 0x49, 0x06, 0x24, 0x5C, 0xC2, 0xD3, 0xAC, 0x62, 0x91, 0x95, 0xE4, 0x79,
    0xE7, 0xC8, 0x37, 0x6D, 0x8D, 0xD5, 0x4E, 0xA9, 0x6C, 0x56, 0xF4, 0xEA, 0x65, 0x7A, 0xAE, 0x08,
    0xBA, 0x78, 0x25, 0x2E, 0x1C, 0xA6, 0xB4, 0xC6, 0xE8, 0xDD, 0x74, 0x1F, 0x4B, 0xBD, 0x8B, 0x8A,
    0x70, 0x3E, 0xB5, 0x66, 0x48, 0x03, 0xF6, 0x0E, 0x61, 0x35, 0x57, 0xB9, 0x86, 0xC1, 0x1D, 0x9E,
    0xE1, 0xF8, 0x98, 0x11, 0x69, 0xD9, 0x8E, 0x94, 0x9B, 0x1E, 0x87, 0xE9, 0xCE, 0x55, 0x28, 0xDF,
    0x8C, 0xA1, 0x89, 0x0D, 0xBF, 0xE6, 0x42, 0x68, 0x41, 0x99, 0x2D, 0x0F, 0xB0, 0x54, 0xBB, 0x16,
};
static const uint8_t AES_INV_SBOX[AES_SBOX_SIZE] = {
    0x52, 0x09, 0x6A, 0xD5, 0x30, 0x36, 0xA5, 0x38, 0xBF, 0x40, 0xA3, 0x9E, 0x81, 0xF3, 0xD7, 0xFB,
    0x7C, 0xE3, 0x39, 0x82, 0x9B, 0x2F, 0xFF, 0x87, 0x34, 0x8E, 0x43, 0x44, 0xC4, 0xDE, 0xE9, 0xCB,
    0x54, 0x7B, 0x94, 0x32, 0xA6, 0xC2, 0x23, 0x3D, 0xEE, 0x4C, 0x95, 0x0B, 0x42, 0xFA, 0xC3, 0x4E,
    0x08, 0x2E, 0xA1, 0x66, 0x28, 0xD9, 0x24, 0xB2, 0x76, 0x5B, 0xA2, 0x49, 0x6D, 0x8B, 0xD1, 0x25,
    0x72, 0xF8, 0xF6, 0x64, 0x86, 0x68, 0x98, 0x16, 0xD4, 0xA4, 0x5C, 0xCC, 0x5D, 0x65, 0xB6, 0x92,
    0x6C, 0x70, 0x48, 0x50, 0xFD, 0xED, 0xB9, 0xDA, 0x5E, 0x15, 0x46, 0x57, 0xA7, 0x8D, 0x9D, 0x84,
    0x90, 0xD8, 0xAB, 0x00, 0x8C, 0xBC, 0xD3, 0x0A, 0xF7, 0xE4, 0x58, 0x05, 0xB8, 0xB3, 0x45, 0x06,
    0xD0, 0x2C, 0x1E, 0x8F, 0xCA, 0x3F, 0x0F, 0x02, 0xC1, 0xAF, 0xBD, 0x03, 0x01, 0x13, 0x8A, 0x6B,
    0x3A, 0x91, 0x11, 0x41, 0x4F, 0x67, 0xDC, 0xEA, 0x97, 0xF2, 0xCF, 0xCE, 0xF0, 0xB4, 0xE6, 0x73,
    0x96, 0xAC, 0x74, 0x22, 0xE7, 0xAD, 0x35, 0x85, 0xE2, 0xF9, 0x37, 0xE8, 0x1C, 0x75, 0xDF, 0x6E,
    0x47, 0xF1, 0x1A, 0x71, 0x1D, 0x29, 0xC5, 0x89, 0x6F, 0xB7, 0x62, 0x0E, 0xAA, 0x18, 0xBE, 0x1B,
    0xFC, 0x56, 0x3E, 0x4B, 0xC6, 0xD2, 0x79, 0x20, 0x9A, 0xDB, 0xC0, 0xFE, 0x78, 0xCD, 0x5A, 0xF4,
    0x1F, 0xDD, 0xA8, 0x33, 0x88, 0x07, 0xC7, 0x31, 0xB1, 0x12, 0x10, 0x59, 0x27, 0x80, 0xEC, 0x5F,
    0x60, 0x51, 0x7F, 0xA9, 0x19, 0xB5, 0x4A, 0x0D, 0x2D, 0xE5, 0x7A, 0x9F, 0x93, 0xC9, 0x9C, 0xEF,
    0xA0, 0xE0, 0x3B, 0x4D, 0xAE, 0x2A, 0xF5, 0xB0, 0xC8, 0xEB, 0xBB, 0x3C, 0x83, 0x53, 0x99, 0x61,
    0x17, 0x2B, 0x04, 0x7E, 0xBA, 0x77, 0xD6, 0x26, 0xE1, 0x69, 0x14, 0x63, 0x55, 0x21, 0x0C, 0x7D,
};


uint8_t a64_aes_sbox(uint8_t value) { return AES_SBOX[value]; }
uint8_t a64_aes_inv_sbox(uint8_t value) { return AES_INV_SBOX[value]; }

/* ------------------------------------------------------------------ */
/* AES                                                                 */
/* ------------------------------------------------------------------ */

/* The state is column-major: byte i is row i % 4, column i / 4. */
static inline uint32_t aes_index(uint32_t row, uint32_t column) { return row + AES_ROWS * column; }

static void aes_add_round_key(uint8_t s[A64_CRYPTO_STATE_BYTES], const uint8_t state[A64_CRYPTO_STATE_BYTES],
                              const uint8_t key[A64_CRYPTO_STATE_BYTES]) {
  for (uint32_t i = 0; i < A64_CRYPTO_STATE_BYTES; i++) s[i] = (uint8_t)(state[i] ^ key[i]);
}

/* ShiftRows rotates row r left by r columns; the inverse rotates right. */
static void aes_shift_rows(uint8_t out[A64_CRYPTO_STATE_BYTES], const uint8_t in[A64_CRYPTO_STATE_BYTES],
                           bool inverse) {
  for (uint32_t row = 0; row < AES_ROWS; row++) {
    for (uint32_t column = 0; column < AES_COLUMNS; column++) {
      const uint32_t from = inverse ? (column + AES_COLUMNS - row) % AES_COLUMNS : (column + row) % AES_COLUMNS;
      out[aes_index(row, column)] = in[aes_index(row, from)];
    }
  }
}

static inline uint8_t gf_double(uint8_t x) {
  return (uint8_t)((x << 1) ^ ((x & BYTE_TOP_BIT) ? AES_REDUCTION : 0u));
}

static uint8_t gf_mul(uint8_t x, uint8_t factor) {
  uint8_t result = 0;
  for (; factor != 0; factor >>= 1) {
    if (factor & 1u) result ^= x;
    x = gf_double(x);
  }
  return result;
}

/* MixColumns multiplies each column by {03}x^3 + {01}x^2 + {01}x + {02};
 * InvMixColumns by {0B}x^3 + {0D}x^2 + {09}x + {0E} (FIPS-197 5.1.3, 5.3.3). */
#define AES_MC_0 0x02u
#define AES_MC_1 0x03u
#define AES_MC_2 0x01u
#define AES_MC_3 0x01u
#define AES_IMC_0 0x0Eu
#define AES_IMC_1 0x0Bu
#define AES_IMC_2 0x0Du
#define AES_IMC_3 0x09u

static void aes_mix_columns(uint8_t out[A64_CRYPTO_STATE_BYTES], const uint8_t in[A64_CRYPTO_STATE_BYTES],
                            bool inverse) {
  const uint8_t c[AES_ROWS] = {inverse ? AES_IMC_0 : AES_MC_0, inverse ? AES_IMC_1 : AES_MC_1,
                               inverse ? AES_IMC_2 : AES_MC_2, inverse ? AES_IMC_3 : AES_MC_3};
  uint8_t result[A64_CRYPTO_STATE_BYTES];
  for (uint32_t column = 0; column < AES_COLUMNS; column++) {
    const uint8_t *a = in + aes_index(0, column);
    for (uint32_t row = 0; row < AES_ROWS; row++) {
      result[aes_index(row, column)] =
          (uint8_t)(gf_mul(a[row], c[0]) ^ gf_mul(a[(row + 1u) % AES_ROWS], c[1]) ^
                    gf_mul(a[(row + 2u) % AES_ROWS], c[2]) ^ gf_mul(a[(row + 3u) % AES_ROWS], c[3]));
    }
  }
  memcpy(out, result, A64_CRYPTO_STATE_BYTES);
}

void a64_aese(uint8_t out[A64_CRYPTO_STATE_BYTES], const uint8_t state[A64_CRYPTO_STATE_BYTES],
              const uint8_t key[A64_CRYPTO_STATE_BYTES]) {
  uint8_t x[A64_CRYPTO_STATE_BYTES], shifted[A64_CRYPTO_STATE_BYTES];
  aes_add_round_key(x, state, key);
  aes_shift_rows(shifted, x, false);
  for (uint32_t i = 0; i < A64_CRYPTO_STATE_BYTES; i++) out[i] = AES_SBOX[shifted[i]];
}

void a64_aesd(uint8_t out[A64_CRYPTO_STATE_BYTES], const uint8_t state[A64_CRYPTO_STATE_BYTES],
              const uint8_t key[A64_CRYPTO_STATE_BYTES]) {
  uint8_t x[A64_CRYPTO_STATE_BYTES], shifted[A64_CRYPTO_STATE_BYTES];
  aes_add_round_key(x, state, key);
  aes_shift_rows(shifted, x, true);
  for (uint32_t i = 0; i < A64_CRYPTO_STATE_BYTES; i++) out[i] = AES_INV_SBOX[shifted[i]];
}

void a64_aesmc(uint8_t out[A64_CRYPTO_STATE_BYTES], const uint8_t in[A64_CRYPTO_STATE_BYTES]) {
  aes_mix_columns(out, in, false);
}

void a64_aesimc(uint8_t out[A64_CRYPTO_STATE_BYTES], const uint8_t in[A64_CRYPTO_STATE_BYTES]) {
  aes_mix_columns(out, in, true);
}

/* ------------------------------------------------------------------ */
/* SHA-1 and SHA-256                                                   */
/* ------------------------------------------------------------------ */

static inline uint32_t rol32(uint32_t x, uint32_t n) { return (x << n) | (x >> (WORD_BITS - n)); }
static inline uint32_t ror32(uint32_t x, uint32_t n) { return (x >> n) | (x << (WORD_BITS - n)); }
static inline uint32_t sha_choose(uint32_t x, uint32_t y, uint32_t z) { return ((y ^ z) & x) ^ z; }
static inline uint32_t sha_parity(uint32_t x, uint32_t y, uint32_t z) { return x ^ y ^ z; }
static inline uint32_t sha_majority(uint32_t x, uint32_t y, uint32_t z) { return (x & y) | ((x | y) & z); }

#define SHA1_ROTATE_A 5u
#define SHA1_ROTATE_B 30u
#define SHA1_SCHEDULE_ROTATE 1u
#define SHA1_SU1_LAST_ROTATE 2u

void a64_sha1_hash(uint32_t abcd[A64_CRYPTO_WORDS], uint32_t e, const uint32_t wk[A64_CRYPTO_WORDS],
                   A64_Sha1_Function function) {
  uint32_t x[A64_CRYPTO_WORDS];
  memcpy(x, abcd, sizeof(x));
  uint32_t y = e;
  for (uint32_t i = 0; i < A64_CRYPTO_WORDS; i++) {
    uint32_t t;
    switch (function) {
      case A64_SHA1_CHOOSE: t = sha_choose(x[1], x[2], x[3]); break;
      case A64_SHA1_PARITY: t = sha_parity(x[1], x[2], x[3]); break;
      default: t = sha_majority(x[1], x[2], x[3]); break;
    }
    y = y + rol32(x[0], SHA1_ROTATE_A) + t + wk[i];
    x[1] = rol32(x[1], SHA1_ROTATE_B);
    /* <y, x> = ROL(y:x, 32): x's top element moves to y, y to x[0]. */
    const uint32_t top = x[3];
    x[3] = x[2];
    x[2] = x[1];
    x[1] = x[0];
    x[0] = y;
    y = top;
  }
  memcpy(abcd, x, sizeof(x));
}

uint32_t a64_sha1h(uint32_t value) { return rol32(value, SHA1_ROTATE_B); }

void a64_sha1su0(uint32_t d[A64_CRYPTO_WORDS], const uint32_t n[A64_CRYPTO_WORDS],
                 const uint32_t m[A64_CRYPTO_WORDS]) {
  /* result = n<63:0> : d<127:64>, XORed with d and m. */
  const uint32_t t[A64_CRYPTO_WORDS] = {d[2], d[3], n[0], n[1]};
  for (uint32_t i = 0; i < A64_CRYPTO_WORDS; i++) d[i] = t[i] ^ d[i] ^ m[i];
}

void a64_sha1su1(uint32_t d[A64_CRYPTO_WORDS], const uint32_t n[A64_CRYPTO_WORDS]) {
  /* t = d XOR (n >> 32), as 128-bit values. */
  const uint32_t t[A64_CRYPTO_WORDS] = {d[0] ^ n[1], d[1] ^ n[2], d[2] ^ n[3], d[3]};
  d[0] = rol32(t[0], SHA1_SCHEDULE_ROTATE);
  d[1] = rol32(t[1], SHA1_SCHEDULE_ROTATE);
  d[2] = rol32(t[2], SHA1_SCHEDULE_ROTATE);
  d[3] = rol32(t[3], SHA1_SCHEDULE_ROTATE) ^ rol32(t[0], SHA1_SU1_LAST_ROTATE);
}

/* FIPS 180-4 4.1.2: the SHA-256 rotate and shift amounts. */
#define SHA256_BIG_SIGMA0_A 2u
#define SHA256_BIG_SIGMA0_B 13u
#define SHA256_BIG_SIGMA0_C 22u
#define SHA256_BIG_SIGMA1_A 6u
#define SHA256_BIG_SIGMA1_B 11u
#define SHA256_BIG_SIGMA1_C 25u
#define SHA256_SMALL_SIGMA0_A 7u
#define SHA256_SMALL_SIGMA0_B 18u
#define SHA256_SMALL_SIGMA0_SHIFT 3u
#define SHA256_SMALL_SIGMA1_A 17u
#define SHA256_SMALL_SIGMA1_B 19u
#define SHA256_SMALL_SIGMA1_SHIFT 10u

static inline uint32_t big_sigma0(uint32_t x) {
  return ror32(x, SHA256_BIG_SIGMA0_A) ^ ror32(x, SHA256_BIG_SIGMA0_B) ^ ror32(x, SHA256_BIG_SIGMA0_C);
}
static inline uint32_t big_sigma1(uint32_t x) {
  return ror32(x, SHA256_BIG_SIGMA1_A) ^ ror32(x, SHA256_BIG_SIGMA1_B) ^ ror32(x, SHA256_BIG_SIGMA1_C);
}
static inline uint32_t small_sigma0(uint32_t x) {
  return ror32(x, SHA256_SMALL_SIGMA0_A) ^ ror32(x, SHA256_SMALL_SIGMA0_B) ^ (x >> SHA256_SMALL_SIGMA0_SHIFT);
}
static inline uint32_t small_sigma1(uint32_t x) {
  return ror32(x, SHA256_SMALL_SIGMA1_A) ^ ror32(x, SHA256_SMALL_SIGMA1_B) ^ (x >> SHA256_SMALL_SIGMA1_SHIFT);
}

void a64_sha256_hash(uint32_t out[A64_CRYPTO_WORDS], const uint32_t x_in[A64_CRYPTO_WORDS],
                     const uint32_t y_in[A64_CRYPTO_WORDS], const uint32_t wk[A64_CRYPTO_WORDS], bool part1) {
  uint32_t x[A64_CRYPTO_WORDS], y[A64_CRYPTO_WORDS];
  memcpy(x, x_in, sizeof(x));
  memcpy(y, y_in, sizeof(y));
  for (uint32_t i = 0; i < A64_CRYPTO_WORDS; i++) {
    const uint32_t ch = sha_choose(y[0], y[1], y[2]);
    const uint32_t maj = sha_majority(x[0], x[1], x[2]);
    const uint32_t t1 = y[3] + big_sigma1(y[0]) + ch + wk[i];
    x[3] = t1 + x[3];
    y[3] = t1 + big_sigma0(x[0]) + maj;
    /* <y, x> = ROL(y:x, 32): x[3] moves to y[0], y[3] to x[0]. */
    const uint32_t x_top = x[3], y_top = y[3];
    for (uint32_t j = A64_CRYPTO_WORDS - 1u; j > 0; j--) {
      x[j] = x[j - 1u];
      y[j] = y[j - 1u];
    }
    x[0] = y_top;
    y[0] = x_top;
  }
  memcpy(out, part1 ? x : y, sizeof(x));
}

void a64_sha256su0(uint32_t d[A64_CRYPTO_WORDS], const uint32_t n[A64_CRYPTO_WORDS]) {
  /* t = n<31:0> : d<127:32> */
  const uint32_t t[A64_CRYPTO_WORDS] = {d[1], d[2], d[3], n[0]};
  for (uint32_t i = 0; i < A64_CRYPTO_WORDS; i++) d[i] = small_sigma0(t[i]) + d[i];
}

void a64_sha256su1(uint32_t d[A64_CRYPTO_WORDS], const uint32_t n[A64_CRYPTO_WORDS],
                   const uint32_t m[A64_CRYPTO_WORDS]) {
  /* t0 = m<31:0> : n<127:32>; the first two results use m's top elements,
   * the last two the first two results. */
  const uint32_t t0[A64_CRYPTO_WORDS] = {n[1], n[2], n[3], m[0]};
  uint32_t r[A64_CRYPTO_WORDS];
  r[0] = small_sigma1(m[2]) + d[0] + t0[0];
  r[1] = small_sigma1(m[3]) + d[1] + t0[1];
  r[2] = small_sigma1(r[0]) + d[2] + t0[2];
  r[3] = small_sigma1(r[1]) + d[3] + t0[3];
  memcpy(d, r, sizeof(r));
}

/* ------------------------------------------------------------------ */
/* PMULL (64-bit elements) and CRC32                                   */
/* ------------------------------------------------------------------ */

void a64_pmull64(uint64_t a, uint64_t b, uint64_t out[2]) {
  uint64_t lo = 0, hi = 0;
  for (uint32_t i = 0; i < DOUBLEWORD_BITS; i++) {
    if ((b >> i) & 1u) {
      lo ^= a << i;
      if (i != 0) hi ^= a >> (DOUBLEWORD_BITS - i);
    }
  }
  out[0] = lo;
  out[1] = hi;
}

/* The polynomials bit-reflected, as the bit-reflected update uses them. */
#define CRC32_POLY_REFLECTED 0xEDB88320u  /* 0x04C11DB7 */
#define CRC32C_POLY_REFLECTED 0x82F63B78u /* 0x1EDC6F41 */
#define BYTE_MASK 0xFFu

uint32_t a64_crc32(uint32_t acc, uint64_t value, uint32_t bytes, bool castagnoli) {
  const uint32_t poly = castagnoli ? CRC32C_POLY_REFLECTED : CRC32_POLY_REFLECTED;
  for (uint32_t i = 0; i < bytes; i++) {
    acc ^= (uint32_t)(value >> (BITS_PER_BYTE * i)) & BYTE_MASK;
    for (uint32_t bit = 0; bit < BITS_PER_BYTE; bit++) acc = (acc >> 1) ^ (poly & (0u - (acc & 1u)));
  }
  return acc;
}
