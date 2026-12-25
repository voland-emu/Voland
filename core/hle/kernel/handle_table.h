/**
 * Per-process kernel handle table (docs/DESIGN.md §12 "Handle table").
 *
 * A handle is (linear_id << HANDLE_INDEX_BITS) | index, as on Horizon:
 * `index` is the table slot and `linear_id` a 15-bit counter that advances
 * on every add (1..HANDLE_LINEAR_ID_MAX, wrapping, never 0). A slot keeps
 * the linear id it was issued with, so a closed handle whose slot is
 * reused names a different linear id and fails instead of aliasing the
 * new object. The first handle of a fresh table is 0x8000 (linear id 1,
 * slot 0): process.h's PROCESS_MAIN_THREAD_HANDLE, which the emulator
 * issues to the main thread first.
 *
 * Slots are taken lowest-free-first, so handle values are deterministic.
 *
 * The table maps handles to (kind, object index); the objects live in
 * their own fixed pools (thread.h Thread_Pool, ipc.h IPC_Session_Table,
 * event.h Event_Pool, transfer_memory.h Transfer_Memory_Pool,
 * shared_memory.h Shared_Memory_Pool), which own their lifetimes. Pseudo-handles name "the current thread" and
 * "the current process": only the SVC layer knows what those are, so it
 * resolves them before calling in here; this table never stores them and
 * reports them as not found.
 */
#ifndef SWITCH_HLE_KERNEL_HANDLE_TABLE_H
#define SWITCH_HLE_KERNEL_HANDLE_TABLE_H

#include "common/result.h"

#include <stdbool.h>
#include <stdint.h>

#define HANDLE_TABLE_CAPACITY ((uint32_t)1024)
#define HANDLE_INDEX_BITS ((uint32_t)15)
#define HANDLE_INDEX_MASK (((uint32_t)1 << HANDLE_INDEX_BITS) - 1u)
#define HANDLE_LINEAR_ID_MAX ((uint32_t)0x7FFF)
/* Horizon's "no handle"; never issued. */
#define HANDLE_INVALID ((uint32_t)0)
#define HANDLE_PSEUDO_CURRENT_THREAD ((uint32_t)0xFFFF8000)
#define HANDLE_PSEUDO_CURRENT_PROCESS ((uint32_t)0xFFFF8001)

typedef enum Kernel_Object_Kind {
  KERNEL_OBJECT_NONE = 0, /* a free slot; as a lookup filter, any kind */
  KERNEL_OBJECT_THREAD,   /* object = Thread_Pool slot */
  KERNEL_OBJECT_SESSION,  /* object = IPC_Session_Table slot */
  KERNEL_OBJECT_READABLE_EVENT, /* object = Event_Pool slot (event.h) */
  KERNEL_OBJECT_WRITABLE_EVENT, /* object = Event_Pool slot, the other half */
  KERNEL_OBJECT_TRANSFER_MEMORY, /* object = Transfer_Memory_Pool slot */
  KERNEL_OBJECT_SHARED_MEMORY, /* object = Shared_Memory_Pool slot */
  KERNEL_OBJECT_KIND_COUNT,
} Kernel_Object_Kind;

typedef struct Handle_Entry {
  Kernel_Object_Kind kind;
  uint32_t object;
  uint32_t linear_id;
} Handle_Entry;

typedef struct Handle_Table {
  Handle_Entry entries[HANDLE_TABLE_CAPACITY];
  uint32_t count;
  uint32_t next_linear_id; /* the id the next add issues */
} Handle_Table;

/* Empties the table; the next add issues 0x8000. */
void handle_table_init(Handle_Table *table);

/* Issues a handle for (kind, object).
 *   RESULT_INVALID_ARGUMENT NULL; kind NONE or out of range
 *   RESULT_OUT_OF_MEMORY    HANDLE_TABLE_CAPACITY handles open (the SVC
 *                           layer reports Horizon's OutOfHandles) */
Error handle_table_add(Handle_Table *table, Kernel_Object_Kind kind, uint32_t object,
                       uint32_t *out_handle);

/* The object `handle` names, if it is open and of `kind` (KERNEL_OBJECT_NONE
 * accepts any kind). out_kind / out_object may be NULL. False for
 * HANDLE_INVALID, pseudo-handles, stale or closed handles, and a kind
 * mismatch; outputs are untouched then. */
bool handle_table_get(const Handle_Table *table, uint32_t handle, Kernel_Object_Kind kind,
                      Kernel_Object_Kind *out_kind, uint32_t *out_object);

/* Closes `handle` and reports what it named. False (table unchanged) if
 * handle_table_get(table, handle, KERNEL_OBJECT_NONE, ...) would be. */
bool handle_table_remove(Handle_Table *table, uint32_t handle, Kernel_Object_Kind *out_kind,
                         uint32_t *out_object);

#endif /* SWITCH_HLE_KERNEL_HANDLE_TABLE_H */
