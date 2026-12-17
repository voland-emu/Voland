/**
 * Per-process kernel handle table. See handle_table.h.
 */
#include "hle/kernel/handle_table.h"

#include <string.h>

#define HANDLE_FIRST_LINEAR_ID ((uint32_t)1)

void handle_table_init(Handle_Table *table) {
  if (!table) return;
  memset(table, 0, sizeof(*table));
  table->next_linear_id = HANDLE_FIRST_LINEAR_ID;
}

static uint32_t take_linear_id(Handle_Table *table) {
  const uint32_t id = table->next_linear_id;
  table->next_linear_id = id >= HANDLE_LINEAR_ID_MAX ? HANDLE_FIRST_LINEAR_ID : id + 1u;
  return id;
}

Error handle_table_add(Handle_Table *table, Kernel_Object_Kind kind, uint32_t object,
                       uint32_t *out_handle) {
  if (!table || !out_handle || kind == KERNEL_OBJECT_NONE || kind >= KERNEL_OBJECT_KIND_COUNT) {
    return ERR(RESULT_INVALID_ARGUMENT, "handle_table_add: NULL argument or bad kind");
  }
  for (uint32_t index = 0; index < HANDLE_TABLE_CAPACITY; index++) {
    Handle_Entry *entry = &table->entries[index];
    if (entry->kind != KERNEL_OBJECT_NONE) continue;
    entry->kind = kind;
    entry->object = object;
    entry->linear_id = take_linear_id(table);
    table->count++;
    *out_handle = (entry->linear_id << HANDLE_INDEX_BITS) | index;
    return OK;
  }
  return ERR(RESULT_OUT_OF_MEMORY, "handle_table_add: every handle is open");
}

/* The open entry `handle` names, or NULL. */
static const Handle_Entry *find(const Handle_Table *table, uint32_t handle) {
  if (!table) return NULL;
  const uint32_t index = handle & HANDLE_INDEX_MASK;
  const uint32_t linear_id = handle >> HANDLE_INDEX_BITS;
  /* Pseudo-handles have bits above the linear id; HANDLE_INVALID has id 0. */
  if (linear_id == 0 || linear_id > HANDLE_LINEAR_ID_MAX || index >= HANDLE_TABLE_CAPACITY) {
    return NULL;
  }
  const Handle_Entry *entry = &table->entries[index];
  if (entry->kind == KERNEL_OBJECT_NONE || entry->linear_id != linear_id) return NULL;
  return entry;
}

bool handle_table_get(const Handle_Table *table, uint32_t handle, Kernel_Object_Kind kind,
                      Kernel_Object_Kind *out_kind, uint32_t *out_object) {
  const Handle_Entry *entry = find(table, handle);
  if (!entry || (kind != KERNEL_OBJECT_NONE && entry->kind != kind)) return false;
  if (out_kind) *out_kind = entry->kind;
  if (out_object) *out_object = entry->object;
  return true;
}

bool handle_table_remove(Handle_Table *table, uint32_t handle, Kernel_Object_Kind *out_kind,
                         uint32_t *out_object) {
  if (!handle_table_get(table, handle, KERNEL_OBJECT_NONE, out_kind, out_object)) return false;
  Handle_Entry *entry = &table->entries[handle & HANDLE_INDEX_MASK];
  /* The linear id stays: a later add into this slot issues a new one. */
  entry->kind = KERNEL_OBJECT_NONE;
  entry->object = 0;
  table->count--;
  return true;
}
