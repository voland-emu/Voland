/**
 * Kernel event storage. See event.h.
 */
#include "hle/kernel/event.h"

#include <string.h>

void event_pool_init(Event_Pool *pool) {
  if (pool) memset(pool, 0, sizeof(*pool));
}

uint32_t event_pool_create(Event_Pool *pool) {
  if (!pool) return EVENT_NO_SLOT;
  for (uint32_t slot = 0; slot < EVENT_POOL_CAPACITY; slot++) {
    Kernel_Event *event = &pool->slots[slot];
    if (event->state != EVENT_SLOT_FREE) continue;
    memset(event, 0, sizeof(*event));
    event->state = EVENT_SLOT_OPEN;
    event->readable_open = true;
    event->writable_open = true;
    return slot;
  }
  return EVENT_NO_SLOT;
}

Kernel_Event *event_pool_get(Event_Pool *pool, uint32_t slot) {
  if (!pool || slot >= EVENT_POOL_CAPACITY) return NULL;
  Kernel_Event *event = &pool->slots[slot];
  return event->state == EVENT_SLOT_OPEN ? event : NULL;
}

bool event_pool_release_half(Event_Pool *pool, uint32_t slot, bool readable) {
  Kernel_Event *event = event_pool_get(pool, slot);
  if (!event) return false;
  bool *half = readable ? &event->readable_open : &event->writable_open;
  if (!*half) return false;
  *half = false;
  if (!event->readable_open && !event->writable_open) event->state = EVENT_SLOT_CLOSED;
  return true;
}

bool event_pool_free_closed(Event_Pool *pool, uint32_t slot) {
  if (!pool || slot >= EVENT_POOL_CAPACITY) return false;
  Kernel_Event *event = &pool->slots[slot];
  if (event->state != EVENT_SLOT_CLOSED) return false;
  memset(event, 0, sizeof(*event));
  return true;
}
