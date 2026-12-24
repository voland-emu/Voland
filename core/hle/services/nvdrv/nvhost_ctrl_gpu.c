#include <string.h>

#include "common/log.h"
#include "hle/kernel/scheduler.h"
#include "hle/services/nvdrv/nvdrv.h"

/* switchbrew's NV_services and libnx's ioctl.h list these for the X1. */
static const Nvhost_Gpu_Characteristics k_characteristics = {
    .arch = 0x120,
    .impl = 0xB,
    .rev = 0xA1,
    .num_gpc = 1,
    .l2_cache_size = 0x40000,
    .num_tpc_per_gpc = 2,
    .bus_type = 0x20,
    .big_page_size = 0x20000,
    .compression_page_size = 0x20000,
    .pde_coverage_bit_count = 0x1B,
    .available_big_page_sizes = 0x30000,
    .gpc_mask = 1,
    .sm_arch_sm_version = 0x503,
    .sm_arch_spa_version = 0x503,
    .sm_arch_warp_count = 0x80,
    .gpu_va_bit_count = 0x28,
    .flags = 0x55,
    .twod_class = 0x902D,
    .threed_class = 0xB197,
    .compute_class = 0xB1C0,
    .gpfifo_class = 0xB06F,
    .inline_to_memory_class = 0xA140,
    .dma_copy_class = 0xB0B5,
    .max_fbps_count = 1,
    .max_ltc_per_fbp = 2,
    .max_lts_per_ltc = 1,
    .max_gpc_count = 1,
    .rop_l2_en_mask_0 = 0x21D70,
    .chip_name = 0x6230326D67, /* "gm20b" */
};

static const Nvhost_Gpu_Zcull_Info k_zcull_info = {
    .width_align_pixels = 0x20,
    .height_align_pixels = 0x20,
    .pixel_squares_by_aliquots = 0x400,
    .aliquot_total = 0x800,
    .region_byte_multiplier = 0x20,
    .region_header_size = 0x20,
    .subregion_header_size = 0xC0,
    .subregion_width_align_pixels = 0x20,
    .subregion_height_align_pixels = 0x40,
    .subregion_count = 0x10,
};

static const uint32_t k_tpc_masks[] = {0x3u, 0u};

static const Nvhost_Gpu_Zbc_Slot_Mask k_zbc_slot_mask = {.slot = 7, .mask = 1};

/* Ioctl3's second out buffer, as much of it as the guest has room for. */
static Nv_Error write_inline(const Nv_Ioctl *ioctl, const void *data, uint64_t size) {
  const uint64_t bytes = ioctl->inline_out.size < size ? ioctl->inline_out.size : size;
  if (bytes == 0) return NV_ERROR_SUCCESS;
  return ipc_buffer_write(ioctl->ipc, &ioctl->inline_out, 0, data, bytes) == HLE_RESULT_SUCCESS
             ? NV_ERROR_SUCCESS
             : NV_ERROR_INVALID_ADDRESS;
}

static Nv_Error ioctl_zcull_get_ctx_size(Nvdrv_Context *nvdrv, uint32_t instance,
                                         Nv_Ioctl *ioctl) {
  (void)nvdrv;
  (void)instance;
  const uint32_t size = NVHOST_GPU_ZCULL_CONTEXT_BYTES;
  memcpy(ioctl->argument, &size, sizeof size);
  return NV_ERROR_SUCCESS;
}

static Nv_Error ioctl_zcull_get_info(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  (void)nvdrv;
  (void)instance;
  memcpy(ioctl->argument, &k_zcull_info, sizeof k_zcull_info);
  return NV_ERROR_SUCCESS;
}

static Nv_Error ioctl_zbc_set_table_stub(Nvdrv_Context *nvdrv, uint32_t instance,
                                         Nv_Ioctl *ioctl) {
  (void)nvdrv;
  (void)instance;
  (void)ioctl;
  log_info("[nvhost-ctrl-gpu] ZBC_SET_TABLE stubbed");
  return NV_ERROR_SUCCESS;
}

static Nv_Error ioctl_get_characteristics(Nvdrv_Context *nvdrv, uint32_t instance,
                                          Nv_Ioctl *ioctl) {
  (void)nvdrv;
  (void)instance;
  Nvhost_Gpu_Characteristics_Args args;
  memcpy(&args, ioctl->argument, sizeof args);
  args.buffer_size = sizeof k_characteristics;
  args.characteristics = k_characteristics;
  memcpy(ioctl->argument, &args, sizeof args);
  return write_inline(ioctl, &k_characteristics, sizeof k_characteristics);
}

static Nv_Error ioctl_get_tpc_masks(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  (void)nvdrv;
  (void)instance;
  Nvhost_Gpu_Tpc_Masks_Args args;
  memcpy(&args, ioctl->argument, sizeof args);
  memcpy(args.masks, k_tpc_masks, sizeof args.masks);
  memcpy(ioctl->argument, &args, sizeof args);
  return write_inline(ioctl, k_tpc_masks, sizeof k_tpc_masks);
}

static Nv_Error ioctl_zbc_get_active_slot_mask(Nvdrv_Context *nvdrv, uint32_t instance,
                                               Nv_Ioctl *ioctl) {
  (void)nvdrv;
  (void)instance;
  memcpy(ioctl->argument, &k_zbc_slot_mask, sizeof k_zbc_slot_mask);
  return NV_ERROR_SUCCESS;
}

static Nv_Error ioctl_get_gpu_time(Nvdrv_Context *nvdrv, uint32_t instance, Nv_Ioctl *ioctl) {
  (void)instance;
  const Nvhost_Gpu_Time time = {.timestamp = scheduler_now(nvdrv->hle->scheduler) *
                                             NVHOST_GPU_TIME_NUMERATOR /
                                             NVHOST_GPU_TIME_DENOMINATOR};
  memcpy(ioctl->argument, &time, sizeof time);
  return NV_ERROR_SUCCESS;
}

static const Nv_Ioctl_Handler k_handlers[] = {
    {NVHOST_CTRL_GPU_IOCTL_ZCULL_GET_CTX_SIZE, sizeof(uint32_t), ioctl_zcull_get_ctx_size,
     "ZCULL_GET_CTX_SIZE"},
    {NVHOST_CTRL_GPU_IOCTL_ZCULL_GET_INFO, sizeof(Nvhost_Gpu_Zcull_Info), ioctl_zcull_get_info,
     "ZCULL_GET_INFO"},
    {NVHOST_CTRL_GPU_IOCTL_ZBC_SET_TABLE, NVHOST_GPU_ZBC_SET_TABLE_BYTES, ioctl_zbc_set_table_stub,
     "ZBC_SET_TABLE"},
    {NVHOST_CTRL_GPU_IOCTL_GET_CHARACTERISTICS, sizeof(Nvhost_Gpu_Characteristics_Args),
     ioctl_get_characteristics, "GET_CHARACTERISTICS"},
    {NVHOST_CTRL_GPU_IOCTL_GET_TPC_MASKS, sizeof(Nvhost_Gpu_Tpc_Masks_Args), ioctl_get_tpc_masks,
     "GET_TPC_MASKS"},
    {NVHOST_CTRL_GPU_IOCTL_ZBC_GET_ACTIVE_SLOT_MASK, sizeof(Nvhost_Gpu_Zbc_Slot_Mask),
     ioctl_zbc_get_active_slot_mask, "ZBC_GET_ACTIVE_SLOT_MASK"},
    {NVHOST_CTRL_GPU_IOCTL_GET_GPU_TIME, sizeof(Nvhost_Gpu_Time), ioctl_get_gpu_time,
     "GET_GPU_TIME"},
};

const Nv_Device nvhost_ctrl_gpu_device = {
    .path = NVHOST_CTRL_GPU_PATH,
    .handlers = k_handlers,
    .handler_count = sizeof(k_handlers) / sizeof(k_handlers[0]),
};
