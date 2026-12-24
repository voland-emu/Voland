/**
 * core/hle/kernel/transfer_memory unit test: slots, the life of an object,
 * a full pool, and which ranges overlap.
 */
#define CHECK_NAME "transfer_memory_test"
#include "check.h"

#include "hle/kernel/transfer_memory.h"

#include <string.h>

#define BASE 0x10000u
#define SIZE 0x2000u
#define APPLICATION_LIMIT 32u /* Horizon's, stated independently */

static Transfer_Memory_Pool g_pool;

int main(void) {
  Transfer_Memory_Pool *pool = &g_pool;
  memset(pool, 0xAB, sizeof(*pool));
  transfer_memory_pool_init(pool);
  CHECK(transfer_memory_pool_get(pool, 0) == NULL);
  CHECK(transfer_memory_pool_find(pool, 0, UINT64_MAX) == NULL);

  /* Lowest free slot; bad arguments take none. */
  CHECK(transfer_memory_pool_create(pool, BASE, 0) == TRANSFER_MEMORY_NO_SLOT);
  CHECK(transfer_memory_pool_create(NULL, BASE, SIZE) == TRANSFER_MEMORY_NO_SLOT);
  CHECK(transfer_memory_pool_create(pool, BASE, SIZE) == 0);
  CHECK(transfer_memory_pool_create(pool, BASE + SIZE, SIZE) == 1);
  const Transfer_Memory *first = transfer_memory_pool_get(pool, 0);
  const Transfer_Memory *second = transfer_memory_pool_get(pool, 1);
  CHECK(first && first->base == BASE && first->size == SIZE);
  CHECK(second && second->base == BASE + SIZE);
  CHECK(transfer_memory_pool_get(pool, TRANSFER_MEMORY_POOL_CAPACITY) == NULL);

  /* Both edges, one byte at a time, and a range around everything. */
  CHECK(transfer_memory_pool_find(pool, BASE - 1, 1) == NULL);
  CHECK(transfer_memory_pool_find(pool, BASE - 1, 2) == first);
  CHECK(transfer_memory_pool_find(pool, BASE, 1) == first);
  CHECK(transfer_memory_pool_find(pool, BASE + SIZE - 1, 1) == first);
  CHECK(transfer_memory_pool_find(pool, BASE + SIZE, 1) == second);
  CHECK(transfer_memory_pool_find(pool, BASE + 2 * SIZE - 1, 1) == second);
  CHECK(transfer_memory_pool_find(pool, BASE + 2 * SIZE, 1) == NULL);
  CHECK(transfer_memory_pool_find(pool, 0, BASE * 2) != NULL);

  /* Free: once, then the slot is reused first. */
  CHECK(transfer_memory_pool_free(pool, 0));
  CHECK(!transfer_memory_pool_free(pool, 0));
  CHECK(!transfer_memory_pool_free(pool, TRANSFER_MEMORY_POOL_CAPACITY));
  CHECK(transfer_memory_pool_find(pool, BASE, SIZE) == NULL);
  CHECK(transfer_memory_pool_create(pool, BASE, SIZE) == 0);

  /* Full. */
  for (uint32_t slot = 2; slot < APPLICATION_LIMIT; slot++) {
    CHECK(transfer_memory_pool_create(pool, BASE + (uint64_t)slot * SIZE, SIZE) == slot);
  }
  CHECK(transfer_memory_pool_create(pool, 0, SIZE) == TRANSFER_MEMORY_NO_SLOT);

  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
