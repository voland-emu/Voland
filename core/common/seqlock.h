/**
 * Seqlock primitive for the cross-thread regions in linear memory. See
 * docs/DESIGN.md section 18 (input and output regions) and section 6.
 *
 * Protocol: the first u32 of a block is the sequence word. Odd means a
 * writer is mid-update; even means the payload is stable. A writer bumps
 * to odd, writes the payload, bumps to even (release). A reader loads the
 * sequence (acquire), copies the payload, and accepts the copy only if the
 * sequence was even and unchanged afterwards. Readers never wait: after
 * SEQLOCK_MAX_READ_RETRIES torn attempts they give up and the caller keeps
 * its previous snapshot (rule 3: nothing in HLE blocks or busy-waits).
 *
 * Single writer per block. The payload copy is a plain memcpy racing with
 * the writer, the same trade the Linux seqlock makes: a torn copy is
 * detected by the sequence check and discarded, never used. The JS writer
 * (platform/web) performs the same protocol with Atomics on an Int32Array
 * view of the same words.
 */
#ifndef SWITCH_COMMON_SEQLOCK_H
#define SWITCH_COMMON_SEQLOCK_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef _Atomic uint32_t Seqlock_Word;

#define SEQLOCK_MAX_READ_RETRIES ((uint32_t)8)

/* Moves the sequence to odd. Call before writing the payload. */
void seqlock_write_begin(Seqlock_Word* seq);

/* Moves the sequence to even with release ordering. Call after the payload. */
void seqlock_write_end(Seqlock_Word* seq);

/* Copies `bytes` from `payload` into `out`. Returns true and stores the
 * (even) sequence in *out_seq (may be NULL) when the copy is consistent;
 * returns false after SEQLOCK_MAX_READ_RETRIES torn attempts, leaving
 * `out` unspecified (the caller must not use it). */
bool seqlock_read(const Seqlock_Word* seq, const void* payload, void* out, size_t bytes,
                  uint32_t* out_seq);

#endif /* SWITCH_COMMON_SEQLOCK_H */
