/**
 * Virtual-time conversions (docs/DESIGN.md section 7, "Virtual time").
 *
 * Virtual time is one 64-bit cycle count, where a cycle is one retired
 * guest instruction. These are the reduced-fraction conversions the design
 * names: the results are computed from the absolute cycle count, so they
 * are exact and monotonic and cannot overflow within a session. Every
 * backend and the scheduler call this one definition (WASM_JIT.md J7.7);
 * the scheduler's own state (rounds, deadlines, pacing) lands with the
 * Phase 2 scheduler item and builds on it.
 */
#ifndef SWITCH_COMMON_VIRTUAL_TIME_H
#define SWITCH_COMMON_VIRTUAL_TIME_H

#include <stdint.h>

#define VT_CPU_HZ ((uint64_t)1020000000u)       /* virtual cycles per second */
#define VT_COUNTER_HZ ((uint64_t)19200000u)     /* CNTFRQ_EL0 */
#define VT_NANOSECONDS_PER_SECOND ((uint64_t)1000000000u)

/* counter ticks = cycles * VT_COUNTER_HZ / VT_CPU_HZ = cycles * 8 / 425 */
#define VT_COUNTER_NUMERATOR ((uint64_t)8u)
#define VT_COUNTER_DENOMINATOR ((uint64_t)425u)

/* nanoseconds = cycles * 1e9 / VT_CPU_HZ = cycles * 50 / 51 */
#define VT_NANOSECONDS_NUMERATOR ((uint64_t)50u)
#define VT_NANOSECONDS_DENOMINATOR ((uint64_t)51u)

/* The reduced fractions must equal the ratios they stand for. */
_Static_assert(VT_COUNTER_HZ * VT_COUNTER_DENOMINATOR == VT_CPU_HZ * VT_COUNTER_NUMERATOR,
               "VT_COUNTER fraction must equal VT_COUNTER_HZ / VT_CPU_HZ");
_Static_assert(VT_NANOSECONDS_PER_SECOND * VT_NANOSECONDS_DENOMINATOR ==
                   VT_CPU_HZ * VT_NANOSECONDS_NUMERATOR,
               "VT_NANOSECONDS fraction must equal 1e9 / VT_CPU_HZ");

static inline uint64_t vt_cycles_to_counter(uint64_t cycles) {
  return cycles * VT_COUNTER_NUMERATOR / VT_COUNTER_DENOMINATOR;
}

static inline uint64_t vt_cycles_to_nanoseconds(uint64_t cycles) {
  return cycles * VT_NANOSECONDS_NUMERATOR / VT_NANOSECONDS_DENOMINATOR;
}

#endif /* SWITCH_COMMON_VIRTUAL_TIME_H */
