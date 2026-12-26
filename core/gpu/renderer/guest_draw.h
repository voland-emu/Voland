/**
 * The guest's draws on WebGPU. Internal to the renderer (renderer.h calls
 * it from renderer_drain). See docs/DESIGN.md section 13.
 *
 * Guest memory stays the truth. Draws to one target are collected in one
 * render pass on a texture that was loaded from guest memory:
 *
 *   guest_draw_add    checks a record, copies its vertices, indices and
 *                     constants out of guest memory, encodes the draw
 *   guest_draw_store  submits, then copies the texture to a buffer that the
 *                     CPU can map
 *   guest_draw_poll   once it is mapped, writes the pixels back
 *
 * A pass can have a depth target too, which goes the same way and counts as
 * part of "the target" below. It is attached if the draw that starts the
 * pass names one, and stays for later draws that name none. A draw that
 * tests depth in a pass without it, or on another one, waits for a store and
 * starts its own. Depths are written back only if a draw could write them.
 *
 * WebGPU copies a 32-bit float depth texture out but not in. So loading
 * draws one triangle over the whole target that takes each pixel's depth
 * from an ordinary float texture. That clamps what guest memory holds to
 * [0, 1], for the pixels the pass draws around.
 *
 * The renderer stores before it carries out a record that the drawn pixels
 * have to be in memory for: a fence, a semaphore, a barrier, a draw to
 * another target, and any write, copy or clear that touches the target. A
 * draw's inputs are copied when it is added, so a program can go on changing
 * constants between draws without that.
 *
 * Textures. The consumer finds them, as the hardware does: the handle in the
 * constant buffer, the header and the sampler in their pools, then the pixels,
 * by way of the address map that MAP records fill. A texture is uploaded with
 * the levels the program can see, and kept. If the open pass has drawn over any
 * of its memory, that is stored first, so drawing to a texture and then
 * reading it works, through guest memory.
 *
 * Guest memory can change without anyone telling. A program may only change a
 * texture that no draw under way reads, so it waits for a fence or does it by
 * command. A kept texture is therefore trusted until a fence, semaphore or
 * barrier, or a record that writes to its memory, has been carried out. The
 * next draw that uses it hashes its memory, and uploads it again if the hash is
 * another one. A program that breaks the rule sees the old pixels for up to a
 * frame. Cost: every texture in use is read once per fence.
 *
 * BC formats need the device feature "texture-compression-bc", which whoever
 * makes the device asks for if the adapter has it. Without it, or if such a
 * texture's size is not a multiple of 4, the draw is skipped.
 *
 * Costs: one load and one store of each target per frame, for a program that
 * draws it in one go. Presenting without the way through guest memory, and
 * keeping several targets, come later.
 *
 * Blending is WebGPU's, done in linear light for sRGB targets as on the Tegra
 * X1; the last bit of a blended color can differ. WebGPU has one blend
 * constant, color and alpha together. So a color function that takes the
 * constant's alpha gets it in all four components, and a draw that needs the
 * constant's color as well is skipped.
 *
 * A draw that cannot be carried out is logged, once per reason, and skipped.
 * State that has not changed since the last draw is not set again (section
 * 13, gate 2). A shader the caches do not have is compiled on the spot.
 */
#ifndef SWITCH_GPU_RENDERER_GUEST_DRAW_H
#define SWITCH_GPU_RENDERER_GUEST_DRAW_H

#include <stdbool.h>
#include <stdint.h>

#include <webgpu/webgpu.h>

#include "common/arena.h"
#include "common/result.h"
#include "gpu/command_stream.h"

/* A cache that is full is emptied. */
#define GUEST_DRAW_SHADER_CAPACITY 256u
#define GUEST_DRAW_PIPELINE_CAPACITY 512u
/* Vertices, indices and constants between two stores; more of them cause
 * one. */
#define GUEST_DRAW_STREAM_BYTES (8u * 1024u * 1024u)
/* Textures: the ones unused for longest make room, but none that the open pass
 * uses. If those alone take it all, the pass is stored first. A texture
 * larger than the limit is refused. */
#define GUEST_DRAW_TEXTURE_CAPACITY 1024u
#define GUEST_DRAW_TEXTURE_BYTES (256u * 1024u * 1024u) /* of the GPU's memory */
#define GUEST_DRAW_SAMPLER_CAPACITY 256u
#define GUEST_DRAW_ADDRESS_CAPACITY 32768u /* entries of the address map: 1 MiB */
#define GUEST_DRAW_ARENA_BYTES (6u * 1024u * 1024u)

typedef struct Guest_Draw Guest_Draw;

typedef struct Guest_Draw_Counters {
  uint64_t draws, skipped, loads, stores;
  uint64_t depth_loads, depth_stores; /* of those, with a depth target */
  uint32_t shaders, pipelines; /* compiled */
  uint64_t texture_uploads, texture_checks; /* a check hashes the memory of one */
  uint64_t texture_bytes; /* kept now */
} Guest_Draw_Counters;

typedef enum Guest_Draw_Result {
  GUEST_DRAW_DONE = 0,    /* encoded, or skipped for good */
  GUEST_DRAW_STORE_FIRST, /* not before what is there has been stored */
} Guest_Draw_Result;

/* Everything is allocated from `arena`, GUEST_DRAW_ARENA_BYTES. */
Error guest_draw_create(WGPUDevice device, WGPUQueue queue, WGPUCallbackMode callback_mode,
                        Arena *arena, Guest_Draw **out);
void guest_draw_destroy(Guest_Draw *draw); /* NULL is a no-op */

Guest_Draw_Result guest_draw_add(Guest_Draw *draw, const Gpu_Command_Draw *record);

/* For every record but DRAW, once it does not have to wait and before it is
 * carried out: takes in MAP, and notes which textures may have changed. Also
 * after the device was lost. */
void guest_draw_observe(Guest_Draw *draw, const Gpu_Command_Header *record);

/* Whether `record` has to wait until the drawn pixels are in guest memory. */
bool guest_draw_blocks(const Guest_Draw *draw, const Gpu_Command_Header *record);

void guest_draw_store(Guest_Draw *draw);
/* Whether a store is under way; writes the pixels back if they have arrived.
 * If the device was lost they never do: false, and the draws are gone. */
bool guest_draw_poll(Guest_Draw *draw);

void guest_draw_counters(const Guest_Draw *draw, Guest_Draw_Counters *out);

#endif /* SWITCH_GPU_RENDERER_GUEST_DRAW_H */
