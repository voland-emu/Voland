/**
 * Cryptographic Extension and CRC32 semantics: the A64 instructions AESE,
 * AESD, AESMC, AESIMC, SHA1C/P/M, SHA1H, SHA1SU0/SU1, SHA256H/H2,
 * SHA256SU0/SU1, PMULL of 64-bit elements and CRC32{B,H,W,X}/CRC32C*,
 * written from the Arm ARM pseudocode (AESSubBytes, AESShiftRows,
 * AESMixColumns and their inverses, SHA1/SHA256 hash and schedule steps,
 * PolynomialMult, Poly32Mod2), FIPS-197 and FIPS 180-4.
 *
 * These are guest CPU semantics, which DESIGN.md section 1.6 and WASM_JIT.md
 * J17 question 1 allow: each function is one instruction's data
 * operation, run when the guest program executes that instruction on its own
 * data. There is deliberately no key expansion, block cipher or hash routine
 * here, and nothing in Voland's host code calls these functions; the guest
 * builds those algorithms out of the instructions, as on hardware.
 * CONTRIBUTING.md lists the AES names as a standing tripwire exception.
 *
 * Every backend shares this file. Operands use the V register's own layout:
 * byte i of a 128-bit value is bits [8i+7:8i] of the register, and 32-bit
 * element e is bytes [4e+3:4e]. Outputs may alias inputs.
 */
#ifndef SWITCH_CPU_A64_CRYPTO_EXT_H
#define SWITCH_CPU_A64_CRYPTO_EXT_H

#include <stdbool.h>
#include <stdint.h>

#define A64_CRYPTO_STATE_BYTES 16u /* one V register */
#define A64_CRYPTO_WORDS 4u        /* 32-bit elements in a V register */

/* AES: one instruction each. AESE: AddRoundKey (XOR of state and key), then
 * ShiftRows and SubBytes. AESD: the XOR, then InvShiftRows and InvSubBytes.
 * AESMC and AESIMC: MixColumns and InvMixColumns of `in`. */
void a64_aese(uint8_t out[A64_CRYPTO_STATE_BYTES], const uint8_t state[A64_CRYPTO_STATE_BYTES],
              const uint8_t key[A64_CRYPTO_STATE_BYTES]);
void a64_aesd(uint8_t out[A64_CRYPTO_STATE_BYTES], const uint8_t state[A64_CRYPTO_STATE_BYTES],
              const uint8_t key[A64_CRYPTO_STATE_BYTES]);
void a64_aesmc(uint8_t out[A64_CRYPTO_STATE_BYTES], const uint8_t in[A64_CRYPTO_STATE_BYTES]);
void a64_aesimc(uint8_t out[A64_CRYPTO_STATE_BYTES], const uint8_t in[A64_CRYPTO_STATE_BYTES]);

/* The AES S-box and its inverse (FIPS-197 5.1.1, 5.3.2), exposed so the
 * tests can regenerate every entry from its definition. */
uint8_t a64_aes_sbox(uint8_t value);
uint8_t a64_aes_inv_sbox(uint8_t value);

/* SHA-1. SHA1C, SHA1P, SHA1M: four rounds on abcd (Qd) with e (Sn) and the
 * schedule words plus constant wk (Vm), using the choose, parity or majority
 * function; the result replaces abcd. */
typedef enum A64_Sha1_Function {
  A64_SHA1_CHOOSE = 0,   /* SHA1C */
  A64_SHA1_PARITY = 1,   /* SHA1P */
  A64_SHA1_MAJORITY = 2, /* SHA1M */
} A64_Sha1_Function;
void a64_sha1_hash(uint32_t abcd[A64_CRYPTO_WORDS], uint32_t e, const uint32_t wk[A64_CRYPTO_WORDS],
                   A64_Sha1_Function function);
uint32_t a64_sha1h(uint32_t value); /* SHA1H: rotate left by 30 */
/* SHA1SU0 (d = Vd, n = Vn, m = Vm) and SHA1SU1 (d = Vd, n = Vn): the result
 * replaces d. */
void a64_sha1su0(uint32_t d[A64_CRYPTO_WORDS], const uint32_t n[A64_CRYPTO_WORDS],
                 const uint32_t m[A64_CRYPTO_WORDS]);
void a64_sha1su1(uint32_t d[A64_CRYPTO_WORDS], const uint32_t n[A64_CRYPTO_WORDS]);

/* SHA-256. Four rounds on the state halves x (a..d) and y (e..h) with wk;
 * returns the first half (SHA256H: x = Qd, y = Qn) or the second (SHA256H2:
 * x = Qn, y = Qd) in out. */
void a64_sha256_hash(uint32_t out[A64_CRYPTO_WORDS], const uint32_t x[A64_CRYPTO_WORDS],
                     const uint32_t y[A64_CRYPTO_WORDS], const uint32_t wk[A64_CRYPTO_WORDS], bool part1);
/* SHA256SU0 (d = Vd, n = Vn) and SHA256SU1 (d = Vd, n = Vn, m = Vm): the
 * result replaces d. */
void a64_sha256su0(uint32_t d[A64_CRYPTO_WORDS], const uint32_t n[A64_CRYPTO_WORDS]);
void a64_sha256su1(uint32_t d[A64_CRYPTO_WORDS], const uint32_t n[A64_CRYPTO_WORDS],
                   const uint32_t m[A64_CRYPTO_WORDS]);

/* PMULL/PMULL2 of 64-bit elements: the 128-bit carry-less product of a and b,
 * low half in out[0]. */
void a64_pmull64(uint64_t a, uint64_t b, uint64_t out[2]);

/* CRC32{B,H,W,X} (castagnoli false, polynomial 0x04C11DB7) and CRC32C*
 * (0x1EDC6F41): the accumulator updated with the low `bytes` bytes of value
 * (1, 2, 4 or 8), bit-reflected and without the pre- and post-inversion a
 * whole CRC adds. */
uint32_t a64_crc32(uint32_t acc, uint64_t value, uint32_t bytes, bool castagnoli);

#endif /* SWITCH_CPU_A64_CRYPTO_EXT_H */
