/**
 * core/hle/loader/nro unit test: header parsing, every rejection nro_open
 * documents, segment reads, the asset-section probe and the format probe,
 * over images from loader_fixtures.c. Pure: no vmm, no CPU backend.
 */
#define CHECK_NAME "nro_test"
#include "check.h"

#include "hle/loader/nro.h"
#include "loader_fixtures.h"

#include <string.h>

#define PAGE ((size_t)0x1000)
#define TEXT_BYTES 0x234u
#define RODATA_BYTES 0x40u
#define DATA_BYTES 0x1001u
#define BSS_BYTES 0x2800u
#define MOD0_OFFSET 0x84u

static uint8_t g_text[TEXT_BYTES];
static uint8_t g_rodata[RODATA_BYTES];
static uint8_t g_data[DATA_BYTES];

static Fixture_NRO_Params default_params(void) {
  Fixture_NRO_Params p;
  memset(&p, 0, sizeof(p));
  p.text = g_text;
  p.text_size = sizeof(g_text);
  p.rodata = g_rodata;
  p.rodata_size = sizeof(g_rodata);
  p.data = g_data;
  p.data_size = sizeof(g_data);
  p.bss_size = BSS_BYTES;
  p.mod0_offset = MOD0_OFFSET;
  return p;
}

/* Builds an image, lets `patch` edit its header, and opens it. */
typedef void (*Patch_Fn)(uint8_t *header);

static Error build_and_open(const Fixture_NRO_Params *params, Patch_Fn patch, Fixture_Buffer *image,
                            Byte_Source *source, NRO *out) {
  fixture_build_nro(params, image);
  if (patch) patch(image->bytes);
  *source = byte_source_from_memory(image->bytes, image->size);
  return nro_open(source, out);
}

static void expect_rejected(const Fixture_NRO_Params *params, Patch_Fn patch, const char *why) {
  Fixture_Buffer image;
  Byte_Source source;
  NRO nro;
  const Error err = build_and_open(params, patch, &image, &source, &nro);
  if (err.code != RESULT_INVALID_ARGUMENT) {
    fprintf(stderr, "[" CHECK_NAME "] FAIL (%s): code %d, want RESULT_INVALID_ARGUMENT\n", why,
            (int)err.code);
    exit(1);
  }
  fixture_buffer_free(&image);
}

static void set_u32(uint8_t *header, uint32_t at, uint32_t value) { fixture_put_le32(header + at, value); }

/* ---- Patches, one per documented rejection. ---- */
static void patch_magic(uint8_t *h) { h[FIXTURE_NRO_OFFSET_MAGIC] = 'X'; }
static void patch_version(uint8_t *h) { set_u32(h, FIXTURE_NRO_OFFSET_VERSION, 1); }
static void patch_size_below_header(uint8_t *h) { set_u32(h, FIXTURE_NRO_OFFSET_SIZE, 0x7F); }
static void patch_size_beyond_source(uint8_t *h) { set_u32(h, FIXTURE_NRO_OFFSET_SIZE, 0x10000000); }
static void patch_text_not_at_zero(uint8_t *h) { set_u32(h, FIXTURE_NRO_OFFSET_TEXT_SEGMENT, 0x1000); }
static void patch_text_smaller_than_header(uint8_t *h) { set_u32(h, FIXTURE_NRO_OFFSET_TEXT_SEGMENT + 4, 0x40); }
static void patch_rodata_unaligned(uint8_t *h) { set_u32(h, FIXTURE_NRO_OFFSET_RODATA_SEGMENT, 0x1004); }
static void patch_rodata_outside_image(uint8_t *h) { set_u32(h, FIXTURE_NRO_OFFSET_RODATA_SEGMENT + 4, 0x100000); }
static void patch_data_overlaps_rodata(uint8_t *h) {
  set_u32(h, FIXTURE_NRO_OFFSET_DATA_SEGMENT, fixture_get_le32(h + FIXTURE_NRO_OFFSET_RODATA_SEGMENT));
}
static void patch_rodata_before_text_end(uint8_t *h) {
  set_u32(h, FIXTURE_NRO_OFFSET_TEXT_SEGMENT + 4, 0x2000); /* text now runs into rodata at 0x1000 */
}
static void patch_segment_over_cap(uint8_t *h) {
  set_u32(h, FIXTURE_NRO_OFFSET_DATA_SEGMENT + 4, (uint32_t)(NRO_MAX_SEGMENT_BYTES + 1));
}
static void patch_bss_over_cap(uint8_t *h) { set_u32(h, FIXTURE_NRO_OFFSET_BSS_SIZE, (uint32_t)(NRO_MAX_SEGMENT_BYTES + 1)); }

static void test_open(void) {
  for (size_t i = 0; i < sizeof(g_text); i++) g_text[i] = (uint8_t)(0x10 + i % 11);
  for (size_t i = 0; i < sizeof(g_rodata); i++) g_rodata[i] = (uint8_t)(0x80 + i);
  for (size_t i = 0; i < sizeof(g_data); i++) g_data[i] = (uint8_t)(0xC0 ^ i);
  uint8_t module_id[NRO_MODULE_ID_SIZE];
  for (size_t i = 0; i < sizeof(module_id); i++) module_id[i] = (uint8_t)(0xA0 + i);

  Fixture_NRO_Params params = default_params();
  params.module_id = module_id;
  params.flags = 0x5;
  Fixture_Buffer image;
  Byte_Source source;
  NRO nro;
  CHECK_OK(build_and_open(&params, NULL, &image, &source, &nro));

  CHECK(nro.version == NRO_VERSION && nro.flags == 0x5);
  CHECK(nro.mod0_offset == MOD0_OFFSET);
  CHECK(nro.source == &source);
  /* text covers the header and the code after it; rodata and data start on pages. */
  CHECK(nro.segments[NRO_SEGMENT_TEXT].memory_offset == 0);
  CHECK(nro.segments[NRO_SEGMENT_TEXT].size == FIXTURE_NRO_HEADER_SIZE + TEXT_BYTES);
  CHECK(nro.segments[NRO_SEGMENT_RODATA].memory_offset == PAGE);
  CHECK(nro.segments[NRO_SEGMENT_RODATA].size == RODATA_BYTES);
  CHECK(nro.segments[NRO_SEGMENT_DATA].memory_offset == 2 * PAGE);
  CHECK(nro.segments[NRO_SEGMENT_DATA].size == DATA_BYTES);
  CHECK(nro.bss_size == BSS_BYTES);
  /* .data ends at 2 pages + 0x1001, bss adds 0x2800: 0x2000 + 0x1001 + 0x2800 -> 0x5801 -> 0x6000. */
  CHECK(nro.image_size == 0x6000);
  CHECK(nro.image_file_size == image.size);
  CHECK(!nro.has_assets);
  CHECK(memcmp(nro.module_id, module_id, sizeof(module_id)) == 0);

  char hex[NRO_MODULE_ID_HEX_BYTES];
  CHECK_OK(nro_module_id_hex(&nro, hex));
  CHECK(strcmp(hex, "a0a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebf") == 0);
  CHECK_CODE(nro_module_id_hex(NULL, hex), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(nro_module_id_hex(&nro, NULL), RESULT_INVALID_ARGUMENT);

  /* The start branch is the first word of text, which is the entry. */
  uint8_t first[4];
  CHECK_OK(byte_source_read(&source, 0, first, sizeof(first)));
  CHECK(byte_source_le32(first) == FIXTURE_NRO_START_BRANCH);
  fixture_buffer_free(&image);
}

static void test_segments(void) {
  Fixture_NRO_Params params = default_params();
  Fixture_Buffer image;
  Byte_Source source;
  NRO nro;
  CHECK_OK(build_and_open(&params, NULL, &image, &source, &nro));

  uint8_t text[FIXTURE_NRO_HEADER_SIZE + TEXT_BYTES];
  CHECK_OK(nro_read_segment(&nro, NRO_SEGMENT_TEXT, text, sizeof(text)));
  CHECK(memcmp(text, image.bytes, sizeof(text)) == 0);          /* the header is part of .text */
  CHECK(memcmp(text + FIXTURE_NRO_HEADER_SIZE, g_text, TEXT_BYTES) == 0);

  uint8_t rodata[RODATA_BYTES + 8];
  memset(rodata, 0x77, sizeof(rodata));
  CHECK_OK(nro_read_segment(&nro, NRO_SEGMENT_RODATA, rodata, sizeof(rodata)));
  CHECK(memcmp(rodata, g_rodata, RODATA_BYTES) == 0);
  CHECK(rodata[RODATA_BYTES] == 0x77); /* bytes past the segment are untouched */

  uint8_t data[DATA_BYTES];
  CHECK_OK(nro_read_segment(&nro, NRO_SEGMENT_DATA, data, sizeof(data)));
  CHECK(memcmp(data, g_data, DATA_BYTES) == 0);

  CHECK_CODE(nro_read_segment(&nro, NRO_SEGMENT_DATA, data, DATA_BYTES - 1), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(nro_read_segment(&nro, (NRO_Segment_Kind)NRO_SEGMENT_COUNT, data, sizeof(data)),
             RESULT_INVALID_ARGUMENT);
  CHECK_CODE(nro_read_segment(NULL, NRO_SEGMENT_DATA, data, sizeof(data)), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(nro_read_segment(&nro, NRO_SEGMENT_DATA, NULL, sizeof(data)), RESULT_INVALID_ARGUMENT);
  fixture_buffer_free(&image);
}

static void test_empty_optional_segments(void) {
  Fixture_NRO_Params params = default_params();
  params.rodata_size = 0;
  params.data_size = 0;
  params.bss_size = 0;
  Fixture_Buffer image;
  Byte_Source source;
  NRO nro;
  CHECK_OK(build_and_open(&params, NULL, &image, &source, &nro));
  CHECK(nro.segments[NRO_SEGMENT_RODATA].size == 0 && nro.segments[NRO_SEGMENT_DATA].size == 0);
  uint8_t unused;
  CHECK_OK(nro_read_segment(&nro, NRO_SEGMENT_RODATA, &unused, 0)); /* zero-size read is a no-op */
  /* A header and a little code is still a program: one page of image. */
  CHECK(nro.image_size == PAGE);
  fixture_buffer_free(&image);
}

static void test_assets(void) {
  Fixture_NRO_Params params = default_params();
  params.append_assets = true;
  Fixture_Buffer image;
  Byte_Source source;
  NRO nro;
  CHECK_OK(build_and_open(&params, NULL, &image, &source, &nro));
  CHECK(nro.has_assets);
  CHECK(nro.asset_offset == nro.image_file_size);
  CHECK(nro.image_file_size < image.size); /* the asset section is outside the image */
  fixture_buffer_free(&image);

  /* Trailing bytes that are not an asset header are ignored. */
  params.append_assets = false;
  fixture_build_nro(&params, &image);
  fixture_append(&image, "JUNKJUNK", 8);
  source = byte_source_from_memory(image.bytes, image.size);
  CHECK_OK(nro_open(&source, &nro));
  CHECK(!nro.has_assets);
  fixture_buffer_free(&image);
}

static Error open_romfs(const Fixture_Buffer *image, uint64_t cut, Byte_Source_Slice *out) {
  static Byte_Source source; /* outlives the call: the slice points at it */
  source = byte_source_from_memory(image->bytes, image->size - cut);
  NRO nro;
  CHECK_OK(nro_open(&source, &nro));
  return nro_open_romfs(&nro, out);
}

static void test_romfs(void) {
  static const char k_romfs[] = "the RomFS image";
  Fixture_NRO_Params params = default_params();
  params.append_assets = true;
  params.romfs = k_romfs;
  params.romfs_size = sizeof k_romfs;
  Fixture_Buffer image;
  fixture_build_nro(&params, &image);
  Byte_Source_Slice romfs;
  CHECK_OK(open_romfs(&image, 0, &romfs));
  char got[sizeof k_romfs];
  CHECK(romfs.source.size == sizeof k_romfs);
  CHECK_OK(byte_source_read(&romfs.source, 0, got, sizeof got));
  CHECK(memcmp(got, k_romfs, sizeof got) == 0);

  /* One byte short, and a section cut inside its header. */
  CHECK_CODE(open_romfs(&image, 1, &romfs), RESULT_INVALID_ARGUMENT);
  const uint64_t section = image.size - FIXTURE_NRO_ROMFS_OFFSET - sizeof k_romfs;
  CHECK_CODE(open_romfs(&image, image.size - section - FIXTURE_NRO_ASSET_HEADER_SIZE + 1, &romfs),
             RESULT_INVALID_ARGUMENT);

  uint8_t *header = image.bytes + section;
  uint8_t *range = header + FIXTURE_NRO_ASSET_OFFSET_ROMFS;
  fixture_put_le64(range, UINT64_MAX);
  CHECK_CODE(open_romfs(&image, 0, &romfs), RESULT_INVALID_ARGUMENT);
  fixture_put_le64(range, FIXTURE_NRO_ROMFS_OFFSET);
  fixture_put_le64(range + 8, UINT64_MAX); /* offset + size would wrap */
  CHECK_CODE(open_romfs(&image, 0, &romfs), RESULT_INVALID_ARGUMENT);
  fixture_put_le64(range + 8, 0);
  CHECK_CODE(open_romfs(&image, 0, &romfs), RESULT_NOT_FOUND);
  fixture_put_le64(range + 8, sizeof k_romfs);
  CHECK_OK(open_romfs(&image, 0, &romfs));
  fixture_put_le32(header + FIXTURE_NRO_ASSET_OFFSET_VERSION, 1);
  CHECK_CODE(open_romfs(&image, 0, &romfs), RESULT_INVALID_ARGUMENT);
  fixture_buffer_free(&image);

  params.append_assets = false;
  fixture_build_nro(&params, &image);
  CHECK_CODE(open_romfs(&image, 0, &romfs), RESULT_NOT_FOUND);
  CHECK_CODE(nro_open_romfs(NULL, &romfs), RESULT_INVALID_ARGUMENT);
  fixture_buffer_free(&image);
}

static void test_probe(void) {
  Fixture_NRO_Params params = default_params();
  Fixture_Buffer image;
  fixture_build_nro(&params, &image);
  Byte_Source source = byte_source_from_memory(image.bytes, image.size);
  CHECK(nro_probe(&source));

  /* Too short to hold the magic, or the wrong bytes. */
  Byte_Source tiny = byte_source_from_memory(image.bytes, NRO_MAGIC_OFFSET + 3);
  CHECK(!nro_probe(&tiny));
  uint8_t zeros[0x100] = {0};
  Byte_Source blank = byte_source_from_memory(zeros, sizeof(zeros));
  CHECK(!nro_probe(&blank));
  CHECK(!nro_probe(NULL));
  /* Probing is not validating: a bad version still probes true, and opens false. */
  patch_version(image.bytes);
  CHECK(nro_probe(&source));
  NRO nro;
  CHECK_CODE(nro_open(&source, &nro), RESULT_INVALID_ARGUMENT);
  fixture_buffer_free(&image);
}

static void test_rejections(void) {
  const Fixture_NRO_Params params = default_params();
  expect_rejected(&params, patch_magic, "magic");
  expect_rejected(&params, patch_version, "version");
  expect_rejected(&params, patch_size_below_header, "size below header");
  expect_rejected(&params, patch_size_beyond_source, "size beyond source");
  expect_rejected(&params, patch_text_not_at_zero, "text offset");
  expect_rejected(&params, patch_text_smaller_than_header, "text smaller than header");
  expect_rejected(&params, patch_rodata_unaligned, "unaligned rodata");
  expect_rejected(&params, patch_rodata_outside_image, "rodata outside image");
  expect_rejected(&params, patch_data_overlaps_rodata, "data overlaps rodata");
  expect_rejected(&params, patch_rodata_before_text_end, "text overlaps rodata");
  expect_rejected(&params, patch_segment_over_cap, "segment over cap");
  expect_rejected(&params, patch_bss_over_cap, "bss over cap");

  /* Shorter than the header, NULL arguments. */
  Fixture_Buffer image;
  fixture_build_nro(&params, &image);
  Byte_Source cut = byte_source_from_memory(image.bytes, FIXTURE_NRO_HEADER_SIZE - 1);
  NRO nro;
  CHECK_CODE(nro_open(&cut, &nro), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(nro_open(NULL, &nro), RESULT_INVALID_ARGUMENT);
  Byte_Source whole = byte_source_from_memory(image.bytes, image.size);
  CHECK_CODE(nro_open(&whole, NULL), RESULT_INVALID_ARGUMENT);
  fixture_buffer_free(&image);
}

int main(void) {
  test_open();
  test_segments();
  test_empty_optional_segments();
  test_assets();
  test_romfs();
  test_probe();
  test_rejections();
  printf("[" CHECK_NAME "] ok\n");
  return 0;
}
