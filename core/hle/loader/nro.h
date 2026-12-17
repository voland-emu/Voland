/**
 * NRO reader: the homebrew executable format (docs/DESIGN.md §12, "Process
 * bootstrap", step 1; §25 Phase 2 "NRO loader"). One position-independent
 * image whose three segments are stored uncompressed at their memory
 * offsets, so the file up to `size` is the image up to the end of .data;
 * .bss follows in memory only. The homebrew's own startup code relocates
 * itself (libnx crt0 walks its MOD0 dynamic section), so the loader maps
 * and enters; it applies no relocations, as for NSOs.
 *
 * Layout (offsets from the start of the file; all little-endian):
 *
 *   0x00 u32 (the image's first instruction, usually a branch)
 *   0x04 MOD0 offset u32          0x08 reserved u64
 *   0x10 magic "NRO0" u32         0x14 version u32 (NRO_VERSION)
 *   0x18 size u32                 (header + segments; assets follow it)
 *   0x1C flags u32
 *   0x20 .text   memory offset u32, size u32 } the memory offset is also
 *   0x28 .rodata memory offset u32, size u32 } the file offset: segments
 *   0x30 .data   memory offset u32, size u32 } are stored as mapped
 *   0x38 bss size u32             0x3C reserved u32
 *   0x40 module id u8[0x20]       (the ELF GNU build id; §19 mod matching)
 *   0x60 dso handle offset u32    0x64 reserved u32
 *   0x68 api_info, 0x70 dynstr, 0x78 dynsym: {offset u32, size u32}
 *   0x80 end of header; .text begins at 0, so the header is inside .text
 *
 * Optional assets, at file offset `size` (homebrew packs its icon, NACP and
 * RomFS there):
 *
 *   +0x00 magic "ASET" u32        +0x04 version u32 (NRO_ASSETS_VERSION)
 *   +0x08 icon  {offset u64, size u64}  } offsets from the start of the
 *   +0x18 nacp  {offset u64, size u64}  } asset header
 *   +0x28 romfs {offset u64, size u64}
 *
 * Validation (the input is untrusted for memory safety, §19, never for
 * authenticity): source at least a header; magic and version; `size` at
 * least the header and inside the source; .text at memory offset 0 and
 * non-empty (the entry point is the image base); every memory offset
 * NRO_SEGMENT_ALIGNMENT-aligned; segments ascending text < rodata < data
 * and non-overlapping; each segment inside `size`; the image (through
 * .bss, page-rounded) under NRO_MAX_IMAGE_BYTES. Assets: absent when the
 * source ends at `size` or what follows is not "ASET"; when present, the
 * version must match and every range lie inside the source.
 *
 * Memory: nro_open allocates nothing; nro_read_segment reads straight
 * into the caller's buffer. The source must outlive the NRO.
 */
#ifndef SWITCH_HLE_LOADER_NRO_H
#define SWITCH_HLE_LOADER_NRO_H

#include <stdbool.h>
#include <stdint.h>

#include "common/result.h"
#include "hle/loader/byte_source.h"

#define NRO_MAGIC ((uint32_t)0x304F524E) /* "NRO0" little-endian */
#define NRO_MAGIC_OFFSET ((uint64_t)0x10)
#define NRO_VERSION ((uint32_t)0)
#define NRO_HEADER_SIZE ((uint64_t)0x80)
#define NRO_MODULE_ID_SIZE 0x20u
#define NRO_SEGMENT_COUNT 3u

#define NRO_ASSETS_MAGIC ((uint32_t)0x54455341) /* "ASET" little-endian */
#define NRO_ASSETS_VERSION ((uint32_t)0)
#define NRO_ASSETS_HEADER_SIZE ((uint64_t)0x38)

/* Segment memory offsets must be multiples of this (== VMM_PAGE_SIZE,
 * restated so the parser stays independent of vmm.h, as nso.h does). */
#define NRO_SEGMENT_ALIGNMENT ((uint32_t)0x1000)

/* Bounds what a hostile header can make the bootstrap map; homebrew
 * images are a few megabytes. Larger images are RESULT_INVALID_ARGUMENT. */
#define NRO_MAX_IMAGE_BYTES ((uint64_t)0x20000000) /* 512MB */

typedef enum NRO_Segment_Kind {
  NRO_SEGMENT_TEXT = 0,
  NRO_SEGMENT_RODATA = 1,
  NRO_SEGMENT_DATA = 2,
} NRO_Segment_Kind;

typedef struct NRO_Segment {
  uint32_t offset; /* memory offset from the image base, and file offset */
  uint32_t size;
} NRO_Segment;

/* A byte range inside the source; size 0 means absent. */
typedef struct NRO_Asset_Range {
  uint64_t offset; /* absolute within the source */
  uint64_t size;
} NRO_Asset_Range;

typedef struct NRO_Assets {
  bool present;
  NRO_Asset_Range icon;  /* JPEG */
  NRO_Asset_Range nacp;  /* application control property */
  NRO_Asset_Range romfs; /* romfsMountSelf's image (Phase 4: fs) */
} NRO_Assets;

typedef struct NRO {
  const Byte_Source *source; /* caller's; must outlive this struct */
  uint32_t size;             /* header + segments: where the assets start */
  uint32_t flags;            /* raw, for diagnostics */
  uint32_t mod0_offset;      /* from the image base; the homebrew reads it */
  NRO_Segment segments[NRO_SEGMENT_COUNT]; /* indexed by NRO_Segment_Kind */
  uint32_t bss_size;
  /* From the image base to the end of .bss, rounded up to
   * NRO_SEGMENT_ALIGNMENT: the span the bootstrap maps. */
  uint64_t image_size;
  uint8_t module_id[NRO_MODULE_ID_SIZE];
  NRO_Assets assets;
} NRO;

/* True if `source` carries the NRO magic at NRO_MAGIC_OFFSET: how
 * emulator_load_program tells an NRO from an NCA. False on a short source
 * or a read error (the full parse reports those). */
bool nro_is_nro(const Byte_Source *source);

/* Parses the header (and the asset header when present). Reads at most
 * NRO_HEADER_SIZE + NRO_ASSETS_HEADER_SIZE bytes.
 *   RESULT_INVALID_ARGUMENT NULL args; any validation rule above
 *   RESULT_IO_ERROR         propagated
 * On error `out` is unspecified. */
Error nro_open(const Byte_Source *source, NRO *out);

/* Copies one segment's bytes into `out`, which must hold at least its size
 * (out_size is checked; extra bytes are left untouched - .bss zeroing is
 * the bootstrap's).
 *   RESULT_INVALID_ARGUMENT NULL args; kind out of range; out_size too small
 *   RESULT_IO_ERROR         propagated */
Error nro_read_segment(const NRO *nro, NRO_Segment_Kind kind, uint8_t *out, uint64_t out_size);

#endif /* SWITCH_HLE_LOADER_NRO_H */
