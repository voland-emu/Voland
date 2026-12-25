/**
 * GPU completion ring: the GPU -> CPU direction. See docs/DESIGN.md
 * section 13 ("The reverse path: completions and syncpoints").
 *
 * An SPSC ring of (syncpoint id, value) records in the layout's
 * completion region. A record says "this syncpoint has reached at least
 * `value`", so records for one syncpoint may be merged: a producer that
 * finds the ring full keeps only the newest value per syncpoint and
 * retries. Nothing here waits.
 *
 *   producer  completion_push(): write the record, publish the write index
 *             (release), then bump and notify the driver's wake word
 *             (LAYOUT_CONTROL_WAKE_WORD, section 6)
 *   consumer  the CPU worker, completion_pop() until empty at every
 *             scheduler round (nvdrv_drain_completions)
 *
 * There is exactly one producer at a time. Until the GPU command ring has
 * a consumer (Phase 4) it is the CPU worker itself, in nvhost_gpu.c and
 * nvhost_host1x.c, which complete work as soon as it is submitted. From
 * Phase 4 it is the GPU worker. The guest-visible path is the same for both.
 *
 * Both indices count records and wrap at 2^32; only their difference and
 * their value modulo COMPLETION_RING_CAPACITY are used. layout_create()
 * zeroes the header, so a new layout starts with an empty ring.
 */
#ifndef SWITCH_GPU_COMPLETION_H
#define SWITCH_GPU_COMPLETION_H

#include <stdbool.h>
#include <stdint.h>

#include "common/layout.h"

/* Region offsets, in bytes from Memory_Layout.gpu_completion_ring_base. */
#define COMPLETION_WRITE_INDEX_OFFSET 0u /* u32; the producer's */
#define COMPLETION_READ_INDEX_OFFSET 4u  /* u32; the consumer's */
#define COMPLETION_RECORDS_OFFSET ((uint32_t)LAYOUT_GPU_COMPLETION_RING_HEADER_BYTES)
#define COMPLETION_RECORD_BYTES 8u
#define COMPLETION_RING_CAPACITY 4096u /* records; a power of two, so wrapping indices work */

/* Stored in the ring as is. */
typedef struct Completion_Record {
  uint32_t syncpoint_id;
  uint32_t value;
} Completion_Record;

_Static_assert(sizeof(Completion_Record) == COMPLETION_RECORD_BYTES,
               "the ring's record layout is shared with the GPU worker");
_Static_assert((COMPLETION_RING_CAPACITY & (COMPLETION_RING_CAPACITY - 1u)) == 0,
               "the capacity must be a power of two");
_Static_assert(LAYOUT_GPU_COMPLETION_RING_HEADER_BYTES +
                       (uint64_t)COMPLETION_RING_CAPACITY * COMPLETION_RECORD_BYTES <=
                   LAYOUT_GPU_COMPLETION_RING_SIZE,
               "the ring must fit its layout region");

/* Producer. False, with nothing written, if the ring is full or no layout
 * is live. */
bool completion_push(Completion_Record record);

/* Producer: whether the next `records` pushes would all succeed. Only the
 * consumer frees space, so a true answer stays true until those pushes.
 * False if no layout is live. */
bool completion_has_space(uint32_t records);

/* Consumer. The oldest record; false (out untouched) if there is none. */
bool completion_pop(Completion_Record *out);

#endif /* SWITCH_GPU_COMPLETION_H */
