/**
 * core/hle/services/nvdrv/syncpoint unit test: fences across the 2^32
 * wrap, counts that never go back, allocation.
 */
#define CHECK_NAME "syncpoint_test"
#include "check.h"

#include "hle/services/nvdrv/syncpoint.h"

#include <string.h>

static Syncpoint_Table g_table;

static void test_reserve_and_advance(uint32_t start) {
  Syncpoint_Table *t = &g_table;
  syncpoint_table_init(t);
  t->points[5].value = start;
  t->points[5].max = start;
  CHECK(syncpoint_reached(t, 5, start));
  CHECK(!syncpoint_reached(t, 5, start + 1u));
  CHECK(syncpoint_reserve(t, 5, 2) == start + 2u);
  CHECK(syncpoint_reserve(t, 5, 1) == start + 3u);
  CHECK(syncpoint_reserve(t, 5, 0) == start + 3u);
  CHECK(t->points[5].value == start); /* submitting completes nothing */

  CHECK(syncpoint_advance(t, 5, start + 2u));
  CHECK(syncpoint_reached(t, 5, start + 2u) && !syncpoint_reached(t, 5, start + 3u));
  CHECK(!syncpoint_advance(t, 5, start + 2u)); /* no news */
  CHECK(!syncpoint_advance(t, 5, start + 1u)); /* older */
  CHECK(t->points[5].value == start + 2u && t->points[5].max == start + 3u);

  /* The CPU increments past what was submitted: max follows, once. */
  syncpoint_increment(t, 5);
  CHECK(t->points[5].value == start + 3u && t->points[5].max == start + 3u);
  syncpoint_increment(t, 5);
  CHECK(t->points[5].value == start + 4u && t->points[5].max == start + 4u);
  /* Others are untouched. */
  CHECK(t->points[4].value == 0 && t->points[6].value == 0);
}

static void test_allocation(void) {
  Syncpoint_Table *t = &g_table;
  memset(t, 0xAB, sizeof(*t));
  syncpoint_table_init(t);
  CHECK(syncpoint_reached(t, SYNCPOINT_NONE, 0)); /* a zero-filled fence */
  for (uint32_t id = 1; id < 192; id++) CHECK(syncpoint_allocate(t) == id);
  CHECK(syncpoint_allocate(t) == SYNCPOINT_NONE);

  CHECK(syncpoint_reserve(t, 7, 9) == 9);
  CHECK(syncpoint_advance(t, 7, 4));
  syncpoint_release(t, 7);
  syncpoint_release(t, 7);
  syncpoint_release(t, 192); /* out of range: ignored */
  CHECK(syncpoint_allocate(t) == 7);
  CHECK(t->points[7].value == 4 && t->points[7].max == 9); /* counts carry on */
  CHECK(syncpoint_allocate(t) == SYNCPOINT_NONE);
  CHECK(syncpoint_id_valid(0) && syncpoint_id_valid(191) && !syncpoint_id_valid(192));
}

int main(void) {
  test_reserve_and_advance(0);
  test_reserve_and_advance(0x7FFFFFFEu);
  test_reserve_and_advance(0xFFFFFFFEu);
  test_allocation();
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
