/**
 * /dev/nvhost-nvdec and /dev/nvhost-vic: the video decoder and the image
 * compositor that converts its output. See docs/DESIGN.md section 13
 * ("Video decode: NVDEC/VIC"). Both are host1x channels with the same
 * ioctls, so one implementation serves them.
 *
 * THIS IS A STUB: nothing is decoded. A submission's syncpoints complete at
 * once, as SYNCPOINT records in the GPU command ring, so the guest sees them
 * at the next scheduler round and a program waiting for a frame goes on. The
 * command buffers are not read. Until section 13's real decode:
 *   - output surfaces keep whatever the guest left in them. Zeroed NV12 is
 *     green, not black; painting them black needs the command buffers read;
 *   - decode status structures stay unwritten. All zero means "no error" to
 *     the client this was checked against;
 *   - waits inside a command buffer are not honored.
 *
 * Syncpoints. Each engine has one, allocated when its device is first
 * opened and kept until unload, so files of one engine share it.
 * GET_SYNCPOINT returns its ID. (switchbrew says "value"; libnx's clients
 * put the answer in syncpt_incr.syncpt_id.) SUBMIT lists how many times its
 * commands increment each syncpoint and gets back one threshold per fence:
 * fence i is (increments[i].syncpoint_id, thresholds[i]).
 *
 * Device addresses. MAP_CMD_BUFFER gives an nvmap object a 32-bit address
 * that command buffers name it by. Both engines see the same one. Each map
 * is counted per engine; an unmap takes one off, and closing an engine's
 * last file takes off all of that engine's. While any is left the mapping
 * holds one reference to the object. Addresses are Voland's own choice.
 *
 * Ioctls: SUBMIT, GET_SYNCPOINT, GET_WAITBASE, SET_SUBMIT_TIMEOUT,
 * SET_CLK_RATE, GET_CLK_RATE, MAP_CMD_BUFFER, UNMAP_CMD_BUFFER, the _EX
 * forms of SUBMIT, MAP and UNMAP, and SET_NVMAP_FD. There are no events.
 *
 * Checked against switchbrew's NV_services page, libnx 846b36e
 * (nvidia/ioctl/nvchannel.c) and an FFmpeg port that uses both devices
 * through it, December 2026. Not provided: /dev/nvhost-nvjpg, -msenc and
 * -tsec, which stay NV_ERROR_DEVICE_NOT_FOUND.
 */
#ifndef SWITCH_HLE_SERVICES_NVDRV_NVHOST_HOST1X_H
#define SWITCH_HLE_SERVICES_NVDRV_NVHOST_HOST1X_H

#include <stdint.h>

#include "hle/services/nvdrv/nv_device.h"
#include "hle/services/nvdrv/nvmap.h"

#define NVHOST_NVDEC_PATH "/dev/nvhost-nvdec"
#define NVHOST_VIC_PATH "/dev/nvhost-vic"

#define NVHOST_HOST1X_IOCTL_SUBMIT NV_IOCTL_ID(0x00, 0x01)
#define NVHOST_HOST1X_IOCTL_GET_SYNCPOINT NV_IOCTL_ID(0x00, 0x02)
#define NVHOST_HOST1X_IOCTL_GET_WAITBASE NV_IOCTL_ID(0x00, 0x03)
#define NVHOST_HOST1X_IOCTL_SET_SUBMIT_TIMEOUT NV_IOCTL_ID(0x00, 0x07)
#define NVHOST_HOST1X_IOCTL_SET_CLK_RATE NV_IOCTL_ID(0x00, 0x08)
#define NVHOST_HOST1X_IOCTL_MAP_CMD_BUFFER NV_IOCTL_ID(0x00, 0x09)
#define NVHOST_HOST1X_IOCTL_UNMAP_CMD_BUFFER NV_IOCTL_ID(0x00, 0x0A)
#define NVHOST_HOST1X_IOCTL_GET_CLK_RATE_OLD NV_IOCTL_ID(0x00, 0x14) /* before 8.0.0 */
#define NVHOST_HOST1X_IOCTL_GET_CLK_RATE NV_IOCTL_ID(0x00, 0x23)
#define NVHOST_HOST1X_IOCTL_SUBMIT_EX NV_IOCTL_ID(0x00, 0x24)
#define NVHOST_HOST1X_IOCTL_MAP_CMD_BUFFER_EX NV_IOCTL_ID(0x00, 0x25)
#define NVHOST_HOST1X_IOCTL_UNMAP_CMD_BUFFER_EX NV_IOCTL_ID(0x00, 0x26)
#define NVHOST_HOST1X_IOCTL_SET_NVMAP_FD NV_IOCTL_ID(0x48, 0x01)

/* Arguments, in guest layout. SET_SUBMIT_TIMEOUT and SET_NVMAP_FD take a
 * lone u32. */

/* SUBMIT: this header, then packed, in this order:
 *   Nvhost_Host1x_Command_Buffer  [command_buffer_count]
 *   Nvhost_Host1x_Relocation      [relocation_count]
 *   uint32_t relocation shift     [relocation_count]
 *   Nvhost_Host1x_Increment       [increment_count]
 *   uint32_t threshold (out)      [fence_count] */
typedef struct Nvhost_Host1x_Submit_Args {
  uint32_t command_buffer_count;
  uint32_t relocation_count;
  uint32_t increment_count;
  uint32_t fence_count; /* at most increment_count */
} Nvhost_Host1x_Submit_Args;

typedef struct Nvhost_Host1x_Command_Buffer {
  uint32_t nvmap_handle;
  uint32_t offset; /* bytes */
  uint32_t word_count;
} Nvhost_Host1x_Command_Buffer;

typedef struct Nvhost_Host1x_Relocation { /* ignored: there is nothing to patch for */
  uint32_t command_buffer_handle;
  uint32_t command_buffer_offset;
  uint32_t target_handle;
  uint32_t target_offset;
} Nvhost_Host1x_Relocation;

typedef struct Nvhost_Host1x_Increment {
  uint32_t syncpoint_id;
  uint32_t count;
  uint32_t reserved[3];
} Nvhost_Host1x_Increment;

typedef struct Nvhost_Host1x_Get_Args { /* GET_SYNCPOINT, GET_WAITBASE */
  uint32_t index; /* the engine's syncpoint: 0 is the only one. GET_WAITBASE: ignored */
  uint32_t value; /* out: the syncpoint's id; the waitbase, always 0 */
} Nvhost_Host1x_Get_Args;

typedef struct Nvhost_Host1x_Clock_Args {
  uint32_t rate_khz;
  uint32_t module_id; /* ignored: a file has one engine */
} Nvhost_Host1x_Clock_Args;

/* MAP and UNMAP: this header, then `count` Nvhost_Host1x_Buffer. */
typedef struct Nvhost_Host1x_Map_Args {
  uint32_t count;
  uint32_t reserved;
  uint8_t compressed; /* ignored */
  uint8_t padding[3];
} Nvhost_Host1x_Map_Args;

typedef struct Nvhost_Host1x_Buffer {
  uint32_t nvmap_handle;
  uint32_t address; /* MAP out; UNMAP: ignored */
} Nvhost_Host1x_Buffer;

_Static_assert(sizeof(Nvhost_Host1x_Submit_Args) == 16 &&
                   sizeof(Nvhost_Host1x_Command_Buffer) == 12 &&
                   sizeof(Nvhost_Host1x_Relocation) == 16 &&
                   sizeof(Nvhost_Host1x_Increment) == 20 &&
                   sizeof(Nvhost_Host1x_Get_Args) == 8 &&
                   sizeof(Nvhost_Host1x_Clock_Args) == 8 &&
                   sizeof(Nvhost_Host1x_Map_Args) == 12 && sizeof(Nvhost_Host1x_Buffer) == 8,
               "host1x channel argument sizes are the ioctl ABI");

/* Device addresses: [start, 4 GiB), first fit. Never 0, which clients take
 * to mean "not mapped"; aligned as the object is, and at least this much,
 * because the engines' registers hold addresses shifted right by 8. */
#define NVHOST_HOST1X_ADDRESS_START 0x10000000u
#define NVHOST_HOST1X_ADDRESS_LIMIT ((uint64_t)1 << 32)
#define NVHOST_HOST1X_ADDRESS_ALIGN NVMAP_PAGE_BYTES

/* What GET_CLK_RATE answers until SET_CLK_RATE. Voland's choice: neither
 * reference documents hardware's. Not 0, which a client may divide by. */
#define NVHOST_HOST1X_DEFAULT_CLOCK_KHZ 408000u

/* An open file's instance is its engine. */
typedef enum Nvhost_Host1x_Engine_Id {
  NVHOST_HOST1X_NVDEC = 0,
  NVHOST_HOST1X_VIC,
  NVHOST_HOST1X_ENGINE_COUNT,
} Nvhost_Host1x_Engine_Id;

typedef struct Nvhost_Host1x_Engine {
  uint32_t open_files;
  uint32_t syncpoint_id; /* SYNCPOINT_NONE until first opened */
  uint32_t clock_khz;    /* 0 until set */
  /* Settings: stored only. */
  uint32_t nvmap_file;
  uint32_t submit_timeout;
} Nvhost_Host1x_Engine;

typedef struct Nvhost_Host1x_Mapping {
  uint32_t address; /* 0: not mapped */
  uint32_t size;    /* the object's, rounded up to a page */
  uint32_t maps[NVHOST_HOST1X_ENGINE_COUNT];
} Nvhost_Host1x_Mapping;

/* All zero is the initial state. */
typedef struct Nvhost_Host1x {
  Nvhost_Host1x_Engine engines[NVHOST_HOST1X_ENGINE_COUNT];
  Nvhost_Host1x_Mapping mappings[NVMAP_CAPACITY]; /* nvmap handle n is mappings[n - 1] */
} Nvhost_Host1x;

extern const Nv_Device nvhost_nvdec_device;
extern const Nv_Device nvhost_vic_device;

/* Results:
 *   Open           INSUFFICIENT_MEMORY with no syncpoint left
 *   SUBMIT*        checked in full before anything is submitted.
 *                  INVALID_SIZE if the lists do not fit the argument;
 *                  BAD_PARAMETER for a command buffer handle that names no
 *                  object, a syncpoint that is not allocated, more fences
 *                  than increments, or 2^31 increments or more in all.
 *                  BUSY if the command ring has no room for every record
 *   GET_SYNCPOINT  BAD_PARAMETER for an index other than 0
 *   MAP*           all or nothing. INVALID_SIZE as above; BAD_PARAMETER for
 *                  a handle that names no object; INVALID_STATE for one
 *                  without memory (nvmap ALLOC); INSUFFICIENT_MEMORY with no
 *                  address range left
 *   UNMAP*         INVALID_SIZE as above; else unmaps what it can.
 *                  BAD_PARAMETER if any was not mapped by this engine
 *   SET_NVMAP_FD   BAD_PARAMETER if the file is not an open /dev/nvmap */

#endif /* SWITCH_HLE_SERVICES_NVDRV_NVHOST_HOST1X_H */
