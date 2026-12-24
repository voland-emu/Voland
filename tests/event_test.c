/**
 * core/hle/kernel/event unit test (v3.50): slots, halves, the
 * OPEN -> CLOSED -> FREE life of a slot, a full pool.
 */
#define CHECK_NAME "event_test"
#include "check.h"

#include "hle/kernel/event.h"

#include <string.h>

static Event_Pool g_pool;

int main(void) {
  Event_Pool *pool = &g_pool;
  memset(pool, 0xAB, sizeof(*pool));
  event_pool_init(pool);
  CHECK(event_pool_get(pool, 0) == NULL);

  /* Lowest free slot, both halves open, unsignaled. */
  const uint32_t a = event_pool_create(pool);
  const uint32_t b = event_pool_create(pool);
  CHECK(a == 0 && b == 1);
  Kernel_Event *event = event_pool_get(pool, a);
  CHECK(event && event->readable_open && event->writable_open && !event->signal.signaled);
  CHECK(event_pool_get(pool, EVENT_POOL_CAPACITY) == NULL);

  /* Halves: each closes once; the slot is CLOSED once both have. */
  CHECK(!event_pool_free_closed(pool, a)); /* not CLOSED */
  CHECK(event_pool_release_half(pool, a, false));
  CHECK(!event_pool_release_half(pool, a, false));
  CHECK(event_pool_get(pool, a) != NULL);
  CHECK(event_pool_release_half(pool, a, true));
  CHECK(pool->slots[a].state == EVENT_SLOT_CLOSED && event_pool_get(pool, a) == NULL);
  CHECK(!event_pool_release_half(pool, a, true));

  /* CLOSED is not FREE: create skips it until it is freed. */
  CHECK(event_pool_create(pool) == 2);
  event_pool_get(pool, 2)->signal.signaled = true;
  CHECK(event_pool_free_closed(pool, a));
  CHECK(pool->slots[a].state == EVENT_SLOT_FREE);
  CHECK(event_pool_create(pool) == a);
  CHECK(!event_pool_get(pool, a)->signal.signaled);

  /* A full pool. */
  for (uint32_t i = 3; i < EVENT_POOL_CAPACITY; i++) CHECK(event_pool_create(pool) == i);
  CHECK(event_pool_create(pool) == EVENT_NO_SLOT);
  CHECK(event_pool_create(NULL) == EVENT_NO_SLOT);
  CHECK(!event_pool_release_half(NULL, 0, true));
  CHECK(!event_pool_free_closed(pool, EVENT_POOL_CAPACITY));

  /* A reused slot starts clean. */
  CHECK(event_pool_release_half(pool, 2, true) && event_pool_release_half(pool, 2, false));
  CHECK(event_pool_free_closed(pool, 2));
  CHECK(event_pool_create(pool) == 2 && !event_pool_get(pool, 2)->signal.signaled);

  /* A service's event: no readable handle, then several, then none, for as
   * long as the writable half is held. */
  CHECK(event_pool_release_half(pool, 2, true));
  CHECK(!event_pool_get(pool, 2)->readable_open && !event_pool_release_half(pool, 2, true));
  event_pool_get(pool, 2)->signal.signaled = true;
  CHECK(event_pool_add_readable(pool, 2) && event_pool_add_readable(pool, 2));
  CHECK(event_pool_get(pool, 2)->readable_handles == 2);
  CHECK(event_pool_release_half(pool, 2, true) && event_pool_get(pool, 2)->readable_open);
  CHECK(event_pool_release_half(pool, 2, true) && !event_pool_get(pool, 2)->readable_open);
  CHECK(!event_pool_release_half(pool, 2, true));
  CHECK(event_pool_add_readable(pool, 2) && event_pool_get(pool, 2)->signal.signaled);
  CHECK(event_pool_release_half(pool, 2, false));
  CHECK(event_pool_get(pool, 2) != NULL); /* one readable handle left */
  CHECK(event_pool_release_half(pool, 2, true));
  CHECK(pool->slots[2].state == EVENT_SLOT_CLOSED && !event_pool_add_readable(pool, 2));

  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
