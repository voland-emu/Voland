#include "hle/services/nvdrv/syncpoint.h"

#include <string.h>

/* a is at or past b, on a counter that wraps. */
static bool at_or_past(uint32_t a, uint32_t b) { return (int32_t)(a - b) >= 0; }

void syncpoint_table_init(Syncpoint_Table *table) { memset(table, 0, sizeof(*table)); }

uint32_t syncpoint_allocate(Syncpoint_Table *table) {
  for (uint32_t id = SYNCPOINT_NONE + 1u; id < SYNCPOINT_COUNT; id++) {
    if (table->points[id].allocated) continue;
    table->points[id].allocated = true;
    return id;
  }
  return SYNCPOINT_NONE;
}

void syncpoint_release(Syncpoint_Table *table, uint32_t id) {
  if (syncpoint_id_valid(id)) table->points[id].allocated = false;
}

bool syncpoint_reached(const Syncpoint_Table *table, uint32_t id, uint32_t threshold) {
  return at_or_past(table->points[id].value, threshold);
}

uint32_t syncpoint_reserve(Syncpoint_Table *table, uint32_t id, uint32_t increments) {
  table->points[id].max += increments;
  return table->points[id].max;
}

bool syncpoint_advance(Syncpoint_Table *table, uint32_t id, uint32_t value) {
  Syncpoint *point = &table->points[id];
  if (at_or_past(point->value, value)) return false;
  point->value = value;
  if (!at_or_past(point->max, value)) point->max = value;
  return true;
}

void syncpoint_increment(Syncpoint_Table *table, uint32_t id) {
  (void)syncpoint_advance(table, id, table->points[id].value + 1u);
}
