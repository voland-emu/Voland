/**
 * core/gpu/completion unit test: the ring's layout, order, backpressure,
 * index wraparound, the driver's wake word, and a producer thread.
 */
#define CHECK_NAME "completion_test"
#include "check.h"

#include "common/layout.h"
#include "gpu/completion.h"

#include <string.h>
#if !defined(_WIN32)
#include <pthread.h>
#include <sched.h>
#endif

#define CAPACITY 4096u

/* Offsets as the GPU worker will use them, not completion.h's names. */
static uint32_t *word_at(uint32_t offset) {
  return (uint32_t *)(uintptr_t)(layout_get()->gpu_completion_ring_base + offset);
}
static uint32_t wake_word(void) { return *(uint32_t *)(uintptr_t)layout_get()->control_region_base; }

static void set_indices(uint32_t value) {
  *word_at(0) = value;
  *word_at(4) = value;
}

static bool push(uint32_t id, uint32_t value) {
  return completion_push((Completion_Record){.syncpoint_id = id, .value = value});
}

static void test_layout_and_order(void) {
  Completion_Record out = {77, 88};
  CHECK(!completion_pop(&out) && out.syncpoint_id == 77 && out.value == 88);
  const uint32_t wakes = wake_word();
  CHECK(push(3, 10) && push(4, 20));
  CHECK(wake_word() == wakes + 2u);
  CHECK(*word_at(0) == 2 && *word_at(4) == 0);
  CHECK(*word_at(64) == 3 && *word_at(68) == 10 && *word_at(72) == 4 && *word_at(76) == 20);
  CHECK(completion_pop(&out) && out.syncpoint_id == 3 && out.value == 10);
  CHECK(completion_pop(&out) && out.syncpoint_id == 4 && out.value == 20);
  CHECK(!completion_pop(&out) && !completion_pop(NULL));
  CHECK(*word_at(4) == 2);
}

static void test_full(uint32_t start) {
  set_indices(start);
  for (uint32_t i = 0; i < CAPACITY; i++) {
    CHECK(completion_has_space(CAPACITY - i) && !completion_has_space(CAPACITY - i + 1u));
    CHECK(push(1, i));
  }
  const uint32_t wakes = wake_word();
  CHECK(completion_has_space(0) && !completion_has_space(1) && !push(1, CAPACITY));
  CHECK(!completion_has_space(0xFFFFFFFFu));
  CHECK(wake_word() == wakes && *word_at(0) == start + CAPACITY);
  Completion_Record out;
  CHECK(completion_pop(&out) && out.value == 0);
  CHECK(completion_has_space(1) && push(1, CAPACITY) && !completion_has_space(1));
  for (uint32_t i = 1; i <= CAPACITY; i++) CHECK(completion_pop(&out) && out.value == i);
  CHECK(!completion_pop(&out));
}

#if !defined(_WIN32)
#define STRESS_RECORDS 200000u

static void *producer(void *arg) {
  (void)arg;
  for (uint32_t i = 1; i <= STRESS_RECORDS; i++) {
    while (!push(i, ~i)) sched_yield();
  }
  return NULL;
}

static void test_concurrent(void) {
  set_indices(0xFFFFF000u);
  pthread_t thread;
  CHECK(pthread_create(&thread, NULL, producer, NULL) == 0);
  for (uint32_t i = 1; i <= STRESS_RECORDS;) {
    Completion_Record out;
    if (!completion_pop(&out)) {
      sched_yield();
      continue;
    }
    CHECK(out.syncpoint_id == i && out.value == ~i);
    i++;
  }
  CHECK(pthread_join(thread, NULL) == 0);
}
#endif

int main(void) {
  Completion_Record out;
  CHECK(!push(1, 1) && !completion_has_space(1) && !completion_pop(&out)); /* no layout */
  CHECK_OK(layout_create());
  test_layout_and_order();
  test_full(0);
  test_full(0xFFFFFFF0u);
#if !defined(_WIN32)
  test_concurrent();
#endif
  /* A new layout starts empty, whatever the memory held. */
  set_indices(0x5A5A5A5Au);
  *word_at(0) += 3;
  layout_destroy();
  CHECK_OK(layout_create());
  CHECK(*word_at(0) == 0 && *word_at(4) == 0 && !completion_pop(&out));
  layout_destroy();
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
