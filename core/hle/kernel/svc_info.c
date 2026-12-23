/**
 * GetInfo. See svc_info.h for the register ABI, the order of the checks,
 * the memory accounting and the types that are not answered yet.
 */
#include "hle/kernel/svc_info.h"

#include "common/layout.h"
#include "common/log.h"
#include "hle/kernel/scheduler.h"
#include "hle/kernel/thread.h"

/* Bits [low, high] set; high < 64. */
static uint64_t bit_range(uint32_t low, uint32_t high) {
  return (UINT64_MAX >> (NPDM_PRIORITY_MAX - high)) & (UINT64_MAX << low);
}

/* The priorities CreateThread accepts (svc_thread.c): the npdm's range, or
 * all of them when it declares none. */
static uint64_t priority_mask(const NPDM_Kernel_Capabilities *caps) {
  if (!caps->has_thread_info) return UINT64_MAX;
  return bit_range(caps->highest_priority, caps->lowest_priority);
}

/* What the kernel charges the process, without its system resource. */
static uint64_t used_non_system_bytes(const Process *process) {
  return process->code_bytes_mapped + process->heap_size + process->main_thread_stack.size;
}

static uint64_t free_thread_count(Thread_Pool *threads) {
  uint64_t count = 0;
  for (uint32_t slot = 0; slot < THREAD_POOL_CAPACITY; slot++) {
    if (!thread_pool_get(threads, slot)) count++;
  }
  return count;
}

static uint32_t unimplemented(uint32_t type) {
  log_warn("[hle] GetInfo: type %u is not implemented", (unsigned)type);
  return HLE_RESULT_NOT_IMPLEMENTED;
}

/* A query about the process a handle names. */
static uint32_t process_info(HLE_Context *context, uint32_t type, uint32_t handle,
                             uint64_t subtype, uint64_t *out) {
  if (subtype != 0) return HLE_RESULT_INVALID_COMBINATION;
  if (handle != HANDLE_PSEUDO_CURRENT_PROCESS) return HLE_RESULT_INVALID_HANDLE;

  const Process *process = context->process;
  const Address_Space *space = &process->address_space;
  const uint64_t system_bytes = process->npdm.system_resource_size;
  switch (type) {
  case HLE_INFO_CORE_MASK:
    if (!context->scheduler) return unimplemented(type);
    *out = context->scheduler->config.core_mask;
    break;
  case HLE_INFO_PRIORITY_MASK:
    *out = priority_mask(&process->npdm.capabilities);
    break;
  case HLE_INFO_ALIAS_REGION_ADDRESS:
    *out = space->alias.base;
    break;
  case HLE_INFO_ALIAS_REGION_SIZE:
    *out = space->alias.size;
    break;
  case HLE_INFO_HEAP_REGION_ADDRESS:
    *out = space->heap.base;
    break;
  case HLE_INFO_HEAP_REGION_SIZE:
    *out = space->heap.size;
    break;
  case HLE_INFO_ASLR_REGION_ADDRESS:
    *out = space->aslr.base;
    break;
  case HLE_INFO_ASLR_REGION_SIZE:
    *out = space->aslr.size;
    break;
  case HLE_INFO_STACK_REGION_ADDRESS:
    *out = space->stack.base;
    break;
  case HLE_INFO_STACK_REGION_SIZE:
    *out = space->stack.size;
    break;
  case HLE_INFO_TOTAL_MEMORY_SIZE:
    *out = LAYOUT_GUEST_RAM_APPLICATION_POOL_SIZE;
    break;
  case HLE_INFO_USED_MEMORY_SIZE:
    *out = used_non_system_bytes(process) + system_bytes;
    break;
  case HLE_INFO_TOTAL_NON_SYSTEM_MEMORY_SIZE:
    /* npdm_parse does not bound the system resource by the pool. */
    *out = system_bytes < LAYOUT_GUEST_RAM_APPLICATION_POOL_SIZE
               ? LAYOUT_GUEST_RAM_APPLICATION_POOL_SIZE - system_bytes
               : 0;
    break;
  case HLE_INFO_USED_NON_SYSTEM_MEMORY_SIZE:
    *out = used_non_system_bytes(process);
    break;
  case HLE_INFO_SYSTEM_RESOURCE_SIZE_TOTAL:
    *out = system_bytes;
    break;
  case HLE_INFO_SYSTEM_RESOURCE_SIZE_USED:
    *out = 0;
    break;
  case HLE_INFO_PROGRAM_ID:
    *out = process->npdm.program_id;
    break;
  case HLE_INFO_IS_APPLICATION:
    *out = process->npdm.capabilities.program_type == NPDM_PROGRAM_TYPE_APPLICATION;
    break;
  case HLE_INFO_FREE_THREAD_COUNT:
    if (!context->threads) return unimplemented(type);
    *out = free_thread_count(context->threads);
    break;
  case HLE_INFO_ALIAS_REGION_EXTRA_SIZE:
    *out = 0; /* address_space_init never enlarges the alias region */
    break;
  default: /* UserExceptionContextAddress */
    return unimplemented(type);
  }
  return HLE_RESULT_SUCCESS;
}

static uint32_t get_info(HLE_Context *context, uint32_t type, uint32_t handle, uint64_t subtype,
                         uint64_t *out) {
  switch (type) {
  case HLE_INFO_CORE_MASK:
  case HLE_INFO_PRIORITY_MASK:
  case HLE_INFO_ALIAS_REGION_ADDRESS:
  case HLE_INFO_ALIAS_REGION_SIZE:
  case HLE_INFO_HEAP_REGION_ADDRESS:
  case HLE_INFO_HEAP_REGION_SIZE:
  case HLE_INFO_TOTAL_MEMORY_SIZE:
  case HLE_INFO_USED_MEMORY_SIZE:
  case HLE_INFO_ASLR_REGION_ADDRESS:
  case HLE_INFO_ASLR_REGION_SIZE:
  case HLE_INFO_STACK_REGION_ADDRESS:
  case HLE_INFO_STACK_REGION_SIZE:
  case HLE_INFO_SYSTEM_RESOURCE_SIZE_TOTAL:
  case HLE_INFO_SYSTEM_RESOURCE_SIZE_USED:
  case HLE_INFO_PROGRAM_ID:
  case HLE_INFO_USER_EXCEPTION_CONTEXT_ADDRESS:
  case HLE_INFO_TOTAL_NON_SYSTEM_MEMORY_SIZE:
  case HLE_INFO_USED_NON_SYSTEM_MEMORY_SIZE:
  case HLE_INFO_IS_APPLICATION:
  case HLE_INFO_FREE_THREAD_COUNT:
  case HLE_INFO_ALIAS_REGION_EXTRA_SIZE:
    return process_info(context, type, handle, subtype, out);

  case HLE_INFO_DEBUGGER_ATTACHED:
    if (handle != HANDLE_INVALID) return HLE_RESULT_INVALID_HANDLE;
    if (subtype != 0) return HLE_RESULT_INVALID_COMBINATION;
    *out = 0;
    return HLE_RESULT_SUCCESS;

  case HLE_INFO_RANDOM_ENTROPY:
    if (handle != HANDLE_INVALID) return HLE_RESULT_INVALID_HANDLE;
    if (subtype >= PROCESS_RANDOM_ENTROPY_WORDS) return HLE_RESULT_INVALID_COMBINATION;
    *out = context->process->random_entropy[subtype];
    return HLE_RESULT_SUCCESS;

  case HLE_INFO_RESOURCE_LIMIT:
  case HLE_INFO_IDLE_TICK_COUNT:
  case HLE_INFO_THREAD_TICK_COUNT:
  case HLE_INFO_IS_SVC_PERMITTED:
  case HLE_INFO_IO_REGION_HINT:
  case HLE_INFO_TRANSFER_MEMORY_HINT:
    return unimplemented(type);

  default:
    return HLE_RESULT_INVALID_ENUM_VALUE;
  }
}

void hle_svc_get_info(HLE_Context *context, CPU_State *cpu_state) {
  CPU_Register_File *regs = context->cpu_backend->get_register_file(cpu_state);
  uint64_t value = 0;
  const uint32_t result = get_info(context, (uint32_t)regs->x[1], (uint32_t)regs->x[2],
                                   regs->x[3], &value);
  regs->x[0] = result;
  if (result == HLE_RESULT_SUCCESS) regs->x[1] = value;
}
