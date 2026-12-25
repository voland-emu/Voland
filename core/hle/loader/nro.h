/**
 * NRO reader: the homebrew executable format. See docs/DESIGN.md §12
 * ("Process bootstrap", step 1): NRO is how every Switch homebrew program
 * ships, and loading one is the Phase 2 proof of life. This header is the
 * parse-and-read half only; choosing a base address, mapping pages and
 * applying permissions is the bootstrap's job (process.h), so nothing here
 * knows about vmm.
 *
 * An NRO is a flat image: unlike an NSO it is never compressed, and the
 * file offset of each segment IS its memory offset, so the whole file up
 * to `size` is the image to map. There is no ExeFS, no npdm and no rtld;
 * the program is its own single module.
 *
 * Layout (offsets from the start of the file; all little-endian):
 *
 *   0x00 start branch u32   0x04 MOD0 header offset u32   0x08 padding u64
 *   0x10 magic "NRO0" u32   0x14 version u32 (NRO_VERSION)
 *   0x18 size u32           (the image, excluding any asset section)
 *   0x1C flags u32          (reserved; carried as a diagnostic)
 *   0x20 .text   memory offset u32, size u32
 *   0x28 .rodata memory offset u32, size u32
 *   0x30 .data   memory offset u32, size u32
 *   0x38 bss size u32
 *   0x40 module id u8[0x20]  (the ELF GNU build id)
 *   0x60 dso handle offset u32
 *   0x68 api_info / 0x70 dynstr / 0x78 dynsym: offset u32, size u32
 *
 * The first instruction of the file is the program's entry (the start
 * branch), so .text starts at memory offset 0 and covers the header: the
 * header is mapped read-execute with the code, exactly as on hardware.
 *
 * An optional asset section follows the image at `size`: magic "ASET",
 * then the icon, NACP and RomFS locations. It is detected and its offset
 * recorded here; reading it (RomFS for homebrew, the icon for the library
 * UI) belongs to the features that consume it, not to the loader.
 *
 * Validation (the input is untrusted for memory safety, §19, never for
 * authenticity): magic and version; `size` between the header and the
 * source; text at offset 0 and large enough to hold the header; every
 * segment's range inside `size`; offsets page-aligned (permissions are
 * page-granular, as for NSO) and ascending text < rodata < data without
 * overlap; sizes under NRO_MAX_SEGMENT_BYTES so a hostile header cannot
 * drive a huge mapping. The embedded api_info / dynstr / dynsym tables are
 * not decoded: nothing in the loader uses them.
 *
 * Memory: nro_open allocates nothing - the descriptor is a fixed-size
 * struct and the header is read into a stack buffer. The source must
 * outlive the NRO.
 */
#ifndef SWITCH_HLE_LOADER_NRO_H
#define SWITCH_HLE_LOADER_NRO_H

#include <stdbool.h>
#include <stdint.h>

#include "common/result.h"
#include "hle/loader/byte_source.h"

#define NRO_MAGIC ((uint32_t)0x304F524E) /* "NRO0" little-endian */
#define NRO_ASSET_MAGIC ((uint32_t)0x54455341) /* "ASET" little-endian */
#define NRO_VERSION ((uint32_t)0)
#define NRO_MAGIC_OFFSET ((uint64_t)0x10)
#define NRO_HEADER_SIZE ((uint64_t)0x80)
#define NRO_MODULE_ID_SIZE 0x20u
#define NRO_SEGMENT_COUNT 3u

/* Segment memory offsets must be multiples of this (== VMM_PAGE_SIZE;
 * restated so the parser stays independent of vmm.h). */
#define NRO_SEGMENT_ALIGNMENT ((uint32_t)0x1000)

/* Bounds what a hostile size field can make the bootstrap map. Real
 * homebrew is a few MiB; the NSO cap is reused for the same reason. */
#define NRO_MAX_SEGMENT_BYTES ((uint64_t)0x20000000) /* 512MB */

typedef enum NRO_Segment_Kind {
  NRO_SEGMENT_TEXT = 0,
  NRO_SEGMENT_RODATA = 1,
  NRO_SEGMENT_DATA = 2,
} NRO_Segment_Kind;

typedef struct NRO_Segment {
  uint32_t memory_offset; /* from the image base; also the file offset */
  uint32_t size;
} NRO_Segment;

typedef struct NRO {
  const Byte_Source *source; /* caller's; must outlive this struct */
  uint32_t version;
  uint32_t flags;            /* raw header flags, for diagnostics */
  uint32_t image_file_size;  /* header `size`: the bytes to map, no assets */
  uint32_t mod0_offset;      /* offset of the MOD0 header, from the base */
  NRO_Segment segments[NRO_SEGMENT_COUNT]; /* indexed by NRO_Segment_Kind */
  uint32_t bss_size;
  /* Total span the bootstrap must reserve: from memory offset 0 to the
   * end of .bss, rounded up to NRO_SEGMENT_ALIGNMENT. */
  uint64_t image_size;
  uint8_t module_id[NRO_MODULE_ID_SIZE];
  bool has_assets;           /* an "ASET" section follows the image */
  uint64_t asset_offset;     /* source offset of that section; valid if has_assets */
} NRO;

/* True if `source` begins like an NRO: long enough for the magic, which
 * sits at NRO_MAGIC_OFFSET. A cheap probe for loaders that accept more
 * than one format; says nothing about whether the rest is valid, which is
 * nro_open's job. A read error counts as "not an NRO". */
bool nro_probe(const Byte_Source *source);

/* Parses the header at offset 0 of `source`. Reads NRO_HEADER_SIZE bytes
 * and, when the image is followed by one, the asset magic.
 *   RESULT_INVALID_ARGUMENT NULL args; source shorter than the header;
 *                           magic missing; version != NRO_VERSION; `size`
 *                           under the header or over the source; text not
 *                           at offset 0 or smaller than the header; a
 *                           segment range outside `size`; a segment over
 *                           NRO_MAX_SEGMENT_BYTES; a memory offset not
 *                           NRO_SEGMENT_ALIGNMENT-aligned; segments not
 *                           ascending text < rodata < data or overlapping;
 *                           bss over NRO_MAX_SEGMENT_BYTES
 *   RESULT_IO_ERROR         propagated
 * On error `out` is unspecified. */
Error nro_open(const Byte_Source *source, NRO *out);

/* Copies one segment's bytes into `out`, which must hold at least
 * segment.size bytes (out_size is checked; extra bytes are left
 * untouched - .bss zeroing is the bootstrap's).
 *   RESULT_INVALID_ARGUMENT NULL args; kind out of range; out_size < size
 *   RESULT_IO_ERROR         propagated
 * A zero-size segment succeeds and writes nothing. */
Error nro_read_segment(const NRO *nro, NRO_Segment_Kind kind, uint8_t *out, uint64_t out_size);

/* The asset section's header, NRO_ASSET_HEADER_SIZE bytes at asset_offset:
 *   0x00 magic NRO_ASSET_MAGIC   0x04 version (0)
 *   0x08 icon   0x18 NACP   0x28 RomFS: each {u64 offset, u64 size},
 *        offsets from the start of the asset section */
#define NRO_ASSET_HEADER_SIZE ((uint64_t)0x38)

/* The RomFS image in the asset section, as a window onto nro->source.
 *   RESULT_NOT_FOUND        no asset section, or its RomFS size is 0
 *   RESULT_INVALID_ARGUMENT NULL; version not 0; the section's header or
 *                           the RomFS range outside the source
 *   RESULT_IO_ERROR         propagated */
Error nro_open_romfs(const NRO *nro, Byte_Source_Slice *out);

/* Lower-case hex rendering of module_id (the §19 buildId form). `out`
 * must hold NRO_MODULE_ID_SIZE * 2 + 1 bytes. RESULT_INVALID_ARGUMENT on
 * NULL. Pure. */
#define NRO_MODULE_ID_HEX_BYTES (NRO_MODULE_ID_SIZE * 2u + 1u)
Error nro_module_id_hex(const NRO *nro, char *out);

#endif /* SWITCH_HLE_LOADER_NRO_H */
