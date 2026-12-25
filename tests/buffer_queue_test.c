/**
 * core/hle/services/vi/buffer_queue unit test: slot states and every call
 * in each wrong one, the order slots are handed out and shown in, the
 * buffers a client may send.
 */
#define CHECK_NAME "buffer_queue_test"
#include "check.h"

#include "hle/services/vi/buffer_queue.h"

#include <string.h>

#define WORDS (10 + 81) /* what libnx sends */
#define CPU_API 2

static Buffer_Queue g_q;

static void build(uint32_t words[WORDS], uint32_t nvmap_id) {
  memset(words, 0, WORDS * 4);
  const uint32_t header[10] = {0x47424652u, 64, 32, 64, 1, 0, 42, 0, 0, 81};
  memcpy(words, header, sizeof header);
  words[11] = nvmap_id;
  words[13] = 0xDAFFCAFFu;
  words[21] = 1; /* planes */
}

static Binder_Status set(uint32_t slot, uint32_t nvmap_id) {
  uint32_t words[WORDS];
  build(words, nvmap_id);
  return buffer_queue_set_buffer(&g_q, slot, (const uint8_t *)words, sizeof words);
}

/* Connected, with buffers 100, 101, ... in the first `count` slots. */
static void setup(uint32_t count) {
  buffer_queue_init(&g_q, 1280, 720);
  Buffer_Queue_Output out;
  CHECK(buffer_queue_connect(&g_q, CPU_API, &out) == 0);
  for (uint32_t i = 0; i < count; i++) CHECK(set(i, 100 + i) == 0);
}

static uint32_t dequeue(void) {
  uint32_t slot = 999;
  CHECK(buffer_queue_dequeue(&g_q, &slot) == 0);
  CHECK(buffer_queue_request(&g_q, slot) == 0);
  return slot;
}

static Binder_Status queue(uint32_t slot) {
  const Buffer_Queue_Input input = {.swap_interval = 1};
  Buffer_Queue_Output out;
  return buffer_queue_queue(&g_q, slot, &input, &out);
}

static uint32_t front(void) {
  const Buffer_Slot *slot = buffer_queue_front(&g_q);
  return slot ? slot->native.nvmap_id : 0;
}

static void test_connect(void) {
  buffer_queue_init(&g_q, 1280, 720);
  Buffer_Queue_Output out;
  uint32_t slot;
  CHECK(set(0, 100) == 0); /* before connecting, too */
  CHECK(buffer_queue_dequeue(&g_q, &slot) == -19 && !buffer_queue_can_dequeue(&g_q));
  CHECK(buffer_queue_disconnect(&g_q, CPU_API) == -22);
  CHECK(buffer_queue_connect(&g_q, 0, &out) == -22 && buffer_queue_connect(&g_q, 5, &out) == -22);
  CHECK(buffer_queue_disconnect(&g_q, 0) == -22);
  CHECK(buffer_queue_connect(&g_q, 4, &out) == 0);
  CHECK(out.width == 1280 && out.height == 720 && out.transform_hint == 0 && out.pending_count == 0);
  CHECK(buffer_queue_can_dequeue(&g_q));
  CHECK(buffer_queue_connect(&g_q, 4, &out) == -22);
  CHECK(buffer_queue_disconnect(&g_q, 1) == -22 && buffer_queue_can_dequeue(&g_q));
  CHECK(buffer_queue_disconnect(&g_q, 4) == 0 && !buffer_queue_can_dequeue(&g_q));
  CHECK(buffer_queue_connect(&g_q, 1, &out) == 0);
}

static void test_wrong_states(void) {
  setup(1);
  uint32_t slot;
  /* EMPTY, out of range. */
  const uint32_t k_none[] = {1, 63, 64, 0xFFFFFFFFu};
  for (size_t i = 0; i < 4; i++) {
    CHECK(buffer_queue_request(&g_q, k_none[i]) == -22 && queue(k_none[i]) == -22);
    buffer_queue_cancel(&g_q, k_none[i]);
    CHECK(!buffer_queue_clear_slot(&g_q, k_none[i], &slot));
  }
  CHECK(set(64, 1) == -22 && set(63, 1) == 0 && buffer_queue_clear_slot(&g_q, 63, &slot));
  CHECK(slot == 1);
  /* FREE. */
  CHECK(buffer_queue_request(&g_q, 0) == -22 && queue(0) == -22);
  CHECK(set(0, 200) == 0 && g_q.slots[0].native.nvmap_id == 200); /* replaced */
  /* DEQUEUED, not requested. */
  CHECK(buffer_queue_dequeue(&g_q, &slot) == 0 && slot == 0);
  CHECK(!buffer_queue_can_dequeue(&g_q) && buffer_queue_dequeue(&g_q, &slot) == -11);
  CHECK(queue(0) == -22 && set(0, 300) == -22 && g_q.slots[0].native.nvmap_id == 200);
  CHECK(buffer_queue_request(&g_q, 0) == 0 && queue(0) == 0);
  /* QUEUED. */
  CHECK(buffer_queue_request(&g_q, 0) == -22 && queue(0) == -22 && set(0, 300) == -22);
  buffer_queue_cancel(&g_q, 0);
  CHECK(front() == 200 && buffer_queue_dequeue(&g_q, &slot) == -11);
  buffer_queue_pop(&g_q);
  CHECK(front() == 0 && buffer_queue_can_dequeue(&g_q));
  buffer_queue_pop(&g_q); /* empty */
  CHECK(g_q.fifo_count == 0);
  /* Requested once is enough, until the slot gets another buffer. */
  CHECK(buffer_queue_dequeue(&g_q, &slot) == 0 && queue(slot) == 0);
  buffer_queue_pop(&g_q);
  CHECK(set(0, 400) == 0 && buffer_queue_dequeue(&g_q, &slot) == 0 && queue(slot) == -22);
}

static void test_order(void) {
  setup(3);
  CHECK(dequeue() == 0 && dequeue() == 1 && dequeue() == 2);
  CHECK(queue(1) == 0 && queue(2) == 0 && queue(0) == 0);
  CHECK(front() == 101);
  buffer_queue_pop(&g_q);
  CHECK(front() == 102);
  buffer_queue_pop(&g_q);
  buffer_queue_pop(&g_q);
  /* Longest unused first. */
  CHECK(dequeue() == 1 && dequeue() == 2 && dequeue() == 0);
  CHECK(queue(0) == 0 && queue(2) == 0);
  buffer_queue_pop(&g_q);
  buffer_queue_pop(&g_q);
  /* Cancelled: first again, before older ones. */
  CHECK(dequeue() == 0);
  buffer_queue_cancel(&g_q, 0);
  buffer_queue_cancel(&g_q, 1);
  CHECK(dequeue() == 0 && dequeue() == 1 && dequeue() == 2);

  /* A queued slot cleared from the middle, then the ends. */
  setup(4);
  for (uint32_t i = 0; i < 4; i++) CHECK(queue(dequeue()) == 0);
  uint32_t id = 0;
  CHECK(buffer_queue_clear_slot(&g_q, 1, &id) && id == 101 && g_q.fifo_count == 3);
  CHECK(buffer_queue_clear_slot(&g_q, 0, &id) && id == 100 && front() == 102);
  buffer_queue_pop(&g_q);
  CHECK(front() == 103 && buffer_queue_clear_slot(&g_q, 3, &id) && id == 103 && front() == 0);

  /* Every slot at once. */
  setup(64);
  for (uint32_t i = 0; i < 64; i++) CHECK(queue(dequeue()) == 0);
  CHECK(g_q.fifo_count == 64 && !buffer_queue_can_dequeue(&g_q));
  for (uint32_t i = 0; i < 64; i++) {
    CHECK(front() == 100 + i);
    buffer_queue_pop(&g_q);
  }
}

static void test_bad_buffers(void) {
  const struct {
    uint32_t word, value;
  } k_bad[] = {{0, 0},  {8, 1},  {9, 78}, {9, 80}, {9, 82}, {9, 0x81}, {9, 0x40000051u},
               {13, 0}, {21, 0}, {21, 2}};
  for (size_t i = 0; i < sizeof k_bad / sizeof k_bad[0]; i++) {
    setup(1);
    uint32_t words[WORDS];
    build(words, 7);
    words[k_bad[i].word] = k_bad[i].value;
    CHECK(buffer_queue_set_buffer(&g_q, 0, (const uint8_t *)words, sizeof words) == -22);
    CHECK(g_q.slots[0].native.nvmap_id == 100 && g_q.slots[0].state == BUFFER_SLOT_FREE);
  }
  uint32_t words[10 + 0x81];
  memset(words, 0, sizeof words);
  build(words, 7);
  setup(0);
  CHECK(buffer_queue_set_buffer(&g_q, 0, (const uint8_t *)words, 39) == -22);
  CHECK(buffer_queue_set_buffer(&g_q, 0, (const uint8_t *)words, 0) == -22);
  CHECK(buffer_queue_set_buffer(&g_q, 0, (const uint8_t *)words, 4 * WORDS - 1) == -22);
  /* The smallest that holds a plane, and the largest allowed. */
  words[9] = 79;
  CHECK(buffer_queue_set_buffer(&g_q, 0, (const uint8_t *)words, 4 * (10 + 79)) == 0);
  words[9] = 78;
  CHECK(buffer_queue_set_buffer(&g_q, 0, (const uint8_t *)words, 4 * (10 + 78)) == -22);
  words[9] = 0x80;
  CHECK(buffer_queue_set_buffer(&g_q, 1, (const uint8_t *)words, 4 * (10 + 0x80)) == 0);
  CHECK(g_q.slots[1].object_size == 4 * (10 + 0x80));
  words[9] = 0x81;
  CHECK(buffer_queue_set_buffer(&g_q, 2, (const uint8_t *)words, 4 * (10 + 0x81)) == -22);
}

static void test_inputs(void) {
  /* The buffer is 64x32. */
  const struct {
    Buffer_Queue_Rect crop;
    uint32_t fences;
    bool ok;
  } k_cases[] = {{{0, 0, 0, 0}, 0, true},     {{0, 0, 64, 32}, 4, true},   {{63, 31, 64, 32}, 1, true},
                 {{0, 0, 65, 32}, 0, false},  {{0, 0, 64, 33}, 0, false},  {{-1, 0, 64, 32}, 0, false},
                 {{0, -1, 64, 32}, 0, false}, {{5, 0, 5, 32}, 0, false},   {{0, 5, 64, 5}, 0, false},
                 {{6, 0, 5, 32}, 0, false},   {{0, 6, 64, 5}, 0, false},   {{0, 0, 0, 32}, 0, false},
                 {{0, 0, 64, 0}, 0, false},   {{0, 0, 0, 0}, 5, false}};
  for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
    setup(1);
    const uint32_t slot = dequeue();
    const Buffer_Queue_Input input = {.crop = k_cases[i].crop,
                                      .sticky_transform = 3,
                                      .fence = {.count = k_cases[i].fences}};
    Buffer_Queue_Output out = {0};
    CHECK(buffer_queue_queue(&g_q, slot, &input, &out) == (k_cases[i].ok ? 0 : -22));
    CHECK(out.width == 1280 && out.height == 720 && out.pending_count == (k_cases[i].ok ? 1u : 0u));
    CHECK(g_q.slots[0].state == (k_cases[i].ok ? BUFFER_SLOT_QUEUED : BUFFER_SLOT_DEQUEUED));
    CHECK(g_q.sticky_transform == (k_cases[i].ok ? 3u : 0u));
  }
}

static void test_query(void) {
  setup(2);
  const struct {
    uint32_t what, value;
  } k_known[] = {{0, 1280}, {1, 720}, {2, 1}, {3, 1}, {9, 0}, {10, 0}, {11, 0}};
  uint32_t value = 0;
  for (size_t i = 0; i < sizeof k_known / sizeof k_known[0]; i++) {
    CHECK(buffer_queue_query(&g_q, k_known[i].what, &value) == 0 && value == k_known[i].value);
  }
  value = 5;
  CHECK(buffer_queue_query(&g_q, 4, &value) == -22 && value == 0);
  CHECK(buffer_queue_query(&g_q, 12, &value) == -22);
  CHECK(queue(dequeue()) == 0);
  CHECK(buffer_queue_query(&g_q, 9, &value) == 0 && value == 0);
  CHECK(queue(dequeue()) == 0);
  CHECK(buffer_queue_query(&g_q, 9, &value) == 0 && value == 1);
}

int main(void) {
  test_connect();
  test_wrong_states();
  test_order();
  test_bad_buffers();
  test_inputs();
  test_query();
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
