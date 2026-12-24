/**
 * core/hle/kernel/handle_table (DESIGN.md §12): the Horizon handle
 * encoding, lowest-free-first slots, stale-handle detection through the
 * linear id, linear-id wrap, capacity, kind filtering, pseudo-handles.
 */
#include "hle/kernel/handle_table.h"
#include "hle/kernel/process.h"

#include <stdio.h>
#include <stdlib.h>

#define CHECK(cond)                                                               \
  do {                                                                            \
    if (!(cond)) {                                                                \
      fprintf(stderr, "[handle_table_test] FAIL %s:%d: %s\n", __FILE__, __LINE__, \
              #cond);                                                             \
      exit(1);                                                                    \
    }                                                                             \
  } while (0)

static Handle_Table g_table; /* 12 KiB: static, not on the stack */

static uint32_t add(Kernel_Object_Kind kind, uint32_t object) {
  uint32_t handle = HANDLE_INVALID;
  CHECK(handle_table_add(&g_table, kind, object, &handle).code == RESULT_OK);
  return handle;
}

static void test_encoding(void) {
  handle_table_init(&g_table);
  /* The first handle is the main thread's (process.h). */
  const uint32_t first = add(KERNEL_OBJECT_THREAD, 7);
  CHECK(first == PROCESS_MAIN_THREAD_HANDLE);
  CHECK(first == 0x8000u);
  /* Next: linear id 2, slot 1. */
  const uint32_t second = add(KERNEL_OBJECT_SESSION, 3);
  CHECK(second == ((2u << 15) | 1u));
  CHECK(g_table.count == 2);

  Kernel_Object_Kind kind = KERNEL_OBJECT_NONE;
  uint32_t object = 0;
  CHECK(handle_table_get(&g_table, first, KERNEL_OBJECT_THREAD, &kind, &object));
  CHECK(kind == KERNEL_OBJECT_THREAD && object == 7);
  CHECK(handle_table_get(&g_table, second, KERNEL_OBJECT_NONE, &kind, &object));
  CHECK(kind == KERNEL_OBJECT_SESSION && object == 3);
  CHECK(handle_table_get(&g_table, second, KERNEL_OBJECT_SESSION, NULL, NULL));
  /* Kind mismatch: not found, outputs untouched. */
  object = 99;
  CHECK(!handle_table_get(&g_table, second, KERNEL_OBJECT_THREAD, NULL, &object));
  CHECK(object == 99);
}

static void test_invalid_and_pseudo(void) {
  handle_table_init(&g_table);
  (void)add(KERNEL_OBJECT_THREAD, 0);
  CHECK(!handle_table_get(&g_table, HANDLE_INVALID, KERNEL_OBJECT_NONE, NULL, NULL));
  CHECK(!handle_table_get(&g_table, HANDLE_PSEUDO_CURRENT_THREAD, KERNEL_OBJECT_NONE, NULL, NULL));
  CHECK(!handle_table_get(&g_table, HANDLE_PSEUDO_CURRENT_PROCESS, KERNEL_OBJECT_NONE, NULL, NULL));
  CHECK(!handle_table_remove(&g_table, HANDLE_PSEUDO_CURRENT_THREAD, NULL, NULL));
  /* Slot 0 with the wrong linear id, and an index past the table. */
  CHECK(!handle_table_get(&g_table, (2u << 15) | 0u, KERNEL_OBJECT_NONE, NULL, NULL));
  CHECK(!handle_table_get(&g_table, (1u << 15) | HANDLE_TABLE_CAPACITY, KERNEL_OBJECT_NONE, NULL, NULL));
  /* Bad arguments. */
  uint32_t handle = 0;
  CHECK(handle_table_add(&g_table, KERNEL_OBJECT_NONE, 0, &handle).code == RESULT_INVALID_ARGUMENT);
  CHECK(handle_table_add(&g_table, KERNEL_OBJECT_KIND_COUNT, 0, &handle).code == RESULT_INVALID_ARGUMENT);
  CHECK(handle_table_add(NULL, KERNEL_OBJECT_THREAD, 0, &handle).code == RESULT_INVALID_ARGUMENT);
  CHECK(handle_table_add(&g_table, KERNEL_OBJECT_THREAD, 0, NULL).code == RESULT_INVALID_ARGUMENT);
}

/* Transfer memory is a kind of its own: no other filter finds it. */
static void test_transfer_memory_kind(void) {
  handle_table_init(&g_table);
  const uint32_t handle = add(KERNEL_OBJECT_TRANSFER_MEMORY, 5);
  uint32_t object = 0;
  CHECK(!handle_table_get(&g_table, handle, KERNEL_OBJECT_WRITABLE_EVENT, NULL, NULL));
  CHECK(!handle_table_get(&g_table, handle, KERNEL_OBJECT_THREAD, NULL, NULL));
  CHECK(handle_table_get(&g_table, handle, KERNEL_OBJECT_TRANSFER_MEMORY, NULL, &object));
  CHECK(object == 5);
}

static void test_stale_handle(void) {
  handle_table_init(&g_table);
  const uint32_t a = add(KERNEL_OBJECT_THREAD, 1);
  Kernel_Object_Kind kind = KERNEL_OBJECT_NONE;
  uint32_t object = 0;
  CHECK(handle_table_remove(&g_table, a, &kind, &object));
  CHECK(kind == KERNEL_OBJECT_THREAD && object == 1 && g_table.count == 0);
  CHECK(!handle_table_remove(&g_table, a, NULL, NULL)); /* already closed */
  /* The slot is reused with a new linear id: the old handle stays dead. */
  const uint32_t b = add(KERNEL_OBJECT_SESSION, 2);
  CHECK((b & HANDLE_INDEX_MASK) == (a & HANDLE_INDEX_MASK));
  CHECK(b != a);
  CHECK(!handle_table_get(&g_table, a, KERNEL_OBJECT_NONE, NULL, NULL));
  CHECK(handle_table_get(&g_table, b, KERNEL_OBJECT_SESSION, NULL, NULL));
}

static void test_lowest_free_slot(void) {
  handle_table_init(&g_table);
  const uint32_t a = add(KERNEL_OBJECT_THREAD, 0);
  const uint32_t b = add(KERNEL_OBJECT_THREAD, 1);
  (void)add(KERNEL_OBJECT_THREAD, 2);
  CHECK(handle_table_remove(&g_table, b, NULL, NULL));
  CHECK(handle_table_remove(&g_table, a, NULL, NULL));
  CHECK((add(KERNEL_OBJECT_THREAD, 3) & HANDLE_INDEX_MASK) == 0);
  CHECK((add(KERNEL_OBJECT_THREAD, 4) & HANDLE_INDEX_MASK) == 1);
}

static void test_linear_id_wraps_past_zero(void) {
  handle_table_init(&g_table);
  g_table.next_linear_id = HANDLE_LINEAR_ID_MAX;
  const uint32_t last = add(KERNEL_OBJECT_THREAD, 0);
  CHECK(last >> HANDLE_INDEX_BITS == HANDLE_LINEAR_ID_MAX);
  CHECK(handle_table_get(&g_table, last, KERNEL_OBJECT_THREAD, NULL, NULL));
  const uint32_t wrapped = add(KERNEL_OBJECT_THREAD, 1);
  CHECK(wrapped >> HANDLE_INDEX_BITS == 1u); /* never 0: that would be HANDLE_INVALID's id */
}

static void test_capacity(void) {
  handle_table_init(&g_table);
  for (uint32_t i = 0; i < HANDLE_TABLE_CAPACITY; i++) (void)add(KERNEL_OBJECT_SESSION, i);
  CHECK(g_table.count == HANDLE_TABLE_CAPACITY);
  uint32_t handle = 0;
  CHECK(handle_table_add(&g_table, KERNEL_OBJECT_SESSION, 0, &handle).code == RESULT_OUT_OF_MEMORY);
  /* The last slot is addressable and its object intact. */
  const uint32_t last = (HANDLE_TABLE_CAPACITY << HANDLE_INDEX_BITS) | (HANDLE_TABLE_CAPACITY - 1u);
  uint32_t object = 0;
  CHECK(handle_table_get(&g_table, last, KERNEL_OBJECT_SESSION, NULL, &object));
  CHECK(object == HANDLE_TABLE_CAPACITY - 1u);
}

int main(void) {
  test_encoding();
  test_invalid_and_pseudo();
  test_transfer_memory_kind();
  test_stale_handle();
  test_lowest_free_slot();
  test_linear_id_wraps_past_zero();
  test_capacity();
  puts("[handle_table_test] passed");
  return 0;
}
