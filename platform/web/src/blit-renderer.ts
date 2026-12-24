/**
 * The Phase 3 WebGPU renderer (docs/DESIGN.md §6): uploads one RGBA8 frame
 * to a texture and draws it over the whole canvas. The canvas takes the
 * frame's size, so texels map 1:1 to canvas pixels and the page scales it
 * (index.html, `object-fit: contain`).
 */
import type { Frame } from "@bindings/framebuffer";
import { FRAMEBUFFER_BYTES_PER_PIXEL } from "@bindings/framebuffer";

/* One triangle that covers the clip volume. Colours pass through as they
 * are: the guest's pixels and the canvas are both sRGB-encoded. */
const SHADER = /* wgsl */ `
@group(0) @binding(0) var frame: texture_2d<f32>;

@vertex fn vertex(@builtin(vertex_index) index: u32) -> @builtin(position) vec4f {
  let corner = vec2f(f32((index << 1u) & 2u), f32(index & 2u));
  return vec4f(corner * 2.0 - 1.0, 0.0, 1.0);
}

@fragment fn fragment(@builtin(position) position: vec4f) -> @location(0) vec4f {
  return vec4f(textureLoad(frame, vec2u(position.xy), 0).rgb, 1.0);
}
`;
const VERTEX_COUNT = 3;

interface FrameTexture {
  readonly texture: GPUTexture;
  readonly bindGroup: GPUBindGroup;
}

export interface BlitRenderer {
  /** Draws the frame. Has copied its pixels by the time it returns. */
  draw(frame: Frame): void;
}

export function createBlitRenderer(
  device: GPUDevice, context: GPUCanvasContext, canvas: OffscreenCanvas, format: GPUTextureFormat,
): BlitRenderer {
  const module = device.createShaderModule({ code: SHADER });
  const pipeline = device.createRenderPipeline({
    layout: "auto",
    vertex: { module, entryPoint: "vertex" },
    fragment: { module, entryPoint: "fragment", targets: [{ format }] },
    primitive: { topology: "triangle-list" },
  });

  const createTexture = (width: number, height: number): FrameTexture => {
    const texture = device.createTexture({
      size: { width, height },
      format: "rgba8unorm",
      usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST,
    });
    const bindGroup = device.createBindGroup({
      layout: pipeline.getBindGroupLayout(0),
      entries: [{ binding: 0, resource: texture.createView() }],
    });
    return { texture, bindGroup };
  };

  let current: FrameTexture | null = null;

  const textureFor = (width: number, height: number): FrameTexture => {
    if (current !== null && current.texture.width === width && current.texture.height === height) return current;
    current?.texture.destroy();
    canvas.width = width;
    canvas.height = height;
    current = createTexture(width, height);
    return current;
  };

  return {
    draw: ({ width, height, pixels }) => {
      const { texture, bindGroup } = textureFor(width, height);
      device.queue.writeTexture(
        { texture },
        pixels,
        { bytesPerRow: width * FRAMEBUFFER_BYTES_PER_PIXEL, rowsPerImage: height },
        { width, height },
      );
      const encoder = device.createCommandEncoder();
      const pass = encoder.beginRenderPass({
        colorAttachments: [{
          view: context.getCurrentTexture().createView(),
          clearValue: { r: 0, g: 0, b: 0, a: 1 },
          loadOp: "clear",
          storeOp: "store",
        }],
      });
      pass.setPipeline(pipeline);
      pass.setBindGroup(0, bindGroup);
      pass.draw(VERTEX_COUNT);
      pass.end();
      device.queue.submit([encoder.finish()]);
    },
  };
}
