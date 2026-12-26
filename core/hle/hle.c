#include "hle/hle.h"
#include "common/assert.h"
#include "common/log.h"
#include "hle/kernel/svc_info.h"
#include "hle/kernel/svc_ipc.h"
#include "hle/kernel/svc_memory.h"
#include "hle/kernel/svc_sync.h"
#include "hle/kernel/svc_thread.h"

#include <stddef.h>

void hle_context_init(HLE_Context *context, const CPU_Backend *backend,
                      VMM_Context *vmm, Process *process, Page_Allocator *pages)
{
  SWITCH_ASSERT_ALWAYS(context != NULL, "hle_context_init: context is NULL");
  SWITCH_ASSERT_ALWAYS(backend != NULL, "hle_context_init: backend is NULL");
  context->cpu_backend = backend;
  context->vmm = vmm;
  context->process = process;
  context->pages = pages;
  context->shared_pages = NULL;
  context->svc_call_count = 0;
  context->scheduler = NULL;
  context->threads = NULL;
  /* Unbound until the owner binds it (emulator.c binds sm's object);
   * ConnectToNamedPort on an unbound object answers NOT_IMPLEMENTED
   * through ipc_dispatch rather than crashing. */
  context->sm_object = (Service_Object){.interface = NULL, .instance = NULL};
  /* Storage from the caller, not yet ours: nothing in it to release. */
  ipc_session_table_init(&context->sessions);
  transfer_memory_pool_init(&context->transfer_memory);
  shared_memory_pool_init(&context->shared_memory);
  hle_reset_process_state(context);
}

void hle_reset_process_state(HLE_Context *context)
{
  SWITCH_ASSERT_ALWAYS(context != NULL, "hle_reset_process_state: context is NULL");
  handle_table_init(&context->handles);
  event_pool_init(&context->events);
  svc_release_all_transfer_memory(context);
  svc_release_all_shared_memory(context);
  context->next_sync_seq = 0;
  ipc_session_table_reset(&context->sessions);
}

static const char *svc_name(uint32_t swi)
{
  switch (swi)
  {
  case 0x01:
    return "SetHeapSize";
  case 0x02:
    return "SetMemoryPermission";
  case 0x03:
    return "SetMemoryAttribute";
  case 0x04:
    return "MapMemory";
  case 0x05:
    return "UnmapMemory";
  case 0x06:
    return "QueryMemory";
  case 0x07:
    return "ExitProcess";
  case 0x08:
    return "CreateThread";
  case 0x09:
    return "StartThread";
  case 0x0A:
    return "ExitThread";
  case 0x0B:
    return "SleepThread";
  case 0x0C:
    return "GetThreadPriority";
  case 0x0D:
    return "SetThreadPriority";
  case 0x0E:
    return "GetThreadCoreMask";
  case 0x0F:
    return "SetThreadCoreMask";
  case 0x10:
    return "GetCurrentProcessorNumber";
  case 0x11:
    return "SignalEvent";
  case 0x12:
    return "ClearEvent";
  case 0x13:
    return "MapSharedMemory";
  case 0x14:
    return "UnmapSharedMemory";
  case 0x15:
    return "CreateTransferMemory";
  case 0x16:
    return "CloseHandle";
  case 0x17:
    return "ResetSignal";
  case 0x18:
    return "WaitSynchronization";
  case 0x19:
    return "CancelSynchronization";
  case 0x1A:
    return "ArbitrateLock";
  case 0x1B:
    return "ArbitrateUnlock";
  case 0x1C:
    return "WaitProcessWideKeyAtomic";
  case 0x1D:
    return "SignalProcessWideKey";
  case 0x1F:
    return "ConnectToNamedPort";
  case 0x21:
    return "SendSyncRequest";
  case 0x22:
    return "SendSyncRequestWithUserBuffer";
  case 0x26:
    return "Break";
  case 0x25:
    return "GetThreadId";
  case 0x29:
    return "GetInfo";
  case 0x45:
    return "CreateEvent";
  case 0x51:
    return "MapTransferMemory";
  case 0x52:
    return "UnmapTransferMemory";
  default:
    return "<unknown>";
  }
}

void hle_on_svc(CPU_State *cpu_state, uint32_t swi, void *userdata)
{
  HLE_Context *context = (HLE_Context *)userdata;
  SWITCH_ASSERT_ALWAYS(context != NULL, "hle_on_svc: context is NULL");
  SWITCH_ASSERT_ALWAYS(context->cpu_backend != NULL, "hle_on_svc: backend is NULL");

  const CPU_Backend *cpu = context->cpu_backend;
  CPU_Register_File *regs = cpu->get_register_file(cpu_state);

  context->svc_call_count++;

  /* Handlers below that call vmm_guest_to_host bracket each individual
   * call in its own vmm_borrow_scope_begin/end, right where it happens
   * (svc_memory.c) - NOT one scope around this whole dispatch. A
   * dispatch-wide scope was tried first and immediately hit vmm's debug
   * borrow cap (VMM_DEBUG_MAX_BORROWS=64, vmm.c): SetHeapSize's shrink
   * path can call vmm_guest_to_host once per released page, hundreds of
   * times in one call, and the cap exists to catch a handler that LEAKS
   * borrows, not to size a loop's borrow budget. Scoping tightly around
   * each call keeps at most one borrow live at a time regardless of how
   * many pages a handler walks. */

  /* §12's dispatch table: the memory SVCs (hle/kernel/svc_memory.h),
   * the IPC SVCs (hle/kernel/svc_ipc.h), the thread SVCs and CloseHandle
   * (hle/kernel/svc_thread.h, v3.49), the sync SVCs (hle/kernel/svc_sync.h,
   * v3.50), GetInfo (hle/kernel/svc_info.h), plus the §12 unimplemented-surface
   * policy default arm for everything else: log, then
   * HLE_RESULT_NOT_IMPLEMENTED in W0. */
  switch (swi)
  {
  case 0x01:
    hle_svc_set_heap_size(context, cpu_state);
    break;
  case 0x02:
    hle_svc_set_memory_permission(context, cpu_state);
    break;
  case 0x03:
    hle_svc_set_memory_attribute(context, cpu_state);
    break;
  case 0x04:
    hle_svc_map_memory(context, cpu_state);
    break;
  case 0x05:
    hle_svc_unmap_memory(context, cpu_state);
    break;
  case 0x06:
    hle_svc_query_memory(context, cpu_state);
    break;
  case 0x07:
    hle_svc_exit_process(context, cpu_state);
    break;
  case 0x08:
    hle_svc_create_thread(context, cpu_state);
    break;
  case 0x09:
    hle_svc_start_thread(context, cpu_state);
    break;
  case 0x0A:
    hle_svc_exit_thread(context, cpu_state);
    break;
  case 0x0B:
    hle_svc_sleep_thread(context, cpu_state);
    break;
  case 0x0C:
    hle_svc_get_thread_priority(context, cpu_state);
    break;
  case 0x0D:
    hle_svc_set_thread_priority(context, cpu_state);
    break;
  case 0x0E:
    hle_svc_get_thread_core_mask(context, cpu_state);
    break;
  case 0x0F:
    hle_svc_set_thread_core_mask(context, cpu_state);
    break;
  case 0x10:
    hle_svc_get_current_processor_number(context, cpu_state);
    break;
  case 0x11:
    hle_svc_signal_event(context, cpu_state);
    break;
  case 0x12:
    hle_svc_clear_event(context, cpu_state);
    break;
  case 0x13:
    hle_svc_map_shared_memory(context, cpu_state);
    break;
  case 0x14:
    hle_svc_unmap_shared_memory(context, cpu_state);
    break;
  case 0x15:
    hle_svc_create_transfer_memory(context, cpu_state);
    break;
  case 0x16:
    hle_svc_close_handle(context, cpu_state);
    break;
  case 0x17:
    hle_svc_reset_signal(context, cpu_state);
    break;
  case 0x18:
    hle_svc_wait_synchronization(context, cpu_state);
    break;
  case 0x19:
    hle_svc_cancel_synchronization(context, cpu_state);
    break;
  case 0x1A:
    hle_svc_arbitrate_lock(context, cpu_state);
    break;
  case 0x1B:
    hle_svc_arbitrate_unlock(context, cpu_state);
    break;
  case 0x1C:
    hle_svc_wait_process_wide_key_atomic(context, cpu_state);
    break;
  case 0x1D:
    hle_svc_signal_process_wide_key(context, cpu_state);
    break;
  case 0x1F:
    hle_svc_connect_to_named_port(context, cpu_state);
    break;
  case 0x21:
    hle_svc_send_sync_request(context, cpu_state);
    break;
  case 0x25:
    hle_svc_get_thread_id(context, cpu_state);
    break;
  case 0x29:
    hle_svc_get_info(context, cpu_state);
    break;
  case 0x45:
    hle_svc_create_event(context, cpu_state);
    break;
  default:
    log_warn("[hle] SVC 0x%02x (%s) at PC 0x%016llx - unimplemented",
             swi,
             svc_name(swi),
             (unsigned long long)regs->pc);
    regs->x[0] = HLE_RESULT_NOT_IMPLEMENTED;
    break;
  }
}

void hle_on_undefined(CPU_State *cpu_state, uint32_t instruction, void *userdata)
{
  HLE_Context *context = (HLE_Context *)userdata;
  const uint64_t pc = context && context->cpu_backend
                          ? context->cpu_backend->get_pc(cpu_state)
                          : 0;
  log_error("[hle] undefined instruction 0x%08x at PC 0x%016llx",
            instruction,
            (unsigned long long)pc);
}
