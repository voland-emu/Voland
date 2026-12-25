/* platform/cli/frame_image.h: SHA-256 against published examples, and the
 * canonical image as hash and as file. */
#define CHECK_NAME "frame_image_test"
#include "check.h"

#include "frame_image.h"

#include <string.h>

#define DUMP_PATH "frame_image_test.ppm"
#define MILLION 1000000u

static void expect_hash(const void *data, size_t size, const char *expected) {
  const Frame_Hash hash = frame_hash_bytes(data, size);
  char text[FRAME_HASH_HEX_BYTES];
  frame_hash_format(&hash, text);
  CHECK(strcmp(text, expected) == 0);
}

static void test_sha256(void) {
  /* The FIPS 180-4 example messages. */
  expect_hash("", 0, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  expect_hash(NULL, 0, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  expect_hash("abc", 3, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  expect_hash("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 56,
              "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
  uint8_t *million = malloc(MILLION);
  CHECK(million != NULL);
  memset(million, 'a', MILLION);
  expect_hash(million, MILLION, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
  /* 'a' repeated, around the padding boundaries. Computed with Python's hashlib. */
  expect_hash(million, 55, "9f4390f8d30c2dd92ec9f095b65e2b9ae9b0a925a5258e241c9f1e910f734318");
  expect_hash(million, 56, "b35439a4ac6f0948b6d6f9e3c6af0f5f590ce20f1bde7090ef7970686ec6738a");
  expect_hash(million, 63, "7d3e74a05d7db15bce4ad9ec0658ea98e3f06eeecf16b4c6fff2da457ddc2f34");
  expect_hash(million, 64, "ffe054fe7ae0cb6dc65c3af9b61d5209f439851db43d0ba5997337df154668eb");
  expect_hash(million, 65, "635361c48bb9eab14198e76ea8ab7f1a41685d6ad62aa9146d301d4f17eb0ae0");
  free(million);
}

static Frame_Hash hash_of_file(const char *path, size_t *size) {
  static uint8_t bytes[8192 * 4];
  FILE *file = fopen(path, "rb");
  CHECK(file != NULL);
  *size = fread(bytes, 1, sizeof bytes, file);
  CHECK(feof(file) && fclose(file) == 0);
  return frame_hash_bytes(bytes, *size);
}

static void test_image(void) {
  static uint8_t pixels[100 * 100 * FRAME_IMAGE_BYTES_PER_PIXEL];
  for (size_t i = 0; i < sizeof pixels; i++) pixels[i] = (uint8_t)(i * 7 + i / 251);

  /* The file is the canonical image, and its hash is the image's. 100x100
   * crosses the writer's internal chunk size. */
  Frame_Image image = {.width = 100, .height = 100, .pixels = pixels};
  CHECK_OK(frame_image_write_ppm(&image, DUMP_PATH));
  size_t size = 0;
  const Frame_Hash from_file = hash_of_file(DUMP_PATH, &size);
  const Frame_Hash hash = frame_image_hash(&image);
  CHECK(size == strlen("P6\n100 100\n255\n") + 100 * 100 * 3);
  CHECK(frame_hash_equal(&hash, &from_file));

  /* Byte for byte, by hand. */
  const uint8_t two[] = {1, 2, 3, 99, 4, 5, 6, 98};
  const char expected[] = "P6\n2 1\n255\n\1\2\3\4\5\6";
  const Frame_Hash by_hand = frame_hash_bytes(expected, sizeof expected - 1);
  image = (Frame_Image){.width = 2, .height = 1, .pixels = two};
  const Frame_Hash small = frame_image_hash(&image);
  CHECK(frame_hash_equal(&small, &by_hand));

  /* Alpha does not count; a colour byte and the shape do. */
  image = (Frame_Image){.width = 2, .height = 3, .pixels = pixels};
  const Frame_Hash before = frame_image_hash(&image);
  pixels[3] ^= 0xFF;
  Frame_Hash after = frame_image_hash(&image);
  CHECK(frame_hash_equal(&before, &after));
  image = (Frame_Image){.width = 3, .height = 2, .pixels = pixels};
  after = frame_image_hash(&image);
  CHECK(!frame_hash_equal(&before, &after));
  image = (Frame_Image){.width = 2, .height = 3, .pixels = pixels};
  pixels[2 * 3 * 4 - 2] ^= 1; /* the last pixel's blue */
  after = frame_image_hash(&image);
  CHECK(!frame_hash_equal(&before, &after));

  CHECK_CODE(frame_image_write_ppm(&image, "no-such-folder/frame.ppm"), RESULT_IO_ERROR);
#if defined(__linux__)
  /* A full disk, which shows only when the buffered bytes are flushed. */
  CHECK_CODE(frame_image_write_ppm(&image, "/dev/full"), RESULT_IO_ERROR);
#endif
  CHECK(remove(DUMP_PATH) == 0);
}

static void test_hash_text(void) {
  const char *lower = "00112233445566778899aabbccddeeff0123456789abcdeffedcba9876543210";
  const char *upper = "00112233445566778899AABBCCDDEEFF0123456789ABCDEFFEDCBA9876543210";
  Frame_Hash a, b;
  CHECK(frame_hash_parse(lower, &a) && frame_hash_parse(upper, &b) && frame_hash_equal(&a, &b));
  CHECK(a.bytes[0] == 0 && a.bytes[10] == 0xAA && a.bytes[31] == 0x10);
  char text[FRAME_HASH_HEX_BYTES];
  frame_hash_format(&a, text);
  CHECK(strcmp(text, lower) == 0);
  b.bytes[31] ^= 1;
  CHECK(!frame_hash_equal(&a, &b));
  CHECK(!frame_hash_parse("", &a));
  CHECK(!frame_hash_parse(lower + 1, &a));
  char bad[FRAME_HASH_HEX_BYTES + 1];
  (void)snprintf(bad, sizeof bad, "%s0", lower);
  CHECK(!frame_hash_parse(bad, &a));
  for (const char *c = "g/:@G`"; *c; c++) {
    (void)snprintf(bad, sizeof bad, "%s", lower);
    bad[63] = *c;
    CHECK(!frame_hash_parse(bad, &a));
    bad[63] = '0';
    bad[0] = *c;
    CHECK(!frame_hash_parse(bad, &a));
  }
}

int main(void) {
  test_sha256();
  test_image();
  test_hash_text();
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
