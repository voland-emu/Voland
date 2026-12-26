/**
 * /dev/nvhost-as-gpu: GPU virtual address spaces. See docs/DESIGN.md
 * section 12, item 6. Each open file is one address space.
 *
 * This is the bookkeeping half of the GPU MMU: which GPU addresses are
 * reserved, and which nvmap object is mapped where. Every mapping made,
 * changed or removed here is passed on to core/gpu/memory/gmmu.h, which is
 * what the GPU translates through.
 *
 * An address space has two regions, one per page size: small pages (4 KiB)
 * below the split, big pages (64 or 128 KiB) above it. ALLOC_SPACE reserves
 * a range; MAP_BUFFER_EX maps an object at a free address of its choosing,
 * or, with FIXED_OFFSET, inside a reservation. Free addresses are taken
 * lowest first, so a run is deterministic.
 *
 * Ioctls: BIND_CHANNEL, ALLOC_SPACE, FREE_SPACE, MAP_BUFFER (as EX with no
 * offset, size or kind), MAP_BUFFER_EX, UNMAP_BUFFER, ALLOC_AS, ALLOC_AS_EX,
 * GET_VA_REGIONS. REMAP and MAP_BUFFER_EX2 are not implemented.
 *
 * ALLOC_AS_EX's first and third words: switchbrew has big_page_size then
 * flags, libnx sends flags = 1 then big_page_size, and libnx runs on
 * hardware. Whichever word is a supported page size is taken; neither is
 * the default.
 *
 * Memory kinds are accepted and not kept, for a mapping and, with MODIFY,
 * for any part of one: deko3d gives each image in a memory block its own.
 * On hardware the kind says how the memory is compressed and tiled. Voland
 * compresses nothing, and takes the tiling from the registers and
 * descriptors that name a surface, so no kind would change a byte.
 *
 * A bound channel keeps the address space alive after its file is closed.
 */
#ifndef SWITCH_HLE_SERVICES_NVDRV_NVHOST_AS_GPU_H
#define SWITCH_HLE_SERVICES_NVDRV_NVHOST_AS_GPU_H

#include "hle/services/nvdrv/nv_device.h"

#define NVHOST_AS_GPU_PATH "/dev/nvhost-as-gpu"

#define NVHOST_AS_IOCTL_BIND_CHANNEL NV_IOCTL_ID(0x41, 0x01)
#define NVHOST_AS_IOCTL_ALLOC_SPACE NV_IOCTL_ID(0x41, 0x02)
#define NVHOST_AS_IOCTL_FREE_SPACE NV_IOCTL_ID(0x41, 0x03)
#define NVHOST_AS_IOCTL_MAP_BUFFER NV_IOCTL_ID(0x41, 0x04)
#define NVHOST_AS_IOCTL_UNMAP_BUFFER NV_IOCTL_ID(0x41, 0x05)
#define NVHOST_AS_IOCTL_MAP_BUFFER_EX NV_IOCTL_ID(0x41, 0x06)
#define NVHOST_AS_IOCTL_ALLOC_AS NV_IOCTL_ID(0x41, 0x07)
#define NVHOST_AS_IOCTL_GET_VA_REGIONS NV_IOCTL_ID(0x41, 0x08)
#define NVHOST_AS_IOCTL_ALLOC_AS_EX NV_IOCTL_ID(0x41, 0x09)

/* Arguments, in guest layout. BIND_CHANNEL takes a lone u32 channel file,
 * UNMAP_BUFFER a lone u64 GPU address. */
typedef struct Nvhost_As_Alloc_Space_Args {
  uint32_t pages;
  uint32_t page_size;
  uint32_t flags; /* NVHOST_AS_SPACE_* */
  uint32_t padding;
  uint64_t offset; /* in: the address if FIXED, else the alignment. Out: the address */
} Nvhost_As_Alloc_Space_Args;

typedef struct Nvhost_As_Free_Space_Args {
  uint64_t offset;
  uint32_t pages;
  uint32_t page_size;
} Nvhost_As_Free_Space_Args;

typedef struct Nvhost_As_Map_Buffer_Args {
  uint32_t flags; /* NVHOST_AS_MAP_* */
  uint32_t reserved0;
  uint32_t nvmap_handle;
  uint32_t reserved1;
  uint64_t offset; /* in: the address if FIXED. Out: the address */
} Nvhost_As_Map_Buffer_Args;

typedef struct Nvhost_As_Map_Buffer_Ex_Args {
  uint32_t flags; /* NVHOST_AS_MAP_* */
  uint32_t kind;  /* NVHOST_AS_KIND_DEFAULT: the object's own. Ignored */
  uint32_t nvmap_handle;
  uint32_t page_size; /* in/out; 0: the big page size if the object is aligned to it */
  uint64_t buffer_offset;
  uint64_t mapping_size; /* 0: to the end of the object */
  uint64_t offset;       /* in: the address if FIXED or MODIFY, else a minimum alignment
                          * (ignored unless a power of two). Out: the address */
} Nvhost_As_Map_Buffer_Ex_Args;

typedef struct Nvhost_As_Va_Region {
  uint64_t offset;
  uint32_t page_size;
  uint32_t reserved;
  uint64_t pages;
} Nvhost_As_Va_Region;

#define NVHOST_AS_REGION_COUNT 2u /* small pages, then big pages */

typedef struct Nvhost_As_Get_Va_Regions_Args {
  uint64_t buffer_address; /* ignored */
  uint32_t buffer_size;    /* out: sizeof(regions) */
  uint32_t reserved;
  Nvhost_As_Va_Region regions[NVHOST_AS_REGION_COUNT]; /* also in Ioctl3's second out buffer */
} Nvhost_As_Get_Va_Regions_Args;

typedef struct Nvhost_As_Alloc_As_Args {
  uint32_t big_page_size; /* 0: the default */
  int32_t as_file;        /* ignored */
  uint64_t reserved;
} Nvhost_As_Alloc_As_Args;

typedef struct Nvhost_As_Alloc_As_Ex_Args {
  uint32_t big_page_size_or_flags; /* see the file comment */
  int32_t as_file;                 /* ignored */
  uint32_t flags_or_big_page_size;
  uint32_t reserved;
  uint64_t va_range_start; /* all three 0: the defaults below */
  uint64_t va_range_end;
  uint64_t va_range_split;
} Nvhost_As_Alloc_As_Ex_Args;

_Static_assert(sizeof(Nvhost_As_Alloc_Space_Args) == 24 &&
                   sizeof(Nvhost_As_Free_Space_Args) == 16 &&
                   sizeof(Nvhost_As_Map_Buffer_Args) == 24 &&
                   sizeof(Nvhost_As_Map_Buffer_Ex_Args) == 40 &&
                   sizeof(Nvhost_As_Get_Va_Regions_Args) == 64 &&
                   sizeof(Nvhost_As_Alloc_As_Args) == 16 &&
                   sizeof(Nvhost_As_Alloc_As_Ex_Args) == 40,
               "nvhost-as-gpu argument sizes are the ioctl ABI");

#define NVHOST_AS_SPACE_FIXED (1u << 0)
#define NVHOST_AS_SPACE_SPARSE (1u << 1)
#define NVHOST_AS_MAP_FIXED (1u << 0)
#define NVHOST_AS_MAP_CACHEABLE (1u << 2)
#define NVHOST_AS_MAP_MODIFY (1u << 8) /* change the kind of (part of) a mapping */
#define NVHOST_AS_KIND_DEFAULT 0xFFFFFFFFu

#define NVHOST_AS_SMALL_PAGE_BYTES 0x1000u
#define NVHOST_AS_BIG_PAGE_BYTES_64K 0x10000u
#define NVHOST_AS_BIG_PAGE_BYTES_128K 0x20000u /* the default, as in the characteristics */
#define NVHOST_AS_VA_LIMIT ((uint64_t)1 << 40)
/* Where the regions lie when the guest does not say. Voland's choice: the
 * guest is told through GET_VA_REGIONS, and hardware's are not documented
 * in either reference. Address 0 is never handed out. */
#define NVHOST_AS_DEFAULT_START ((uint64_t)0x04000000)
#define NVHOST_AS_DEFAULT_SPLIT ((uint64_t)0x400000000)
#define NVHOST_AS_DEFAULT_END ((uint64_t)0x2000000000)

#define NVHOST_AS_CAPACITY 8u
/* Reservations and mappings, over all address spaces together. */
#define NVHOST_AS_RANGE_CAPACITY 8192u
#define NVHOST_AS_NONE 0xFFFFFFFFu

typedef enum Nvhost_As_Range_Kind {
  NVHOST_AS_RANGE_FREE = 0,
  NVHOST_AS_RANGE_RESERVATION, /* ALLOC_SPACE */
  NVHOST_AS_RANGE_MAPPING,     /* MAP_BUFFER*: holds an nvmap reference */
} Nvhost_As_Range_Kind;

typedef struct Nvhost_As_Range {
  Nvhost_As_Range_Kind kind;
  uint32_t address_space;
  uint64_t offset; /* GPU virtual address */
  uint64_t size;
  uint32_t page_size;
  uint32_t flags;
  /* Mappings only. */
  uint32_t nvmap_handle;
  uint64_t buffer_offset;
} Nvhost_As_Range;

typedef struct Nvhost_Address_Space {
  uint32_t references; /* the open file, plus one per bound channel; 0: free */
  bool initialized;    /* ALLOC_AS or ALLOC_AS_EX done */
  uint32_t big_page_size;
  uint64_t start, split, end;
} Nvhost_Address_Space;

typedef struct Nvhost_As_Table {
  Nvhost_Address_Space spaces[NVHOST_AS_CAPACITY];
  Nvhost_As_Range ranges[NVHOST_AS_RANGE_CAPACITY];
} Nvhost_As_Table;

extern const Nv_Device nvhost_as_gpu_device;

/* A channel's share of the address space. The last release unmaps
 * everything in it. */
void nvhost_as_retain(Nvdrv_Context *nvdrv, uint32_t address_space);
void nvhost_as_release(Nvdrv_Context *nvdrv, uint32_t address_space);

/* The mapping `gpu_va` falls in; NULL if none. */
const Nvhost_As_Range *nvhost_as_find_mapping(const Nvhost_As_Table *table, uint32_t address_space,
                                              uint64_t gpu_va);

/* Ioctl results:
 *   any              INVALID_STATE before ALLOC_AS(_EX), and for a second one
 *   ALLOC_AS_EX      BAD_PARAMETER for a range that is not start < split <
 *                    end <= NVHOST_AS_VA_LIMIT, or not page-aligned
 *   BIND_CHANNEL     BAD_PARAMETER if the file is not a channel;
 *                    INVALID_STATE if that channel is already bound
 *   ALLOC_AS         BAD_PARAMETER for an unsupported big page size
 *   ALLOC_SPACE      BAD_PARAMETER for no pages, a page size that is
 *                    neither of this space's, a bad alignment, or a fixed
 *                    range outside the space;
 *                    INSUFFICIENT_MEMORY if nothing fits, a fixed range is
 *                    taken, or the table is full
 *   FREE_SPACE       BAD_PARAMETER unless it matches a reservation exactly;
 *                    unmaps what is mapped inside it
 *   MAP_BUFFER*      BAD_PARAMETER for an unknown or unallocated object, a
 *                    range outside the object, an unaligned offset, or a
 *                    fixed range that is outside a reservation or overlaps
 *                    a mapping; INSUFFICIENT_MEMORY as above
 *   MODIFY           `offset` is in a mapping, buffer_offset counts from
 *                    there, and mapping_size 0 means to the mapping's end.
 *                    BAD_PARAMETER if one mapping does not cover it all.
 *                    Nothing changes
 *   UNMAP_BUFFER     BAD_PARAMETER if no mapping starts there */

#endif /* SWITCH_HLE_SERVICES_NVDRV_NVHOST_AS_GPU_H */
