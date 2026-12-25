/* platform/cli/file_source.h over real files. */
#if !defined(_WIN32)
#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L /* fseeko */
#endif
#define CHECK_NAME "file_source_test"
#include "check.h"

#include "file_source.h"

#include <string.h>

#define PATH "file_source_test.bin"
#define SIZE 10000u

static void write_file(const void *data, size_t size) {
  FILE *file = fopen(PATH, "wb");
  CHECK(file != NULL);
  CHECK(fwrite(data, 1, size, file) == size && fclose(file) == 0);
}

static void test_reads(void) {
  static uint8_t data[SIZE];
  static uint8_t got[SIZE];
  for (uint32_t i = 0; i < SIZE; i++) data[i] = (uint8_t)(i * 13 + i / 256); /* has 0x0D, 0x0A, 0x1A */
  write_file(data, SIZE);
  File_Source file;
  CHECK_OK(file_source_open(&file, PATH));
  CHECK(file.source.size == SIZE);
  CHECK_OK(byte_source_read(&file.source, SIZE - 7, got, 7));
  CHECK(memcmp(got, data + SIZE - 7, 7) == 0);
  CHECK_OK(byte_source_read(&file.source, 0, got, 16));
  CHECK(memcmp(got, data, 16) == 0);
  CHECK_OK(byte_source_read(&file.source, 5000, got, 100));
  CHECK(memcmp(got, data + 5000, 100) == 0);
  CHECK_OK(byte_source_read(&file.source, 0, got, SIZE));
  CHECK(memcmp(got, data, SIZE) == 0);
  CHECK(!error_is_ok(byte_source_read(&file.source, SIZE - 7, got, 8)));
  CHECK(!error_is_ok(byte_source_read(&file.source, SIZE, got, 1)));
  /* The callback itself reports a short read: a file cut while open. */
  CHECK_CODE(file.source.read(file.source.user, SIZE - 1, got, 2), RESULT_IO_ERROR);
  CHECK_OK(byte_source_read(&file.source, 1, got, 3)); /* and recovers */
  CHECK(memcmp(got, data + 1, 3) == 0);
  file_source_close(&file);
  CHECK(file.file == NULL);
  file_source_close(&file);
  file_source_close(NULL);
}

static void test_refusals(void) {
  File_Source file;
  CHECK_CODE(file_source_open(&file, "no-such-file.nro"), RESULT_NOT_FOUND);
  CHECK(file.file == NULL);
  write_file("", 0);
  CHECK_CODE(file_source_open(&file, PATH), RESULT_INVALID_ARGUMENT);
  CHECK(file.file == NULL);
  /* POSIX opens a folder and Windows does not; both refuse it. */
  const Error folder = file_source_open(&file, ".");
  CHECK(folder.code == RESULT_INVALID_ARGUMENT || folder.code == RESULT_NOT_FOUND);
  CHECK(file.file == NULL);
}

/* Offsets past 32 bits. Not on Windows, where the hole would be written out. */
static void test_large(void) {
#if !defined(_WIN32)
  const uint64_t end = ((uint64_t)5 << 30) + 3;
  FILE *out = fopen(PATH, "wb");
  CHECK(out != NULL);
  if (fseeko(out, (off_t)(end - 4), SEEK_SET) != 0 || fwrite("tail", 1, 4, out) != 4 ||
      fclose(out) != 0) {
    printf("[" CHECK_NAME "] no sparse files here; large offsets skipped\n");
    return;
  }
  File_Source file;
  CHECK_OK(file_source_open(&file, PATH));
  CHECK(file.source.size == end);
  char got[4];
  CHECK_OK(byte_source_read(&file.source, end - 4, got, 4));
  CHECK(memcmp(got, "tail", 4) == 0);
  CHECK_OK(byte_source_read(&file.source, end - 4 - ((uint64_t)1 << 32), got, 4));
  CHECK(memcmp(got, "\0\0\0\0", 4) == 0);
  file_source_close(&file);
#endif
}

int main(void) {
  test_reads();
  test_refusals();
  test_large();
  CHECK(remove(PATH) == 0);
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
