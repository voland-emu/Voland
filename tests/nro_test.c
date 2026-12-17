/**
 * core/hle/loader/nro unit test over fixture_build_nro() images: a valid
 * image with and without assets, every validation rule, and the format
 * check emulator_load_program uses.
 */
#define CHECK_NAME "nro_test"
#include "check.h"

#include "hle/loader/byte_source.h"
#include "hle/loader/nro.h"
#include "loader_fixtures.h"

#include <string.h>

#define PAGE 0x1000u
#define TEXT_BYTES (2 * PAGE)
#define RODATA_BYTES (PAGE + 40)
#define DATA_BYTES 300u
#define BSS_BYTES 0x2345u

static uint8_t g_text[TEXT_BYTES];
static uint8_t g_rodata[RODATA_BYTES];
static uint8_t g_data[DATA_BYTES];
static const uint8_t k_icon[] = {0xFF, 0xD8, 0xFF, 0xE0, 1, 2, 3};
static const uint8_t k_nacp[] = {'h', 'o', 'm', 'e', 'b', 'r', 'e', 'w'};
static const uint8_t k_romfs[] = {0x50, 0x00, 0x00, 0x00, 9, 8, 7, 6, 5};
static const uint8_t k_module_id[0x20] = {0xC0, 0xFF, 0xEE, 0x01, [31] = 0x7E};

static void fill(void) {
  for (size_t i = 0; i < TEXT_BYTES; i++) g_text[i] = (uint8_t)(i * 3 + 1);
  for (size_t i = 0; i < RODATA_BYTES; i++) g_rodata[i] = (uint8_t)(0x40 + i % 29);
  for (size_t i = 0; i < DATA_BYTES; i++) g_data[i] = (uint8_t)(0xA0 + i % 13);
}

static Fixture_NRO_Params valid_params(void) {
  Fixture_NRO_Params p;
  memset(&p, 0, sizeof(p));
  p.text = (Fixture_NRO_Segment){g_text, TEXT_BYTES, 0};
  p.rodata = (Fixture_NRO_Segment){g_rodata, RODATA_BYTES, 2 * PAGE};
  p.data = (Fixture_NRO_Segment){g_data, DATA_BYTES, 4 * PAGE};
  p.bss_size = BSS_BYTES;
  p.module_id = k_module_id;
  p.mod0_offset = 0x90;
  return p;
}

static void test_valid(bool with_assets) {
  Fixture_NRO_Params p = valid_params();
  p.with_assets = with_assets;
  p.icon = k_icon;
  p.icon_size = sizeof(k_icon);
  p.nacp = k_nacp;
  p.nacp_size = sizeof(k_nacp);
  p.romfs = k_romfs;
  p.romfs_size = sizeof(k_romfs);
  Fixture_Buffer image;
  fixture_build_nro(&p, &image);
  const Byte_Source source = byte_source_from_memory(image.bytes, image.size);

  CHECK(nro_is_nro(&source));
  NRO nro;
  CHECK_OK(nro_open(&source, &nro));
  CHECK(nro.source == &source);
  CHECK(nro.size == 4 * PAGE + DATA_BYTES);
  CHECK(nro.mod0_offset == 0x90);
  CHECK(nro.segments[NRO_SEGMENT_TEXT].offset == 0 && nro.segments[NRO_SEGMENT_TEXT].size == TEXT_BYTES);
  CHECK(nro.segments[NRO_SEGMENT_RODATA].offset == 2 * PAGE);
  CHECK(nro.segments[NRO_SEGMENT_RODATA].size == RODATA_BYTES);
  CHECK(nro.segments[NRO_SEGMENT_DATA].offset == 4 * PAGE);
  CHECK(nro.segments[NRO_SEGMENT_DATA].size == DATA_BYTES);
  CHECK(nro.bss_size == BSS_BYTES);
  /* 4 pages + 300 + 0x2345 = 0x6471 -> 7 pages. */
  CHECK(nro.image_size == 7 * PAGE);
  CHECK(memcmp(nro.module_id, k_module_id, sizeof(k_module_id)) == 0);

  CHECK(nro.assets.present == with_assets);
  if (with_assets) {
    const uint64_t base = nro.size;
    CHECK(nro.assets.icon.offset == base + FIXTURE_NRO_ASSETS_HEADER_SIZE);
    CHECK(nro.assets.icon.size == sizeof(k_icon));
    CHECK(memcmp(image.bytes + nro.assets.icon.offset, k_icon, sizeof(k_icon)) == 0);
    CHECK(memcmp(image.bytes + nro.assets.nacp.offset, k_nacp, sizeof(k_nacp)) == 0);
    CHECK(memcmp(image.bytes + nro.assets.romfs.offset, k_romfs, sizeof(k_romfs)) == 0);
    CHECK(nro.assets.romfs.offset + nro.assets.romfs.size == image.size);
  } else {
    CHECK(nro.assets.icon.size == 0 && nro.assets.romfs.size == 0);
  }

  /* Segments read back as stored; .text's header bytes are the header. */
  static uint8_t out[TEXT_BYTES + 8];
  memset(out, 0xCC, sizeof(out));
  CHECK_OK(nro_read_segment(&nro, NRO_SEGMENT_TEXT, out, sizeof(out)));
  CHECK(memcmp(out, g_text, 4) == 0); /* the first instruction is the image's */
  CHECK(memcmp(out + 0x10, "NRO0", 4) == 0);
  CHECK(memcmp(out + FIXTURE_NRO_HEADER_SIZE, g_text + FIXTURE_NRO_HEADER_SIZE,
               TEXT_BYTES - FIXTURE_NRO_HEADER_SIZE) == 0);
  CHECK(out[TEXT_BYTES] == 0xCC);
  memset(out, 0xCC, sizeof(out));
  CHECK_OK(nro_read_segment(&nro, NRO_SEGMENT_RODATA, out, sizeof(out)));
  CHECK(memcmp(out, g_rodata, RODATA_BYTES) == 0 && out[RODATA_BYTES] == 0xCC);
  CHECK_OK(nro_read_segment(&nro, NRO_SEGMENT_DATA, out, DATA_BYTES));
  CHECK(memcmp(out, g_data, DATA_BYTES) == 0);
  CHECK_CODE(nro_read_segment(&nro, NRO_SEGMENT_DATA, out, DATA_BYTES - 1), RESULT_INVALID_ARGUMENT);
  const Error kind_err = nro_read_segment(&nro, (NRO_Segment_Kind)NRO_SEGMENT_COUNT, out, sizeof(out));
  CHECK(kind_err.code == RESULT_INVALID_ARGUMENT && strstr(kind_err.message, "kind out of range"));
  CHECK_CODE(nro_read_segment(NULL, NRO_SEGMENT_TEXT, out, sizeof(out)), RESULT_INVALID_ARGUMENT);
  fixture_buffer_free(&image);
}

/* An empty .rodata (size 0) is legal and reads as nothing. */
static void test_empty_segment(void) {
  Fixture_NRO_Params p = valid_params();
  p.rodata = (Fixture_NRO_Segment){NULL, 0, 2 * PAGE};
  Fixture_Buffer image;
  fixture_build_nro(&p, &image);
  const Byte_Source source = byte_source_from_memory(image.bytes, image.size);
  NRO nro;
  CHECK_OK(nro_open(&source, &nro));
  uint8_t out[4] = {0xCC, 0xCC, 0xCC, 0xCC};
  CHECK_OK(nro_read_segment(&nro, NRO_SEGMENT_RODATA, out, sizeof(out)));
  CHECK(out[0] == 0xCC);
  fixture_buffer_free(&image);
}

/* Builds the valid image, lets `mutate` change params or bytes, and expects
 * nro_open to refuse it with RESULT_INVALID_ARGUMENT and a message naming
 * the rule (so a rule that stops firing is not hidden by a later one). */
typedef void (*Mutate_Params)(Fixture_NRO_Params *p);
typedef void (*Mutate_Bytes)(Fixture_Buffer *image);

static void expect_rejected(const char *rule, Mutate_Params mutate_params, Mutate_Bytes mutate_bytes) {
  Fixture_NRO_Params p = valid_params();
  p.icon = k_icon;
  p.icon_size = sizeof(k_icon);
  if (mutate_params) mutate_params(&p);
  Fixture_Buffer image;
  fixture_build_nro(&p, &image);
  if (mutate_bytes) mutate_bytes(&image);
  const Byte_Source source = byte_source_from_memory(image.bytes, image.size);
  NRO nro;
  const Error err = nro_open(&source, &nro);
  if (err.code != RESULT_INVALID_ARGUMENT || !err.message || !strstr(err.message, rule)) {
    fprintf(stderr, "[" CHECK_NAME "] FAIL: expected \"%s\", got code %d \"%s\"\n", rule, (int)err.code,
            err.message ? err.message : "");
    exit(1);
  }
  fixture_buffer_free(&image);
}

static void bad_magic(Fixture_Buffer *b) { b->bytes[0x10] = 'X'; }
static void bad_version(Fixture_NRO_Params *p) { p->version = 1; }
static void size_too_small(Fixture_NRO_Params *p) { p->size_override = 0x7F; }
static void size_past_source(Fixture_Buffer *b) { fixture_put_le32(b->bytes + 0x18, (uint32_t)b->size + 1); }
static void text_not_at_zero(Fixture_Buffer *b) { fixture_put_le32(b->bytes + 0x20, PAGE); }
static void text_empty(Fixture_Buffer *b) { fixture_put_le32(b->bytes + 0x24, 0); }
static void rodata_unaligned(Fixture_Buffer *b) { fixture_put_le32(b->bytes + 0x28, 2 * PAGE + 4); }
static void rodata_overlaps_text(Fixture_Buffer *b) { fixture_put_le32(b->bytes + 0x28, PAGE); }
static void data_before_rodata(Fixture_Buffer *b) { fixture_put_le32(b->bytes + 0x30, 2 * PAGE); }
static void data_past_size(Fixture_Buffer *b) { fixture_put_le32(b->bytes + 0x34, DATA_BYTES + 1); }
static void segment_offset_past_size(Fixture_Buffer *b) { fixture_put_le32(b->bytes + 0x30, 0x7FFFF000u); }
static void bss_over_cap(Fixture_Buffer *b) { fixture_put_le32(b->bytes + 0x38, 0x20000000u); }
static void assets_bad_version(Fixture_NRO_Params *p) {
  p->with_assets = true;
  p->assets_version = 1;
}
static void assets_with(Fixture_NRO_Params *p) { p->with_assets = true; }
static void icon_past_source(Fixture_Buffer *b) {
  const uint32_t base = fixture_get_le32(b->bytes + 0x18);
  fixture_put_le64(b->bytes + base + 0x10, sizeof(k_icon) + 1); /* icon size */
}
static void romfs_offset_huge(Fixture_Buffer *b) {
  const uint32_t base = fixture_get_le32(b->bytes + 0x18);
  fixture_put_le64(b->bytes + base + 0x28, 0xFFFFFFFFFFFFFFF0ull);
  fixture_put_le64(b->bytes + base + 0x30, 0x20);
}

static void test_rejections(void) {
  expect_rejected("NRO0 magic missing", NULL, bad_magic);
  expect_rejected("unsupported version", bad_version, NULL);
  expect_rejected("size field outside the source", size_too_small, NULL);
  expect_rejected("size field outside the source", NULL, size_past_source);
  expect_rejected(".text must start the image", NULL, text_not_at_zero);
  expect_rejected(".text must start the image", NULL, text_empty);
  expect_rejected("not page-aligned", NULL, rodata_unaligned);
  expect_rejected("overlap or are out of order", NULL, rodata_overlaps_text);
  expect_rejected("overlap or are out of order", NULL, data_before_rodata);
  expect_rejected("segment outside the image", NULL, data_past_size);
  expect_rejected("segment outside the image", NULL, segment_offset_past_size);
  expect_rejected("image over size cap", NULL, bss_over_cap);
  expect_rejected("unsupported asset header version", assets_bad_version, NULL);
  expect_rejected("asset range outside source", assets_with, icon_past_source);
  expect_rejected("asset range outside source", assets_with, romfs_offset_huge);

  /* Too short for a header; the format check refuses short and foreign
   * sources without failing. */
  uint8_t tiny[0x7F] = {0};
  memcpy(tiny + 0x10, "NRO0", 4);
  const Byte_Source short_source = byte_source_from_memory(tiny, sizeof(tiny));
  NRO nro;
  const Error short_err = nro_open(&short_source, &nro);
  CHECK(short_err.code == RESULT_INVALID_ARGUMENT && strstr(short_err.message, "shorter than header"));
  CHECK(nro_is_nro(&short_source)); /* the magic is there; the parse decides */
  const Byte_Source shorter = byte_source_from_memory(tiny, 0x13);
  CHECK(!nro_is_nro(&shorter));
  const uint8_t nca_like[0x400] = {0};
  const Byte_Source foreign = byte_source_from_memory(nca_like, sizeof(nca_like));
  CHECK(!nro_is_nro(&foreign));
  CHECK(!nro_is_nro(NULL));
  CHECK_CODE(nro_open(NULL, &nro), RESULT_INVALID_ARGUMENT);
  CHECK_CODE(nro_open(&foreign, NULL), RESULT_INVALID_ARGUMENT);
}

/* Trailing bytes after `size` that are not an asset header are ignored. */
static void test_trailing_bytes_not_assets(void) {
  Fixture_NRO_Params p = valid_params();
  Fixture_Buffer image;
  fixture_build_nro(&p, &image);
  fixture_append_zeros(&image, 0x100);
  const Byte_Source source = byte_source_from_memory(image.bytes, image.size);
  NRO nro;
  CHECK_OK(nro_open(&source, &nro));
  CHECK(!nro.assets.present);
  fixture_buffer_free(&image);
}

int main(void) {
  fill();
  test_valid(false);
  test_valid(true);
  test_empty_segment();
  test_rejections();
  test_trailing_bytes_not_assets();
  puts("[" CHECK_NAME "] ok");
  return 0;
}
