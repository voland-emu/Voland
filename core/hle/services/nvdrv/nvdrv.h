/**
 * nvdrv: the NVIDIA driver service (INvDrvServices). See docs/DESIGN.md
 * section 12 (priority list, item 6), section 13 ("CPU<->GPU split") and
 * section 25 Phase 3 ("Minimal nvdrv stub").
 *
 * The service is a small file API: Open a /dev node, Ioctl it, Close it,
 * QueryEvent to get a kernel event from it. This file is that API and the
 * state behind it; each node has its own header:
 *
 *   /dev/nvmap            nvmap.h
 *   /dev/nvhost-ctrl      nvhost_ctrl.h      syncpoints and fence events
 *   /dev/nvhost-ctrl-gpu  nvhost_ctrl_gpu.h  GPU properties
 *   /dev/nvhost-as-gpu    nvhost_as_gpu.h    GPU address spaces
 *   /dev/nvhost-gpu       nvhost_gpu.h       channels and submission
 *   /dev/nvhost-nvdec     nvhost_host1x.h    video decoder (stub)
 *   /dev/nvhost-vic       nvhost_host1x.h    video image compositor (stub)
 *
 * Any other path is NV_ERROR_DEVICE_NOT_FOUND, logged.
 *
 * Registered as nvdrv, nvdrv:a, nvdrv:s and nvdrv:t, one interface and one
 * state. Which nodes each may open on Horizon is not enforced.
 *
 * Errors. Every command succeeds as CMIF and carries an Nv_Error in its
 * payload, which is what clients test. An unknown ioctl is
 * NV_ERROR_NOT_IMPLEMENTED, logged with its request word (section 12:
 * never a silent success). Files and ioctls need Initialize first
 * (NV_ERROR_NOT_INITIALIZED); a file that is not open is
 * NV_ERROR_BAD_PARAMETER. A guest buffer that cannot be read or written
 * fails the command itself, with ipc_buffer_read's Result.
 *
 * Commands not implemented: MapSharedMem, GetStatus, DumpStatus,
 * InitializeDevtools.
 *
 * Initialize takes the transfer memory that nvInitialize creates (svc_memory.h),
 * on Horizon the driver's own heap. It checks only that the handle is open,
 * keeps no reference and never touches the memory; the handle stays the
 * guest's to close.
 */
#ifndef SWITCH_HLE_SERVICES_NVDRV_NVDRV_H
#define SWITCH_HLE_SERVICES_NVDRV_NVDRV_H

#include <stdbool.h>
#include <stdint.h>

#include "common/result.h"
#include "gpu/decoder.h"
#include "hle/hle.h"
#include "hle/services/nvdrv/nv_device.h"
#include "hle/services/nvdrv/nvhost_as_gpu.h"
#include "hle/services/nvdrv/nvhost_ctrl.h"
#include "hle/services/nvdrv/nvhost_ctrl_gpu.h"
#include "hle/services/nvdrv/nvhost_gpu.h"
#include "hle/services/nvdrv/nvhost_host1x.h"
#include "hle/services/nvdrv/nvmap.h"
#include "hle/services/nvdrv/syncpoint.h"
#include "hle/services/sm/sm.h"

#define NVDRV_CMD_OPEN ((uint32_t)0)
#define NVDRV_CMD_IOCTL ((uint32_t)1)
#define NVDRV_CMD_CLOSE ((uint32_t)2)
#define NVDRV_CMD_INITIALIZE ((uint32_t)3)
#define NVDRV_CMD_QUERY_EVENT ((uint32_t)4)
/* Stubs (section 12 allowlist): Voland has no applet resource users and no
 * graphics firmware memory. */
#define NVDRV_CMD_SET_ARUID_WITHOUT_CHECK ((uint32_t)7)
#define NVDRV_CMD_SET_ARUID ((uint32_t)8)
#define NVDRV_CMD_IOCTL2 ((uint32_t)11)
#define NVDRV_CMD_IOCTL3 ((uint32_t)12)
#define NVDRV_CMD_SET_FIRMWARE_MEMORY_MARGIN ((uint32_t)13)

/* 0: clients send every buffer mapped (A/B). Both forms are accepted
 * whatever this says. */
#define NVDRV_POINTER_BUFFER_BYTES ((uint16_t)0)

#define NVDRV_MAX_PATH_BYTES 64u /* longer: DEVICE_NOT_FOUND */
#define NVDRV_MAX_FILES 64u      /* all open: INSUFFICIENT_MEMORY */

/* File n is files[n - 1], lowest free first; 0 is never a file. */
typedef struct Nvdrv_File {
  const Nv_Device *device; /* NULL: free */
  uint32_t instance;
} Nvdrv_File;

struct Nvdrv_Context {
  HLE_Context *hle; /* guest memory, events, handles, scheduler */
  bool initialized; /* Initialize received */
  Nvdrv_File files[NVDRV_MAX_FILES];
  Syncpoint_Table syncpoints;
  Nvmap_Table nvmap;
  Nvhost_Ctrl ctrl;
  Nvhost_As_Table address_spaces;
  Nvhost_Channel_Table channels;
  Nvhost_Host1x host1x;
  Gpu_Decoder gpu; /* what channels and address spaces feed */
  /* Whether another thread empties the command ring. If not, nvdrv_update
   * does. Survives nvdrv_reset. */
  bool ring_consumer_is_external;
  /* The argument of the ioctl being handled; 16 KiB is too much stack. One
   * is enough: a handler never yields. */
  uint64_t argument[NV_IOCTL_MAX_ARGUMENT_BYTES / sizeof(uint64_t)];
};

/* `hle` must outlive the context. */
void nvdrv_init(Nvdrv_Context *nvdrv, HLE_Context *hle);

/* Hands the command ring to another thread, or takes it back. Only with no
 * program loaded and nvdrv_is_gpu_idle(). */
void nvdrv_set_external_ring_consumer(Nvdrv_Context *nvdrv, bool external);

/* Whether the command ring's consumer is done with every record, so nothing
 * touches guest memory behind the core's back. Applies the completion ring as
 * nvdrv_update does: a consumer that finds it full waits for that. Something
 * drawn but not fenced is brought to guest memory first (gpu_decoder_settle),
 * so this can say no once more after the ring ran empty. */
bool nvdrv_is_gpu_idle(Nvdrv_Context *nvdrv);

/* Everything back to its state after nvdrv_init, and both GPU rings empty.
 * With an external consumer the command ring must be empty already
 * (nvdrv_is_gpu_idle); it is then left as it is.
 * Called on program unload, BEFORE hle_reset_process_state, which then drops
 * the kernel events nvdrv held. */
void nvdrv_reset(Nvdrv_Context *nvdrv);

/* Registers the four names. sm_register_service's errors. */
Error nvdrv_register(Nvdrv_Context *nvdrv, SM_Context *sm);

/* The scheduler's round handler (scheduler.h) calls this. In turn, until
 * nothing moves or the round's share of decoding is used up:
 *   - decode queued pushbuffers (gpu/decoder.h);
 *   - carry out the records (gpu/executor.h), unless another thread does;
 *   - apply the completion ring: advance each syncpoint, then signal the
 *     fence events it reached. An id out of range is logged and dropped.
 * `now` is virtual time, for semaphore timestamps. */
void nvdrv_update(Nvdrv_Context *nvdrv, uint64_t now);
/* One scheduler round after `now` if a channel has decoding left to do,
 * UINT64_MAX if not. For the scheduler's deadline handler: idle time passes
 * while the GPU works, a round's share at a time. In deterministic mode the
 * same goes while an external consumer has records left: a guest that waits
 * for a fence must not sleep past its timeout before the GPU had a turn. */
uint64_t nvdrv_next_deadline(const Nvdrv_Context *nvdrv, uint64_t now);

/* The instance behind `file` if it is open on `device`. For ioctls that
 * name another file (BIND_CHANNEL, SET_NVMAP_FD). */
bool nvdrv_file_instance(const Nvdrv_Context *nvdrv, uint32_t file, const Nv_Device *device,
                         uint32_t *out_instance);

extern const Service_Interface nvdrv_interface;

#endif /* SWITCH_HLE_SERVICES_NVDRV_NVDRV_H */
