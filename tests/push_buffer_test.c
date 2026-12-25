/**
 * core/gpu/push_buffer unit test: GPFIFO entries, and words to method
 * writes, data-driven. Header words are literals, not built from the names
 * in the source.
 */
#define CHECK_NAME "push_buffer_test"
#include "check.h"

#include "gpu/push_buffer.h"

#include <string.h>

static void test_entries(void) {
  Push_Buffer_Segment s = push_buffer_decode_entry(0);
  CHECK(s.gpu_va == 0 && s.word_count == 0 && !s.sync);
  /* libnx: address | flags | count << 42; bit 41 is "not main". */
  s = push_buffer_decode_entry(0x1234567890ull | (uint64_t)1 << 41 | (uint64_t)5 << 42);
  CHECK(s.gpu_va == 0x1234567890ull && s.word_count == 5 && !s.sync);
  s = push_buffer_decode_entry((uint64_t)1 << 63 | (uint64_t)1 << 42 | 0x1003);
  CHECK(s.gpu_va == 0x1000 && s.word_count == 1 && s.sync);
  s = push_buffer_decode_entry(UINT64_MAX);
  CHECK(s.gpu_va == 0xFFFFFFFFFCull && s.word_count == 0x1FFFFF && s.sync);
}

typedef struct Case {
  const char *name;
  uint32_t words[8];
  uint32_t word_count;
  Push_Buffer_Step steps[8]; /* one per word */
  Push_Buffer_Method methods[8];
} Case;

#define N PUSH_BUFFER_STEP_NONE
#define M PUSH_BUFFER_STEP_METHOD
#define E PUSH_BUFFER_STEP_END_SEGMENT
#define X PUSH_BUFFER_STEP_INVALID

static const Case k_cases[] = {
    {"increasing", {0x20034200, 1, 2, 3, 0}, 5, {N, M, M, M, N},
     {{0}, {2, 0x200, 1}, {2, 0x201, 2}, {2, 0x202, 3}}},
    {"non-increasing", {0x6002608C, 0xFFFFFFFF, 0x80000000}, 3, {N, M, M},
     {{0}, {3, 0x08C, 0xFFFFFFFF}, {3, 0x08C, 0x80000000}}},
    {"increase once", {0xA0030E10, 7, 8, 9}, 4, {N, M, M, M},
     {{0}, {0, 0xE10, 7}, {0, 0xE11, 8}, {0, 0xE11, 9}}},
    {"immediate", {0x9FFFE674, 0x80000044}, 2, {M, M}, {{7, 0x674, 0x1FFF}, {0, 0x044, 0}}},
    {"count 0", {0x20000200, 0x60000200, 0xA0000200, 0x80010001}, 4, {N, N, N, M},
     {{0}, {0}, {0}, {0, 1, 1}}},
    {"no-op words", {0, 0, 0x80010001}, 3, {N, N, M}, {{0}, {0}, {0, 1, 1}}},
    /* 2 words to byte offset 0x800, on subchannel 1. */
    {"old increasing", {0x00082800, 1, 2, 0}, 4, {N, M, M, N},
     {{0}, {1, 0x200, 1}, {1, 0x201, 2}}},
    {"old non-increasing", {0x40082804, 1, 2, 0}, 4, {N, M, M, N},
     {{0}, {1, 0x201, 1}, {1, 0x201, 2}}},
    {"GPU masks", {0x0001FFF0, 0x0006FFF0, 0x0007FFF0, 0x80010001}, 4, {N, N, N, M},
     {{0}, {0}, {0}, {0, 1, 1}}},
    {"unknown", {0xC0050001, 0x40050001, 0x80010001}, 3, {X, X, M}, {{0}, {0}, {0, 1, 1}}},
    {"end of segment", {0xE0000000, 0x80010001}, 2, {E, M}, {{0}, {0, 1, 1}}},
    {"data that looks like headers", {0x20020010, 0xE0000000, 0xC0000000, 0}, 4, {N, M, M, N},
     {{0}, {0, 0x10, 0xE0000000}, {0, 0x11, 0xC0000000}}},
    {"past the last register", {0x20020FFF, 1, 2}, 3, {N, M, M},
     {{0}, {0, 0xFFF, 1}, {0, 0, 2}}},
};

static bool same(Push_Buffer_Method a, Push_Buffer_Method b) {
  return a.subchannel == b.subchannel && a.method == b.method && a.value == b.value;
}

static void test_words(void) {
  for (size_t c = 0; c < sizeof k_cases / sizeof k_cases[0]; c++) {
    const Case *test = &k_cases[c];
    Push_Buffer_Parser parser = {0};
    for (uint32_t i = 0; i < test->word_count; i++) {
      const Push_Buffer_Parser before = parser;
      Push_Buffer_Method first = {77, 77, 77}, second = {77, 77, 77};
      const Push_Buffer_Step step = push_buffer_peek(&parser, test->words[i], &first);
      CHECK(push_buffer_peek(&parser, test->words[i], &second) == step && same(first, second));
      CHECK(parser.remaining == before.remaining && parser.method == before.method);
      const Push_Buffer_Method expected =
          test->steps[i] == M ? test->methods[i] : (Push_Buffer_Method){77, 77, 77};
      if (step != test->steps[i] || !same(first, expected)) {
        fprintf(stderr, "%s, word %u: step %d, %u:0x%x = 0x%x\n", test->name, i, (int)step,
                first.subchannel, first.method, first.value);
      }
      CHECK(step == test->steps[i] && same(first, expected));
      push_buffer_accept(&parser, test->words[i]);
    }
    CHECK(parser.remaining == 0);
  }
}

static void test_largest_count(void) {
  Push_Buffer_Parser parser = {0};
  Push_Buffer_Method out;
  push_buffer_accept(&parser, 0x7FFF006D);
  for (uint32_t i = 0; i < 0x1FFF; i++) {
    CHECK(push_buffer_peek(&parser, i, &out) == M && out.method == 0x6D && out.value == i);
    push_buffer_accept(&parser, i);
  }
  CHECK(push_buffer_peek(&parser, 0, &out) == N);
}

int main(void) {
  test_entries();
  test_words();
  test_largest_count();
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
