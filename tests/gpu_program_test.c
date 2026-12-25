/**
 * tests/gpu_program.txt must be what gpu_program.h builds: the browser test
 * (platform/web/e2e/gpu.spec.ts) reads the program from there. With --write
 * it is written anew.
 *
 * The text: "size N", then "offset hex" for every 32 bytes that are not all 0.
 */
#define CHECK_NAME "gpu_program_test"
#include "check.h"

#include "gpu_program.h"

#define LINE_BYTES 32u
#define OFFSET_CHARS 6 /* five digits and a space */
#define TEXT_CAPACITY 0x20000u

static char g_expected[TEXT_CAPACITY];
static char g_actual[TEXT_CAPACITY];

static size_t add_line(size_t used, const uint8_t *bytes, size_t offset) {
  static const char k_digits[] = "0123456789abcdef";
  char line[OFFSET_CHARS + 2u * LINE_BYTES + 2u];
  CHECK(snprintf(line, sizeof line, "%05x ", (unsigned)offset) == OFFSET_CHARS);
  char *at = line + OFFSET_CHARS;
  for (uint32_t i = 0; i < LINE_BYTES; i++) {
    *at++ = k_digits[bytes[i] >> 4];
    *at++ = k_digits[bytes[i] & 0xFu];
  }
  *at++ = '\n';
  const size_t size = (size_t)(at - line);
  CHECK(size < TEXT_CAPACITY - used);
  memcpy(g_expected + used, line, size);
  return used + size;
}

int main(int argc, char **argv) {
  static const uint8_t k_zero[LINE_BYTES];
  Fixture_Buffer image;
  build_gpu_program(&image);
  CHECK(image.size % LINE_BYTES == 0);
  size_t used = (size_t)snprintf(g_expected, TEXT_CAPACITY, "size %u\n", (unsigned)image.size);
  for (size_t at = 0; at < image.size; at += LINE_BYTES) {
    if (memcmp(image.bytes + at, k_zero, LINE_BYTES) != 0) {
      used = add_line(used, image.bytes + at, at);
    }
  }
  fixture_buffer_free(&image);

  if (argc == 2 && strcmp(argv[1], "--write") == 0) {
    FILE *file = fopen(GPU_PROGRAM_TEXT, "w");
    CHECK(file != NULL && fwrite(g_expected, 1, used, file) == used && fclose(file) == 0);
    return 0;
  }
  FILE *file = fopen(GPU_PROGRAM_TEXT, "r"); /* as text: a checkout may have changed line ends */
  CHECK(file != NULL);
  const size_t size = fread(g_actual, 1, TEXT_CAPACITY - 1, file);
  CHECK(fclose(file) == 0);
  if (size != used || memcmp(g_actual, g_expected, used) != 0) {
    fprintf(stderr, "gpu_program.txt is out of date: run gpu_program_test --write\n");
    return 1;
  }
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
