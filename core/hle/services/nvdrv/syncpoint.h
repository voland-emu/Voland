/**
 * Syncpoints: the counters GPU work is fenced with. See docs/DESIGN.md
 * section 13. Guest-visible state, owned by the CPU worker.
 *
 * Each syncpoint has two counts, both wrapping at 2^32:
 *   value  what the hardware counter reads: work completed so far
 *   max    what `value` will be once everything submitted has completed
 *
 * Submitting work raises `max`; a completion record (gpu/completion.h)
 * raises `value`. A fence is (id, threshold), and is reached once `value`
 * is at or past the threshold, compared as a signed 32-bit difference so
 * that it survives the wrap.
 *
 * Neither count ever goes back, not even when a syncpoint is released and
 * allocated again: a fence from a closed channel stays reached, and a
 * completion still in the ring for one is harmless.
 *
 * Pure bookkeeping: no events, no scheduler, no guest memory. Whoever
 * advances a value then calls nvhost_ctrl_syncpoint_advanced().
 */
#ifndef SWITCH_HLE_SERVICES_NVDRV_SYNCPOINT_H
#define SWITCH_HLE_SERVICES_NVDRV_SYNCPOINT_H

#include <stdbool.h>
#include <stdint.h>

/* Tegra X1's host1x has 192. */
#define SYNCPOINT_COUNT 192u
/* Never allocated: a zero-filled fence names it with threshold 0, which it
 * has always reached. Doubles as "none". */
#define SYNCPOINT_NONE 0u

typedef struct Syncpoint {
  uint32_t value;
  uint32_t max;
  bool allocated;
} Syncpoint;

typedef struct Syncpoint_Table {
  Syncpoint points[SYNCPOINT_COUNT];
} Syncpoint_Table;

void syncpoint_table_init(Syncpoint_Table *table);

/* The lowest free id, or SYNCPOINT_NONE if all are allocated. Its counts
 * carry on from where they were. */
uint32_t syncpoint_allocate(Syncpoint_Table *table);
/* No-op for an id that is not allocated. */
void syncpoint_release(Syncpoint_Table *table, uint32_t id);

static inline bool syncpoint_id_valid(uint32_t id) { return id < SYNCPOINT_COUNT; }

/* For the functions below `id` must be valid; allocated or not does not
 * matter, as the guest can name any of them. */

bool syncpoint_reached(const Syncpoint_Table *table, uint32_t id, uint32_t threshold);
/* Work that will increment the syncpoint `increments` times was submitted.
 * Returns the new max: the threshold of that work's fence. */
uint32_t syncpoint_reserve(Syncpoint_Table *table, uint32_t id, uint32_t increments);
/* The counter is now at least `value`. True if that moved it. An older
 * value changes nothing. `max` follows if it was behind. */
bool syncpoint_advance(Syncpoint_Table *table, uint32_t id, uint32_t value);
/* One increment by the CPU (SYNCPT_INCR). */
void syncpoint_increment(Syncpoint_Table *table, uint32_t id);

#endif /* SWITCH_HLE_SERVICES_NVDRV_SYNCPOINT_H */
