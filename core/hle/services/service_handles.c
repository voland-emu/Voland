/**
 * Events and shared memory as services hand them out. See service_handles.h.
 */
#include "hle/services/service_handles.h"

#include <string.h>

#include "common/assert.h"
#include "common/vmm.h"
#include "hle/kernel/svc_sync.h"

uint32_t service_event_create(HLE_Context *hle) {
  svc_sync_sweep_events(hle);
  const uint32_t slot = event_pool_create(&hle->events);
  /* No handle on the readable half yet. */
  if (slot != EVENT_NO_SLOT) (void)event_pool_release_half(&hle->events, slot, true);
  return slot;
}

void service_event_destroy(HLE_Context *hle, uint32_t slot) {
  (void)event_pool_release_half(&hle->events, slot, false);
  svc_sync_sweep_events(hle);
}

HLE_Service_Result service_event_respond(HLE_Context *hle, uint32_t *slot, IPC_Response *res) {
  if (*slot == EVENT_NO_SLOT) *slot = service_event_create(hle);
  if (*slot == EVENT_NO_SLOT) return HLE_RESULT_LIMIT_REACHED;
  uint32_t handle = HANDLE_INVALID;
  if (!error_is_ok(handle_table_add(&hle->handles, KERNEL_OBJECT_READABLE_EVENT, *slot, &handle))) {
    return HLE_RESULT_OUT_OF_HANDLES;
  }
  const bool opened =
      event_pool_add_readable(&hle->events, *slot) && ipc_response_add_copy_handle(res, handle);
  SWITCH_ASSERT_ALWAYS(opened, "a service gave out an event it does not hold");
  return HLE_RESULT_SUCCESS;
}

void service_event_signal(HLE_Context *hle, uint32_t slot) {
  if (slot != EVENT_NO_SLOT) (void)hle_event_signal(hle, slot);
}

void service_event_clear(HLE_Context *hle, uint32_t slot) {
  if (slot != EVENT_NO_SLOT) (void)hle_event_clear(hle, slot);
}

bool service_event_is_held(HLE_Context *hle, uint32_t slot) {
  if (slot == EVENT_NO_SLOT) return false;
  const Kernel_Event *event = event_pool_get(&hle->events, slot);
  return event && event->readable_open;
}

Error service_shared_memory_create(HLE_Context *hle, uint64_t size, uint32_t guest_perm,
                                   uint32_t *out_slot) {
  if (!hle || !hle->shared_pages || !out_slot || size == 0 || (size & VMM_PAGE_OFFSET_MASK) != 0 ||
      (guest_perm != VMM_PERM_R && guest_perm != VMM_PERM_RW)) {
    return ERR(RESULT_INVALID_ARGUMENT, "service_shared_memory_create: bad argument");
  }
  const uint64_t page_count = size >> VMM_PAGE_BITS;
  uint64_t pa = 0;
  Error err = page_allocator_allocate(hle->shared_pages, page_count, &pa);
  if (!error_is_ok(err)) return err;
  uint8_t *bytes = NULL;
  err = vmm_physical_to_host(hle->vmm, pa, size, &bytes);
  SWITCH_ASSERT_ALWAYS(error_is_ok(err), "shared pages lie outside guest RAM");
  const uint32_t slot = shared_memory_pool_create(&hle->shared_memory, pa, size, guest_perm);
  if (slot == SHARED_MEMORY_NO_SLOT) {
    err = page_allocator_free(hle->shared_pages, pa, page_count);
    SWITCH_ASSERT_ALWAYS(error_is_ok(err), "shared memory: rollback of pages just taken failed");
    return ERR(RESULT_OUT_OF_MEMORY, "service_shared_memory_create: no free object");
  }
  memset(bytes, 0, (size_t)size);
  *out_slot = slot;
  return OK;
}

uint8_t *service_shared_memory_bytes(HLE_Context *hle, uint32_t slot) {
  const Shared_Memory *memory = shared_memory_pool_get(&hle->shared_memory, slot);
  if (!memory) return NULL;
  uint8_t *bytes = NULL;
  const Error err = vmm_physical_to_host(hle->vmm, memory->pa, memory->size, &bytes);
  SWITCH_ASSERT_ALWAYS(error_is_ok(err), "shared pages lie outside guest RAM");
  return bytes;
}

HLE_Service_Result service_shared_memory_respond(HLE_Context *hle, uint32_t slot,
                                                 IPC_Response *res) {
  SWITCH_ASSERT_ALWAYS(shared_memory_pool_get(&hle->shared_memory, slot) != NULL,
                       "a service gave out shared memory it does not have");
  uint32_t handle = HANDLE_INVALID;
  if (!error_is_ok(handle_table_add(&hle->handles, KERNEL_OBJECT_SHARED_MEMORY, slot, &handle))) {
    return HLE_RESULT_OUT_OF_HANDLES;
  }
  const bool added = ipc_response_add_copy_handle(res, handle);
  SWITCH_ASSERT_ALWAYS(added, "one copy handle did not fit a response");
  return HLE_RESULT_SUCCESS;
}
