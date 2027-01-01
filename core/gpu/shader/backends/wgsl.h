/**
 * A decompiled shader as WGSL. See docs/DESIGN.md section 13.
 *
 * Registers are u32 variables and floats are bit casts, as on the hardware,
 * so a program may use one register for both. Reading a constant buffer past
 * its end gives 0. Arithmetic is the host GPU's: NaN payloads, denormals and
 * the last bit of a reciprocal can differ from the Tegra X1's.
 *
 * Jumps set `next`, the block to go on at. A guarded block k is inside
 * `if (next <= k)`. A backward jump sets `next` above every block, so that all
 * pixels reach the loop's one tail, which goes round or leaves. Comparisons
 * find NaN by its bits, because WGSL may assume that there is none.
 * Conversions to integers check the range themselves: WGSL's stop at the last
 * float before the limit, and what NaN gives depends on the browser. So does
 * the root or logarithm of a negative number, which is made NaN here; and NaN
 * is not always NaN after WGSL's sine.
 *
 * WGSL refuses textureSample where neighboring pixels may have parted ways.
 * The hardware does not; its mip level is then undefined, as in GLSL. A program
 * that samples there turns that check off with a `diagnostic` directive.
 *
 * Bindings, which renderer/guest_draw.h fills:
 *   group 0, binding 0   Shader_Environment (vertex stage)
 *   group 1, binding n   constant buffer n of the vertex stage
 *   group 2, binding n   constant buffer n of the fragment stage
 *   group 3              textures and samplers: WGSL_TEXTURE_BINDING
 *
 * Locations are counted, because WebGPU promises only 16 while attributes go
 * up to 31: the first attribute of Wgsl_Interface.inputs has location 0, the
 * second location 1, and so on. Between the stages it is the same with
 * `varyings`. Color target 0 is location 0.
 *
 * The entry points are "vertex" and "fragment".
 */
#ifndef SWITCH_GPU_SHADER_BACKENDS_WGSL_H
#define SWITCH_GPU_SHADER_BACKENDS_WGSL_H

#include <stdint.h>

#include "common/result.h"
#include "gpu/shader/decompiler.h"
#include "gpu/texture/decode.h"

#define WGSL_MAX_BYTES (512u * 1024u)
#define WGSL_MAX_LOCATIONS 16u /* what every WebGPU device has */

/* Texture n of a stage's program (Shader_Program.textures) and its sampler,
 * in group WGSL_TEXTURE_GROUP. All are texture_2d<f32>. */
#define WGSL_TEXTURE_GROUP 3u
#define WGSL_TEXTURE_BINDING(stage, n) (((stage)*SHADER_TEXTURE_COUNT + (n)) * 2u)
#define WGSL_SAMPLER_BINDING(stage, n) (WGSL_TEXTURE_BINDING(stage, n) + 1u)

/* The guest's viewport, applied to the position: WebGPU's own must lie
 * inside the target and cannot be mirrored. position = position * scale +
 * position.w * offset. */
typedef struct Shader_Environment {
  float scale[4]; /* w is 1 */
  float offset[4]; /* w is 0 */
} Shader_Environment;

typedef enum Wgsl_Input_Type {
  WGSL_INPUT_FLOAT = 0,
  WGSL_INPUT_SIGNED,
  WGSL_INPUT_UNSIGNED,
} Wgsl_Input_Type;

/* What a program's text depends on besides the program. Zero what does not
 * apply, so that two of them can be compared as bytes. */
typedef struct Wgsl_Interface {
  /* Vertex: Wgsl_Input_Type of each attribute, and which ones exist. The
   * others read as (0, 0, 0, 1). */
  uint8_t input_types[SHADER_GENERIC_COUNT];
  uint32_t inputs;
  /* Both: the fragment program's `interpolation`. FLAT takes the value of
   * the first vertex, the only choice WebGPU has. The vertex stage writes
   * exactly these, (0, 0, 0, 1) for what its program does not. */
  uint8_t varyings[SHADER_GENERIC_COUNT];
  /* Both: bytes bound at each constant buffer, a multiple of 16; 0: none. */
  uint32_t constant_bytes[SHADER_CONSTANT_BUFFER_COUNT];
  /* Both, by texture. WebGPU's views cannot rearrange components and its
   * samplers have no bias, so the text does both. A program drawn with other
   * swizzles is compiled again. */
  struct {
    uint8_t swizzle[4]; /* Texture_Swizzle, for red to alpha */
    int32_t lod_bias;   /* texture and sampler together, in 1/256 levels */
  } textures[SHADER_TEXTURE_COUNT];
} Wgsl_Interface;

/* Writes the module's text, ending it with a NUL that *out_bytes leaves out.
 * The same input gives the same text on every host.
 *   RESULT_OUT_OF_MEMORY  it does not fit `capacity`
 *   RESULT_NOT_IMPLEMENTED  more inputs or varyings than WGSL_MAX_LOCATIONS
 *   RESULT_INVALID_ARGUMENT  the program reads a varying that `shape` lacks,
 *                            or `shape` has a number that means nothing */
Error wgsl_write(const Shader_Program *program, const Wgsl_Interface *shape, char *out,
                 uint32_t capacity, uint32_t *out_bytes);

#endif /* SWITCH_GPU_SHADER_BACKENDS_WGSL_H */
