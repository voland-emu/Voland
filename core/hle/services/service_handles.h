/**
 * What services hand to the guest as handles: events they signal and shared
 * memory they write. One definition for vi, applet and time, and for hid
 * when it lands.
 *
 * Both kinds are per program: hle_reset_process_state drops them, so a
 * service's reset only forgets its slot numbers.
 */
#ifndef SWITCH_HLE_SERVICES_SERVICE_HANDLES_H
#define SWITCH_HLE_SERVICES_SERVICE_HANDLES_H

#include <stdbool.h>
#include <stdint.h>

#include "hle/hle.h"
#include "hle/kernel/ipc.h"

/* ------------------------------------------------------------------ */
/* Events. The service keeps the writable half.                        */
/* ------------------------------------------------------------------ */

/* An event whose writable half the service holds; EVENT_NO_SLOT if none is
 * left. destroy gives that half up: the guest's handles stay valid. */
uint32_t service_event_create(HLE_Context *hle);
void service_event_destroy(HLE_Context *hle, uint32_t slot);

/* Adds a copy handle for the readable half of the event in *slot to `res`,
 * creating the event first if *slot is EVENT_NO_SLOT. Each call opens a new
 * handle on the same event.
 *   HLE_RESULT_LIMIT_REACHED   no free event
 *   HLE_RESULT_OUT_OF_HANDLES  the guest's table is full
 * On failure no handle is open; an event just made stays for next time. */
HLE_Service_Result service_event_respond(HLE_Context *hle, uint32_t *slot, IPC_Response *res);

/* Signals or clears the event, waking its waiters on a signal. No-ops for
 * EVENT_NO_SLOT: the guest never asked for it. */
void service_event_signal(HLE_Context *hle, uint32_t slot);
void service_event_clear(HLE_Context *hle, uint32_t slot);
/* True while the guest holds a handle on the readable half. */
bool service_event_is_held(HLE_Context *hle, uint32_t slot);

/* ------------------------------------------------------------------ */
/* Shared memory.                                                      */
/* ------------------------------------------------------------------ */

/* A new object of `size` bytes (page multiple), zeroed, which the guest may
 * map with `guest_perm` only.
 *   RESULT_INVALID_ARGUMENT  NULL; bad size or permission
 *   RESULT_OUT_OF_MEMORY     no free slot, or no shared pages left */
Error service_shared_memory_create(HLE_Context *hle, uint64_t size, uint32_t guest_perm,
                                   uint32_t *out_slot);

/* Its bytes, for the owning service to write. The pointer stays valid until
 * the program is unloaded, whatever the guest maps. NULL for a FREE slot. */
uint8_t *service_shared_memory_bytes(HLE_Context *hle, uint32_t slot);

/* Adds a copy handle for the object to `res`. HLE_RESULT_OUT_OF_HANDLES if
 * the guest's table is full. */
HLE_Service_Result service_shared_memory_respond(HLE_Context *hle, uint32_t slot,
                                                 IPC_Response *res);

#endif /* SWITCH_HLE_SERVICES_SERVICE_HANDLES_H */
