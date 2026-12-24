/**
 * Kernel events (DESIGN.md §12; v3.50, Thread-2). One event has two
 * handles: the writable half signals it (SignalEvent), the readable half
 * is what a thread waits on (WaitSynchronization) and resets
 * (ResetSignal); either clears it (ClearEvent). An event stays signaled
 * until it is cleared, waking every waiter.
 *
 * Storage: a fixed pool of EVENT_POOL_CAPACITY slots per process
 * (HLE_Context::events), named from the handle table by slot. A slot is
 * OPEN while either half has a handle, CLOSED once both have gone, and
 * FREE again only when the SVC layer has checked that no thread still
 * waits on it (svc_sync.c), so a waiter's pointer never aliases a new
 * event in a reused slot.
 *
 * A service's event (nvdrv) has no writable handle: the service itself
 * holds that half, and hands the guest a new readable handle each time it
 * asks. So the readable half counts its handles. It may drop to none and be
 * opened again for as long as the writable half is held.
 */
#ifndef SWITCH_HLE_KERNEL_EVENT_H
#define SWITCH_HLE_KERNEL_EVENT_H

#include <stdbool.h>
#include <stdint.h>

#include "hle/kernel/wait_object.h"

#define EVENT_POOL_CAPACITY 256u
#define EVENT_NO_SLOT ((uint32_t)0xFFFFFFFF)

typedef enum Event_Slot_State {
  EVENT_SLOT_FREE = 0,
  EVENT_SLOT_OPEN,   /* at least one half has a handle */
  EVENT_SLOT_CLOSED, /* both halves gone; not yet free (see above) */
} Event_Slot_State;

typedef struct Kernel_Event {
  Event_Slot_State state;
  bool readable_open;
  bool writable_open;
  uint32_t readable_handles; /* handles on the readable half; readable_open while any */
  Wait_Object signal;
} Kernel_Event;

typedef struct Event_Pool {
  Kernel_Event slots[EVENT_POOL_CAPACITY];
} Event_Pool;

/* Every slot FREE. */
void event_pool_init(Event_Pool *pool);

/* The lowest FREE slot, now OPEN with both halves open and unsignaled;
 * EVENT_NO_SLOT if none is FREE. */
uint32_t event_pool_create(Event_Pool *pool);

/* The event in `slot` if it is OPEN; NULL otherwise. */
Kernel_Event *event_pool_get(Event_Pool *pool, uint32_t slot);

/* One more handle on the readable half, opening it again if it was closed.
 * False if the slot is not OPEN. */
bool event_pool_add_readable(Event_Pool *pool, uint32_t slot);

/* One handle on that half closed; the readable half closes with its last.
 * Once both halves have, the slot is CLOSED. False if the slot is not OPEN
 * or that half was already closed. */
bool event_pool_release_half(Event_Pool *pool, uint32_t slot, bool readable);

/* A CLOSED slot whose signal no thread waits on becomes FREE. False if
 * the slot is not CLOSED. */
bool event_pool_free_closed(Event_Pool *pool, uint32_t slot);

#endif /* SWITCH_HLE_KERNEL_EVENT_H */
