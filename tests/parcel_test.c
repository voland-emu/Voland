/**
 * core/hle/services/vi/parcel unit test: parcels as libnx lays them out,
 * and every way one can lie about its size.
 */
#define CHECK_NAME "parcel_test"
#include "check.h"

#include "hle/services/vi/parcel.h"

#include <string.h>

/* Header, then `size` payload bytes at 16. */
static uint32_t wrap(uint8_t *out, const void *payload, uint32_t size) {
  const uint32_t header[4] = {size, 16, 0, 16 + size};
  memcpy(out, header, 16);
  memcpy(out + 16, payload, size);
  return 16 + size;
}

static void test_read(void) {
  /* Token "ab", a word, an object of 5 bytes, a word. */
  static const uint8_t k_payload[] = {0, 1, 0, 0, 2, 0, 0, 0, 'a', 0, 'b', 0, 0, 0, 0, 0,
                                      7, 0, 0, 0, 5, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 0, 0, 0,
                                      9, 0, 0, 0};
  uint8_t data[64];
  const uint32_t size = wrap(data, k_payload, sizeof k_payload);
  Parcel_Reader r = parcel_reader_open(data, size);
  CHECK(!r.failed && parcel_read_interface_token(&r, "ab") && parcel_read_u32(&r) == 7);
  uint32_t object_size = 0;
  const uint8_t *object = parcel_read_object(&r, &object_size);
  CHECK(object && object_size == 5 && object[0] == 1 && object[4] == 5);
  CHECK(parcel_read_u32(&r) == 9 && !r.failed);
  /* The end; and once failed, always failed. */
  CHECK(parcel_read_u32(&r) == 0 && r.failed && parcel_read_bytes(&r, 0) == NULL);

  static const char *const k_wrong[] = {"a", "ac", "abc", "Ab", ""};
  for (size_t i = 0; i < sizeof k_wrong / sizeof k_wrong[0]; i++) {
    r = parcel_reader_open(data, size);
    CHECK(!parcel_read_interface_token(&r, k_wrong[i]));
  }
  /* A high byte, and a missing terminator. */
  data[16 + 9] = 1;
  r = parcel_reader_open(data, size);
  CHECK(!parcel_read_interface_token(&r, "ab"));
  data[16 + 9] = 0;
  data[16 + 12] = 'c';
  r = parcel_reader_open(data, size);
  CHECK(!parcel_read_interface_token(&r, "ab"));
  /* The right name, but the length says it goes on. */
  data[16 + 12] = 0;
  data[16 + 4] = 3;
  r = parcel_reader_open(data, size);
  CHECK(!parcel_read_interface_token(&r, "ab"));

  /* A payload of 5 bytes has no room for the padding of the last three. */
  r = parcel_reader_open(data, wrap(data, "12345", 5));
  CHECK(parcel_read_bytes(&r, 5) == NULL && r.failed);
  r = parcel_reader_open(data, wrap(data, "12345", 5));
  CHECK(parcel_read_bytes(&r, 4) != NULL && parcel_read_bytes(&r, 1) == NULL);
}

static void test_bad_headers(void) {
  uint8_t data[32] = {0};
  CHECK(parcel_reader_open(NULL, 32).failed);
  CHECK(parcel_reader_open(data, 15).failed && !parcel_reader_open(data, 16).failed);
  const struct {
    uint32_t size, offset;
    bool failed;
  } k_cases[] = {{16, 16, false}, {17, 16, true},         {16, 17, true},          {0, 32, false},
                 {0, 33, true},   {0xFFFFFFF0u, 16, true}, {16, 0xFFFFFFF0u, true}, {1, 32, true}};
  for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
    memcpy(data, &k_cases[i].size, 4);
    memcpy(data + 4, &k_cases[i].offset, 4);
    CHECK(parcel_reader_open(data, sizeof data).failed == k_cases[i].failed);
  }
}

static void test_bad_objects(void) {
  /* length, descriptors, then 4 bytes. */
  const struct {
    uint32_t length, descriptors;
    bool ok;
  } k_cases[] = {{4, 0, true},  {1, 0, true},           {5, 0, false},
                 {4, 1, false}, {0xFFFFFFFFu, 0, false}, {0xFFFFFFFDu, 0, false}, {0, 0, true}};
  for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
    const uint32_t payload[3] = {k_cases[i].length, k_cases[i].descriptors, 0x04030201u};
    uint8_t data[64];
    Parcel_Reader r = parcel_reader_open(data, wrap(data, payload, sizeof payload));
    uint32_t size = 77;
    const uint8_t *object = parcel_read_object(&r, &size);
    CHECK((object != NULL) == k_cases[i].ok && r.failed == !k_cases[i].ok);
    CHECK(size == (k_cases[i].ok ? k_cases[i].length : 0));
  }
}

static void test_write(void) {
  static Parcel_Writer w;
  parcel_writer_init(&w);
  parcel_write_u32(&w, 0x11223344u);
  parcel_write_object(&w, "xyz", 3);
  const uint32_t objects = 0xAABBCCDDu;
  CHECK(parcel_writer_finish(&w, &objects, 4) == 16 + 16 + 4);
  static const uint8_t k_expected[] = {16,   0,    0,    0,    16, 0, 0, 0, 4, 0, 0, 0, 32, 0, 0, 0,
                                       0x44, 0x33, 0x22, 0x11, 3,  0, 0, 0, 0, 0, 0, 0,
                                       'x',  'y',  'z',  0,    0xDD, 0xCC, 0xBB, 0xAA};
  CHECK(memcmp(w.data, k_expected, sizeof k_expected) == 0);

  parcel_writer_init(&w);
  CHECK(parcel_writer_finish(&w, NULL, 0) == 16); /* an empty reply */

  /* Exactly full, then one word too many. */
  static uint8_t big[PARCEL_MAX_BYTES];
  parcel_writer_init(&w);
  parcel_write_bytes(&w, big, PARCEL_MAX_BYTES - 16);
  CHECK(!w.failed && parcel_writer_finish(&w, NULL, 0) == PARCEL_MAX_BYTES);
  CHECK(parcel_writer_finish(&w, &objects, 4) == 0);
  parcel_write_u32(&w, 1);
  CHECK(w.failed && w.payload_size == PARCEL_MAX_BYTES - 16 && parcel_writer_finish(&w, NULL, 0) == 0);
  parcel_writer_init(&w);
  parcel_write_bytes(&w, big, 0xFFFFFFFFu);
  CHECK(w.failed && w.payload_size == 0);
}

int main(void) {
  test_read();
  test_bad_headers();
  test_bad_objects();
  test_write();
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
