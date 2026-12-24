/**
 * /dev/nvhost-ctrl-gpu: what GPU this is. See docs/DESIGN.md section 12,
 * item 6. Stateless: the answers are the Tegra X1's constants.
 *
 * Ioctls: ZCULL_GET_CTX_SIZE, ZCULL_GET_INFO, GET_CHARACTERISTICS and
 * GET_TPC_MASKS (all four are in libnx's nvGpuInit), ZBC_GET_ACTIVE_SLOT_MASK,
 * GET_GPU_TIME, and ZBC_SET_TABLE as an allowlisted stub (section 12): it
 * tunes fast clears and has no effect a guest can read back while
 * ZBC_QUERY_TABLE is not implemented.
 *
 * GET_CHARACTERISTICS and GET_TPC_MASKS answer in the argument, and also in
 * the second out buffer when they come through Ioctl3.
 *
 * GET_GPU_TIME counts virtual time (section 7), at the hardware timer's
 * 1.625 ns per tick, never the host's clock.
 *
 * QueryEvent ids 1 and 2 (error, semaphore) are not provided.
 */
#ifndef SWITCH_HLE_SERVICES_NVDRV_NVHOST_CTRL_GPU_H
#define SWITCH_HLE_SERVICES_NVDRV_NVHOST_CTRL_GPU_H

#include "hle/services/nvdrv/nv_device.h"

#define NVHOST_CTRL_GPU_PATH "/dev/nvhost-ctrl-gpu"

#define NVHOST_CTRL_GPU_IOCTL_ZCULL_GET_CTX_SIZE NV_IOCTL_ID(0x47, 0x01)
#define NVHOST_CTRL_GPU_IOCTL_ZCULL_GET_INFO NV_IOCTL_ID(0x47, 0x02)
#define NVHOST_CTRL_GPU_IOCTL_ZBC_SET_TABLE NV_IOCTL_ID(0x47, 0x03)
#define NVHOST_CTRL_GPU_IOCTL_GET_CHARACTERISTICS NV_IOCTL_ID(0x47, 0x05)
#define NVHOST_CTRL_GPU_IOCTL_GET_TPC_MASKS NV_IOCTL_ID(0x47, 0x06)
#define NVHOST_CTRL_GPU_IOCTL_ZBC_GET_ACTIVE_SLOT_MASK NV_IOCTL_ID(0x47, 0x14)
#define NVHOST_CTRL_GPU_IOCTL_GET_GPU_TIME NV_IOCTL_ID(0x47, 0x1C)

typedef struct Nvhost_Gpu_Zcull_Info {
  uint32_t width_align_pixels;           /* 0x20 */
  uint32_t height_align_pixels;          /* 0x20 */
  uint32_t pixel_squares_by_aliquots;    /* 0x400 */
  uint32_t aliquot_total;                /* 0x800 */
  uint32_t region_byte_multiplier;       /* 0x20 */
  uint32_t region_header_size;           /* 0x20 */
  uint32_t subregion_header_size;        /* 0xC0 */
  uint32_t subregion_width_align_pixels; /* 0x20 */
  uint32_t subregion_height_align_pixels; /* 0x40 */
  uint32_t subregion_count;              /* 0x10 */
} Nvhost_Gpu_Zcull_Info;

typedef struct Nvhost_Gpu_Characteristics {
  uint32_t arch;                        /* 0x120: GM200 */
  uint32_t impl;                        /* 0xB: GM20B */
  uint32_t rev;                         /* 0xA1 */
  uint32_t num_gpc;                     /* 1 */
  uint64_t l2_cache_size;               /* 0x40000 */
  uint64_t on_board_video_memory_size;  /* 0 */
  uint32_t num_tpc_per_gpc;             /* 2 */
  uint32_t bus_type;                    /* 0x20: AXI */
  uint32_t big_page_size;               /* 0x20000 */
  uint32_t compression_page_size;       /* 0x20000 */
  uint32_t pde_coverage_bit_count;      /* 0x1B */
  uint32_t available_big_page_sizes;    /* 0x30000 */
  uint32_t gpc_mask;                    /* 1 */
  uint32_t sm_arch_sm_version;          /* 0x503 */
  uint32_t sm_arch_spa_version;         /* 0x503 */
  uint32_t sm_arch_warp_count;          /* 0x80 */
  uint32_t gpu_va_bit_count;            /* 0x28 */
  uint32_t reserved;                    /* 0 */
  uint64_t flags;                       /* 0x55 */
  uint32_t twod_class;                  /* 0x902D */
  uint32_t threed_class;                /* 0xB197 */
  uint32_t compute_class;               /* 0xB1C0 */
  uint32_t gpfifo_class;                /* 0xB06F */
  uint32_t inline_to_memory_class;      /* 0xA140 */
  uint32_t dma_copy_class;              /* 0xB0B5 */
  uint32_t max_fbps_count;              /* 1 */
  uint32_t fbp_en_mask;                 /* 0 */
  uint32_t max_ltc_per_fbp;             /* 2 */
  uint32_t max_lts_per_ltc;             /* 1 */
  uint32_t max_tex_per_tpc;             /* 0 */
  uint32_t max_gpc_count;               /* 1 */
  uint32_t rop_l2_en_mask_0;            /* 0x21D70 */
  uint32_t rop_l2_en_mask_1;            /* 0 */
  uint64_t chip_name;                   /* "gm20b" */
  uint64_t gr_compbit_store_base_hw;    /* 0 */
} Nvhost_Gpu_Characteristics;

typedef struct Nvhost_Gpu_Characteristics_Args {
  uint64_t buffer_size;    /* out: sizeof(Nvhost_Gpu_Characteristics) */
  uint64_t buffer_address; /* ignored */
  Nvhost_Gpu_Characteristics characteristics;
} Nvhost_Gpu_Characteristics_Args;

typedef struct Nvhost_Gpu_Tpc_Masks_Args {
  uint32_t buffer_size; /* ignored */
  uint32_t reserved[3];
  uint32_t masks[2]; /* out: per GPC; only GPC 0 exists, with TPCs 0 and 1 */
} Nvhost_Gpu_Tpc_Masks_Args;

typedef struct Nvhost_Gpu_Zbc_Slot_Mask {
  uint32_t slot; /* 7 */
  uint32_t mask; /* 1 */
} Nvhost_Gpu_Zbc_Slot_Mask;

typedef struct Nvhost_Gpu_Time {
  uint64_t timestamp;
  uint64_t reserved;
} Nvhost_Gpu_Time;

#define NVHOST_GPU_ZBC_SET_TABLE_BYTES 44u

_Static_assert(sizeof(Nvhost_Gpu_Zcull_Info) == 40 && sizeof(Nvhost_Gpu_Characteristics) == 160 &&
                   sizeof(Nvhost_Gpu_Characteristics_Args) == 176 &&
                   sizeof(Nvhost_Gpu_Tpc_Masks_Args) == 24 &&
                   sizeof(Nvhost_Gpu_Zbc_Slot_Mask) == 8 && sizeof(Nvhost_Gpu_Time) == 16,
               "nvhost-ctrl-gpu argument sizes are the ioctl ABI");

/* PTIMER ticks from virtual cycles: cycles * 50 / 51 ns, 8 / 13 ticks per
 * ns (1.625 ns each). */
#define NVHOST_GPU_TIME_NUMERATOR ((uint64_t)400)
#define NVHOST_GPU_TIME_DENOMINATOR ((uint64_t)663)

/* Not in either reference: any small non-zero size will do, as nothing
 * here reads the context the guest allocates with it. */
#define NVHOST_GPU_ZCULL_CONTEXT_BYTES 1u

extern const Nv_Device nvhost_ctrl_gpu_device;

#endif /* SWITCH_HLE_SERVICES_NVDRV_NVHOST_CTRL_GPU_H */
