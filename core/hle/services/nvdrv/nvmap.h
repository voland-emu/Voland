/**
 * /dev/nvmap: names for guest memory the GPU may use. See docs/DESIGN.md
 * section 12, item 6.
 *
 * An object is created with a size, then ALLOC attaches guest memory to
 * it: on Horizon the application always supplies the memory, so nothing is
 * allocated here and no guest byte is touched. The rest of the driver, and
 * later vi:, refers to the object by handle.
 *
 * Objects are reference counted: one for CREATE, one per FROM_ID, one per
 * GPU mapping (nvhost_as_gpu.h), one while it has a device address
 * (nvhost_host1x.h). FREE drops one. The memory stays the guest's
 * throughout.
 *
 * On Horizon an id is global and a handle is per process. Voland has one
 * process, so they are the same number.
 *
 * Ioctls: CREATE, FROM_ID, ALLOC, FREE, PARAM, GET_ID. Those switchbrew
 * lists as NotSupported on hardware (CLAIM, MMAP, WRITE, READ, PIN_MULT,
 * UNPIN_MULT, CACHE, the IVC ids, the tag label, RESERVE) answer
 * NV_ERROR_NOT_SUPPORTED here too. The ARUID ones are not implemented.
 *
 * Deviations:
 *   - Mapping an object does not mark its pages DeviceShared, since
 *     SetMemoryAttribute (0x03) is not implemented.
 *   - Closing an nvmap file leaves its objects alone; they go on unload.
 */
#ifndef SWITCH_HLE_SERVICES_NVDRV_NVMAP_H
#define SWITCH_HLE_SERVICES_NVDRV_NVMAP_H

#include "hle/services/nvdrv/nv_device.h"

#define NVMAP_PATH "/dev/nvmap"

#define NVMAP_IOCTL_CREATE NV_IOCTL_ID(0x01, 0x01)
#define NVMAP_IOCTL_FROM_ID NV_IOCTL_ID(0x01, 0x03)
#define NVMAP_IOCTL_ALLOC NV_IOCTL_ID(0x01, 0x04)
#define NVMAP_IOCTL_FREE NV_IOCTL_ID(0x01, 0x05)
#define NVMAP_IOCTL_PARAM NV_IOCTL_ID(0x01, 0x09)
#define NVMAP_IOCTL_GET_ID NV_IOCTL_ID(0x01, 0x0E)

/* Arguments, in guest layout. */
typedef struct Nvmap_Create_Args {
  uint32_t size;   /* in */
  uint32_t handle; /* out */
} Nvmap_Create_Args;

typedef struct Nvmap_From_Id_Args {
  uint32_t id;     /* in */
  uint32_t handle; /* out */
} Nvmap_From_Id_Args;

typedef struct Nvmap_Alloc_Args {
  uint32_t handle;
  uint32_t heap_mask; /* ignored */
  uint32_t flags;     /* NVMAP_FLAG_* */
  uint32_t align;     /* in/out: 0 or a power of two; raised to a page */
  uint8_t kind;
  uint8_t padding[7];
  uint64_t address; /* guest VA, page-aligned */
} Nvmap_Alloc_Args;

typedef struct Nvmap_Free_Args {
  uint32_t handle;
  uint32_t padding;
  uint64_t address; /* out: the memory, or 0 while references remain */
  uint32_t size;    /* out */
  uint32_t flags;   /* out: NVMAP_FREE_WAS_UNCACHED */
} Nvmap_Free_Args;

typedef struct Nvmap_Param_Args {
  uint32_t handle;
  uint32_t param;  /* Nvmap_Param */
  uint32_t result; /* out */
} Nvmap_Param_Args;

typedef struct Nvmap_Get_Id_Args {
  uint32_t id; /* out; NVMAP_INVALID_ID on error */
  uint32_t handle;
} Nvmap_Get_Id_Args;

_Static_assert(sizeof(Nvmap_Create_Args) == 8 && sizeof(Nvmap_From_Id_Args) == 8 &&
                   sizeof(Nvmap_Alloc_Args) == 32 && sizeof(Nvmap_Free_Args) == 24 &&
                   sizeof(Nvmap_Param_Args) == 12 && sizeof(Nvmap_Get_Id_Args) == 8,
               "nvmap argument sizes are the ioctl ABI");

#define NVMAP_FLAG_WRITABLE (1u << 0)
#define NVMAP_FLAG_UNCACHED (1u << 1)
#define NVMAP_FREE_WAS_UNCACHED 1u
#define NVMAP_INVALID_ID 0xFFFFFFFFu
#define NVMAP_PAGE_BYTES 0x1000u
/* What PARAM_HEAP always answers. */
#define NVMAP_HEAP_CARVEOUT 0x40000000u

typedef enum Nvmap_Param {
  NVMAP_PARAM_SIZE = 1,
  NVMAP_PARAM_ALIGNMENT = 2,
  NVMAP_PARAM_BASE = 3, /* always an error */
  NVMAP_PARAM_HEAP = 4,
  NVMAP_PARAM_KIND = 5,
} Nvmap_Param;

#define NVMAP_CAPACITY 4096u

typedef struct Nvmap_Object {
  uint32_t references; /* 0: free slot */
  uint32_t size;       /* as created; mappings round it up to a page */
  uint32_t align;
  uint32_t flags;
  uint64_t address; /* guest VA; 0 until ALLOC */
  uint8_t kind;
} Nvmap_Object;

typedef struct Nvmap_Table {
  Nvmap_Object objects[NVMAP_CAPACITY]; /* handle n is objects[n - 1]; 0 is never a handle */
} Nvmap_Table;

extern const Nv_Device nvmap_device;

void nvmap_table_init(Nvmap_Table *table);

/* The live object `handle` names; NULL if none. For the GPU address space,
 * and vi: (Phase 4). */
const Nvmap_Object *nvmap_find(const Nvmap_Table *table, uint32_t handle);
/* A GPU mapping's reference. retain is false for a handle that names
 * nothing. */
bool nvmap_retain(Nvmap_Table *table, uint32_t handle);
void nvmap_release(Nvmap_Table *table, uint32_t handle);

/* Ioctl results:
 *   CREATE   BAD_PARAMETER for size 0; INSUFFICIENT_MEMORY if full
 *   ALLOC    BAD_PARAMETER for an unknown handle, a bad alignment or an
 *            unaligned or null address; ALREADY_ALLOCATED the second time.
 *            Whether the address is mapped is checked by whoever reads it
 *   others   BAD_PARAMETER for an unknown handle, id or param */

#endif /* SWITCH_HLE_SERVICES_NVDRV_NVMAP_H */
