/**
 * What every nvdrv device node shares: driver error codes, the ioctl
 * request encoding, and the device interface nvdrv.c dispatches through.
 * See docs/DESIGN.md section 12, item 6.
 *
 * Checked against switchbrew's NV_services page and libnx 846b36e
 * (services/nv.c, nvidia/ioctl.h, nvidia/ioctl/), December 2026.
 */
#ifndef SWITCH_HLE_SERVICES_NVDRV_NV_DEVICE_H
#define SWITCH_HLE_SERVICES_NVDRV_NV_DEVICE_H

#include <stdbool.h>
#include <stdint.h>

#include "hle/kernel/ipc.h"

/* The driver's own error space. It travels in the response payload next to
 * a successful CMIF Result; it is not a Horizon Result. */
typedef enum Nv_Error {
  NV_ERROR_SUCCESS = 0x0,
  NV_ERROR_NOT_IMPLEMENTED = 0x1,
  NV_ERROR_NOT_SUPPORTED = 0x2,
  NV_ERROR_NOT_INITIALIZED = 0x3,
  NV_ERROR_BAD_PARAMETER = 0x4,
  NV_ERROR_TIMEOUT = 0x5,
  NV_ERROR_INSUFFICIENT_MEMORY = 0x6,
  NV_ERROR_INVALID_STATE = 0x8,
  NV_ERROR_INVALID_ADDRESS = 0x9,
  NV_ERROR_INVALID_SIZE = 0xA,
  NV_ERROR_BAD_VALUE = 0xB,
  NV_ERROR_ALREADY_ALLOCATED = 0xD,
  NV_ERROR_BUSY = 0xE,
  NV_ERROR_DEVICE_NOT_FOUND = 0x30011,
} Nv_Error;

/* Request word: number [0:8), group [8:16), argument size [16:30),
 * direction [30:32), as in Linux.
 *
 * Handlers are matched on group and number ALONE. The direction differs
 * between clients (switchbrew lists SYNCPT_INCR as 0x40040015, libnx sends
 * 0xC0040015) and the size is variable for some requests. The direction
 * still decides which buffers are copied, and the size is checked against
 * the handler's minimum. */
#define NV_IOCTL_ID_MASK 0xFFFFu
#define NV_IOCTL_SIZE_SHIFT 16u
#define NV_IOCTL_SIZE_MASK 0x3FFFu
#define NV_IOCTL_DIRECTION_IN_BIT (1u << 30)  /* the guest passes the argument */
#define NV_IOCTL_DIRECTION_OUT_BIT (1u << 31) /* the guest reads it back */
#define NV_IOCTL_MAX_ARGUMENT_BYTES (NV_IOCTL_SIZE_MASK + 1u)
#define NV_IOCTL_ID(group, number) (((uint32_t)(group) << 8) | (uint32_t)(number))

/* One ioctl on its way through a device. */
typedef struct Nv_Ioctl {
  uint32_t request;
  /* The argument, copied from the guest (zeroes if it passes none).
   * Handlers read and write it in place. It is copied back whenever the
   * request has the out direction, EVEN IF the handler fails: event waits
   * return their event id along with NV_ERROR_TIMEOUT. */
  uint8_t *argument;
  uint32_t argument_size;
  /* Ioctl2's second in buffer and Ioctl3's second out buffer; size 0 for
   * none. Untrusted: read and written through ipc_buffer_* with `ipc`. A
   * handler that cannot answers NV_ERROR_INVALID_ADDRESS. */
  IPC_Buffer inline_in;
  IPC_Buffer inline_out;
  const IPC_Request *ipc;
} Nv_Ioctl;

typedef struct Nvdrv_Context Nvdrv_Context; /* nvdrv.h, which includes this header */

typedef struct Nv_Ioctl_Handler {
  uint32_t id;            /* NV_IOCTL_ID */
  uint32_t argument_size; /* the least the handler needs: NV_ERROR_INVALID_SIZE below it */
  Nv_Error (*handle)(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl);
  const char *name; /* for logs */
} Nv_Ioctl_Handler;

/* One /dev node. `instance` is the device's own index for what an open
 * file refers to (an address space, a channel), 0 if it has none. */
typedef struct Nv_Device {
  const char *path;
  const Nv_Ioctl_Handler *handlers; /* sorted by id, bsearch'd */
  uint32_t handler_count;
  /* NULL: nothing to do, instance 0. */
  Nv_Error (*open)(Nvdrv_Context *nvdrv, uint32_t *out_instance);
  void (*close)(Nvdrv_Context *nvdrv, uint32_t instance);
  /* The Event_Pool slot behind `event_id`. NULL: the device has no events
   * (NV_ERROR_BAD_PARAMETER, as for an unknown id). */
  Nv_Error (*query_event)(Nvdrv_Context *nvdrv, uint32_t instance, uint32_t event_id,
                          uint32_t *out_event_slot);
} Nv_Device;

#endif /* SWITCH_HLE_SERVICES_NVDRV_NV_DEVICE_H */
