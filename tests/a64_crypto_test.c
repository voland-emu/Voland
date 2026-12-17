/*
 * Tests for core/cpu/a64/crypto_ext.{h,c}, the Cryptographic Extension and
 * CRC32 instruction semantics (DESIGN.md section 1.6; WASM_JIT.md J17
 * question 1).
 *
 *   1. The S-box and inverse S-box tables equal their definition (the
 *      multiplicative inverse in GF(2^8), then the affine map), entry by entry.
 *   2. Identities: AESIMC undoes AESMC, AESD with a zero key undoes AESE with
 *      a zero key, PMULL by 1 is the identity.
 *   3. Every function against cases from an independent Python model
 *      (a64_crypto_cases.inc).
 *   4. SHA-1 and SHA-256 of "abc" built from the step functions as guest code
 *      builds them, against the FIPS 180-4 digests; CRC-32 and CRC-32C of
 *      "123456789" against their standard check values.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cpu/a64/crypto_ext.h"

#define CHECK_NAME "a64_crypto_test"
static int failures;
#define CHECK(cond)                                                                   \
  do {                                                                                \
    if (!(cond)) {                                                                    \
      fprintf(stderr, "[" CHECK_NAME "] FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      failures++;                                                                     \
    }                                                                                 \
  } while (0)

#define BYTE_VALUES 256u
#define BITS_PER_BYTE 8u
#define AES_AFFINE_CONSTANT 0x63u
#define GF_REDUCTION 0x1Bu
#define DOUBLEWORD_BYTES 8u

/* ---- 1. S-box from its definition ---------------------------------- */

static uint8_t gf_mul(uint8_t a, uint8_t b) {
  uint8_t r = 0;
  for (uint32_t i = 0; i < BITS_PER_BYTE; i++) {
    if ((b >> i) & 1u) r ^= a;
    a = (uint8_t)((a << 1) ^ ((a & 0x80u) ? GF_REDUCTION : 0u));
  }
  return r;
}

static uint8_t gf_inverse(uint8_t a) {
  if (a == 0) return 0;
  for (uint32_t b = 1; b < BYTE_VALUES; b++) {
    if (gf_mul(a, (uint8_t)b) == 1) return (uint8_t)b;
  }
  return 0;
}

static uint8_t rotl8(uint8_t x, uint32_t n) { return (uint8_t)((x << n) | (x >> (BITS_PER_BYTE - n))); }

static void test_sbox(void) {
  for (uint32_t a = 0; a < BYTE_VALUES; a++) {
    const uint8_t b = gf_inverse((uint8_t)a);
    const uint8_t s = (uint8_t)(b ^ rotl8(b, 1) ^ rotl8(b, 2) ^ rotl8(b, 3) ^ rotl8(b, 4) ^ AES_AFFINE_CONSTANT);
    CHECK(a64_aes_sbox((uint8_t)a) == s);
    CHECK(a64_aes_inv_sbox(s) == (uint8_t)a);
  }
}

/* ---- helpers ------------------------------------------------------- */

typedef struct V128 {
  uint64_t lo, hi;
} V128;

static void to_bytes(const V128 *v, uint8_t out[A64_CRYPTO_STATE_BYTES]) {
  for (uint32_t i = 0; i < DOUBLEWORD_BYTES; i++) {
    out[i] = (uint8_t)(v->lo >> (BITS_PER_BYTE * i));
    out[i + DOUBLEWORD_BYTES] = (uint8_t)(v->hi >> (BITS_PER_BYTE * i));
  }
}

static V128 from_bytes(const uint8_t in[A64_CRYPTO_STATE_BYTES]) {
  V128 v = {0, 0};
  for (uint32_t i = 0; i < DOUBLEWORD_BYTES; i++) {
    v.lo |= (uint64_t)in[i] << (BITS_PER_BYTE * i);
    v.hi |= (uint64_t)in[i + DOUBLEWORD_BYTES] << (BITS_PER_BYTE * i);
  }
  return v;
}

static void to_words(const V128 *v, uint32_t w[A64_CRYPTO_WORDS]) {
  w[0] = (uint32_t)v->lo;
  w[1] = (uint32_t)(v->lo >> 32);
  w[2] = (uint32_t)v->hi;
  w[3] = (uint32_t)(v->hi >> 32);
}

static V128 from_words(const uint32_t w[A64_CRYPTO_WORDS]) {
  V128 v = {(uint64_t)w[0] | ((uint64_t)w[1] << 32), (uint64_t)w[2] | ((uint64_t)w[3] << 32)};
  return v;
}

/* ---- 2. identities ------------------------------------------------- */

static void test_identities(void) {
  static const uint8_t zero[A64_CRYPTO_STATE_BYTES] = {0};
  uint8_t x[A64_CRYPTO_STATE_BYTES], y[A64_CRYPTO_STATE_BYTES], z[A64_CRYPTO_STATE_BYTES];
  for (uint32_t seed = 0; seed < 64; seed++) {
    for (uint32_t i = 0; i < A64_CRYPTO_STATE_BYTES; i++) x[i] = (uint8_t)(seed * 37u + i * 101u + 7u);
    a64_aesmc(y, x);
    a64_aesimc(z, y);
    CHECK(memcmp(z, x, sizeof(x)) == 0);
    a64_aese(y, x, zero);
    a64_aesd(z, y, zero);
    CHECK(memcmp(z, x, sizeof(x)) == 0);
    uint64_t p[2];
    const uint64_t a = ((uint64_t)seed << 57) | (seed * 0x9E3779B97F4A7C15ull);
    a64_pmull64(a, 1, p);
    CHECK(p[0] == a && p[1] == 0);
  }
  /* Outputs may alias inputs. */
  for (uint32_t i = 0; i < A64_CRYPTO_STATE_BYTES; i++) x[i] = (uint8_t)i;
  a64_aese(y, x, x);
  a64_aese(x, x, x);
  CHECK(memcmp(x, y, sizeof(x)) == 0);
}

/* ---- 3. model cases ------------------------------------------------ */

typedef enum Crypto_Case_Op {
  CRYPTO_AESE, CRYPTO_AESD, CRYPTO_AESMC, CRYPTO_AESIMC,
  CRYPTO_SHA1C, CRYPTO_SHA1P, CRYPTO_SHA1M, CRYPTO_SHA1H, CRYPTO_SHA1SU0, CRYPTO_SHA1SU1,
  CRYPTO_SHA256H, CRYPTO_SHA256H2, CRYPTO_SHA256SU0, CRYPTO_SHA256SU1,
  CRYPTO_PMULL, CRYPTO_PMULL_HIGH,
} Crypto_Case_Op;

typedef struct Crypto_Case {
  Crypto_Case_Op op;
  V128 d, n, m, result;
} Crypto_Case;

static const Crypto_Case CRYPTO_CASES_TABLE[] = {
#define CRYPTO_CASES
#include "a64_crypto_cases.inc"
#undef CRYPTO_CASES
};

typedef struct Crc_Case {
  uint32_t acc;
  uint64_t value;
  uint32_t bytes;
  bool castagnoli;
  uint32_t result;
} Crc_Case;

static const Crc_Case CRC_CASES_TABLE[] = {
#define CRC_CASES
#include "a64_crypto_cases.inc"
#undef CRC_CASES
};

static V128 run_case(const Crypto_Case *c) {
  uint8_t db[A64_CRYPTO_STATE_BYTES], nb[A64_CRYPTO_STATE_BYTES], rb[A64_CRYPTO_STATE_BYTES];
  uint32_t d[A64_CRYPTO_WORDS], n[A64_CRYPTO_WORDS], m[A64_CRYPTO_WORDS];
  to_bytes(&c->d, db);
  to_bytes(&c->n, nb);
  to_words(&c->d, d);
  to_words(&c->n, n);
  to_words(&c->m, m);
  uint64_t p[2];
  switch (c->op) {
    case CRYPTO_AESE: a64_aese(rb, db, nb); return from_bytes(rb);
    case CRYPTO_AESD: a64_aesd(rb, db, nb); return from_bytes(rb);
    case CRYPTO_AESMC: a64_aesmc(rb, nb); return from_bytes(rb);
    case CRYPTO_AESIMC: a64_aesimc(rb, nb); return from_bytes(rb);
    case CRYPTO_SHA1C: a64_sha1_hash(d, n[0], m, A64_SHA1_CHOOSE); return from_words(d);
    case CRYPTO_SHA1P: a64_sha1_hash(d, n[0], m, A64_SHA1_PARITY); return from_words(d);
    case CRYPTO_SHA1M: a64_sha1_hash(d, n[0], m, A64_SHA1_MAJORITY); return from_words(d);
    case CRYPTO_SHA1H: { V128 v = {a64_sha1h(n[0]), 0}; return v; }
    case CRYPTO_SHA1SU0: a64_sha1su0(d, n, m); return from_words(d);
    case CRYPTO_SHA1SU1: a64_sha1su1(d, n); return from_words(d);
    case CRYPTO_SHA256H: { uint32_t r[A64_CRYPTO_WORDS]; a64_sha256_hash(r, d, n, m, true); return from_words(r); }
    case CRYPTO_SHA256H2: { uint32_t r[A64_CRYPTO_WORDS]; a64_sha256_hash(r, n, d, m, false); return from_words(r); }
    case CRYPTO_SHA256SU0: a64_sha256su0(d, n); return from_words(d);
    case CRYPTO_SHA256SU1: a64_sha256su1(d, n, m); return from_words(d);
    case CRYPTO_PMULL: a64_pmull64(c->n.lo, c->m.lo, p); { V128 v = {p[0], p[1]}; return v; }
    case CRYPTO_PMULL_HIGH: a64_pmull64(c->n.hi, c->m.hi, p); { V128 v = {p[0], p[1]}; return v; }
  }
  V128 none = {0, 0};
  return none;
}

static void test_model_cases(void) {
  for (size_t i = 0; i < sizeof(CRYPTO_CASES_TABLE) / sizeof(CRYPTO_CASES_TABLE[0]); i++) {
    const Crypto_Case *c = &CRYPTO_CASES_TABLE[i];
    const V128 r = run_case(c);
    if (r.lo != c->result.lo || r.hi != c->result.hi) {
      fprintf(stderr, "[" CHECK_NAME "] FAIL case %zu (op %d): got %016llX:%016llX want %016llX:%016llX\n", i,
              (int)c->op, (unsigned long long)r.hi, (unsigned long long)r.lo, (unsigned long long)c->result.hi,
              (unsigned long long)c->result.lo);
      failures++;
    }
  }
  for (size_t i = 0; i < sizeof(CRC_CASES_TABLE) / sizeof(CRC_CASES_TABLE[0]); i++) {
    const Crc_Case *c = &CRC_CASES_TABLE[i];
    CHECK(a64_crc32(c->acc, c->value, c->bytes, c->castagnoli) == c->result);
  }
}

/* ---- 4. whole algorithms from the steps ---------------------------- */

static const uint32_t SHA256_K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

/* The padded one-block message "abc" as big-endian words (FIPS 180-4 5.1.1). */
static const uint32_t ABC_BLOCK[16] = {0x61626380u, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x18u};

static void test_sha256_abc(void) {
  uint32_t abcd[A64_CRYPTO_WORDS] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au};
  uint32_t efgh[A64_CRYPTO_WORDS] = {0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
  const uint32_t expected[8] = {0xba7816bfu, 0x8f01cfeau, 0x414140deu, 0x5dae2223u,
                                0xb00361a3u, 0x96177a9cu, 0xb410ff61u, 0xf20015adu};
  uint32_t msg[4][A64_CRYPTO_WORDS];
  memcpy(msg, ABC_BLOCK, sizeof(msg));
  uint32_t a0[A64_CRYPTO_WORDS], e0[A64_CRYPTO_WORDS];
  memcpy(a0, abcd, sizeof(a0));
  memcpy(e0, efgh, sizeof(e0));
  for (uint32_t r = 0; r < 16; r++) {
    uint32_t wk[A64_CRYPTO_WORDS], old_abcd[A64_CRYPTO_WORDS];
    for (uint32_t i = 0; i < A64_CRYPTO_WORDS; i++) wk[i] = msg[r % 4][i] + SHA256_K[4 * r + i];
    memcpy(old_abcd, abcd, sizeof(abcd));
    a64_sha256_hash(abcd, abcd, efgh, wk, true);
    a64_sha256_hash(efgh, old_abcd, efgh, wk, false);
    if (r < 12) {
      a64_sha256su0(msg[r % 4], msg[(r + 1) % 4]);
      a64_sha256su1(msg[r % 4], msg[(r + 2) % 4], msg[(r + 3) % 4]);
    }
  }
  for (uint32_t i = 0; i < A64_CRYPTO_WORDS; i++) {
    CHECK(abcd[i] + a0[i] == expected[i]);
    CHECK(efgh[i] + e0[i] == expected[A64_CRYPTO_WORDS + i]);
  }
}

static void test_sha1_abc(void) {
  static const uint32_t k[4] = {0x5A827999u, 0x6ED9EBA1u, 0x8F1BBCDCu, 0xCA62C1D6u};
  const uint32_t expected[5] = {0xa9993e36u, 0x4706816au, 0xba3e2571u, 0x7850c26cu, 0x9cd0d89du};
  uint32_t abcd[A64_CRYPTO_WORDS] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u};
  uint32_t e = 0xC3D2E1F0u;
  uint32_t a0[A64_CRYPTO_WORDS];
  memcpy(a0, abcd, sizeof(a0));
  const uint32_t e0 = e;
  uint32_t msg[4][A64_CRYPTO_WORDS];
  memcpy(msg, ABC_BLOCK, sizeof(msg));
  for (uint32_t r = 0; r < 20; r++) {
    const A64_Sha1_Function f = r < 5 ? A64_SHA1_CHOOSE : (r < 10 || r >= 15) ? A64_SHA1_PARITY : A64_SHA1_MAJORITY;
    uint32_t wk[A64_CRYPTO_WORDS];
    for (uint32_t i = 0; i < A64_CRYPTO_WORDS; i++) wk[i] = msg[r % 4][i] + k[r / 5];
    const uint32_t e_next = a64_sha1h(abcd[0]);
    a64_sha1_hash(abcd, e, wk, f);
    e = e_next;
    if (r < 16) {
      a64_sha1su0(msg[r % 4], msg[(r + 1) % 4], msg[(r + 2) % 4]);
      a64_sha1su1(msg[r % 4], msg[(r + 3) % 4]);
    }
  }
  for (uint32_t i = 0; i < A64_CRYPTO_WORDS; i++) CHECK(abcd[i] + a0[i] == expected[i]);
  CHECK(e + e0 == expected[4]);
}

static void test_crc_check_values(void) {
  static const char text[] = "123456789";
  uint32_t crc = 0xFFFFFFFFu, crcc = 0xFFFFFFFFu;
  for (size_t i = 0; i + 1 < sizeof(text); i++) {
    crc = a64_crc32(crc, (uint8_t)text[i], 1, false);
    crcc = a64_crc32(crcc, (uint8_t)text[i], 1, true);
  }
  CHECK((crc ^ 0xFFFFFFFFu) == 0xCBF43926u);
  CHECK((crcc ^ 0xFFFFFFFFu) == 0xE3069283u);
  /* Eight bytes at once equal one byte at a time, little-endian. */
  const uint64_t v = 0x0123456789ABCDEFull;
  uint32_t bytewise = 0x5A5A5A5Au;
  for (uint32_t i = 0; i < DOUBLEWORD_BYTES; i++) bytewise = a64_crc32(bytewise, (uint8_t)(v >> (8u * i)), 1, true);
  CHECK(a64_crc32(0x5A5A5A5Au, v, DOUBLEWORD_BYTES, true) == bytewise);
}

int main(void) {
  test_sbox();
  test_identities();
  test_model_cases();
  test_sha256_abc();
  test_sha1_abc();
  test_crc_check_values();
  if (failures) {
    fprintf(stderr, "[" CHECK_NAME "] %d failure(s)\n", failures);
    return 1;
  }
  printf("[" CHECK_NAME "] all passed (%zu model cases, %zu CRC cases)\n",
         sizeof(CRYPTO_CASES_TABLE) / sizeof(CRYPTO_CASES_TABLE[0]), sizeof(CRC_CASES_TABLE) / sizeof(CRC_CASES_TABLE[0]));
  return 0;
}
