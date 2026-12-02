#include "common/seqlock.h"

#include <string.h>

void seqlock_write_begin(Seqlock_Word* seq) {
  const uint32_t current = atomic_load_explicit(seq, memory_order_relaxed);
  atomic_store_explicit(seq, current + 1u, memory_order_relaxed);
  /* The odd store must become visible before any payload store that
   * follows. A release fence is not enough: it orders earlier accesses
   * before later *atomic* stores, but lets later plain payload stores
   * move above it. A seq_cst fence is the full store-store barrier
   * (Linux's smp_wmb after seq++). */
  atomic_thread_fence(memory_order_seq_cst);
}

void seqlock_write_end(Seqlock_Word* seq) {
  const uint32_t current = atomic_load_explicit(seq, memory_order_relaxed);
  atomic_store_explicit(seq, current + 1u, memory_order_release);
}

bool seqlock_read(const Seqlock_Word* seq, const void* payload, void* out, size_t bytes,
                  uint32_t* out_seq) {
  for (uint32_t attempt = 0; attempt < SEQLOCK_MAX_READ_RETRIES; attempt++) {
    const uint32_t before = atomic_load_explicit(seq, memory_order_acquire);
    if ((before & 1u) != 0u) continue;
    memcpy(out, payload, bytes);
    atomic_thread_fence(memory_order_acquire);
    const uint32_t after = atomic_load_explicit(seq, memory_order_relaxed);
    if (before == after) {
      if (out_seq) *out_seq = before;
      return true;
    }
  }
  return false;
}
