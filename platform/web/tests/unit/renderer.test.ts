/** Unit tests for bindings/renderer.ts, and for what the renderer module and
 * the core must agree on: who has which part of the memory (§13). */
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { test } from "node:test";

import { drainState, frameSize, textureFormatNumber } from "../../bindings/renderer.ts";

const REPO_ROOT = new URL("../../../../", import.meta.url);

function repoFile(path: string): string {
  return readFileSync(new URL(path, REPO_ROOT), "utf8");
}

test("a frame's size is width << 16 | height, unsigned", () => {
  assert.equal(frameSize(0), null);
  assert.deepEqual(frameSize((1920 << 16) | 1080), { width: 1920, height: 1080 });
  assert.deepEqual(frameSize((0x8000 << 16) | 1), { width: 0x8000, height: 1 }); // arrives negative
});

test("the canvas formats have webgpu.h's numbers; another one is refused", () => {
  const asserted = /WGPUTextureFormat_RGBA8Unorm == (0x[0-9A-F]+) && WGPUTextureFormat_BGRA8Unorm == (0x[0-9A-F]+)/
    .exec(repoFile("core/gpu/renderer/web_module.c"));
  assert.ok(asserted, "web_module.c no longer asserts the format numbers");
  assert.equal(textureFormatNumber("rgba8unorm"), Number(asserted[1]));
  assert.equal(textureFormatNumber("bgra8unorm"), Number(asserted[2]));
  assert.throws(() => textureFormatNumber("rgba16float"), RangeError);
});

test("the drain's states have renderer.h's numbers; another one is refused", () => {
  const header = repoFile("core/gpu/renderer/renderer.h");
  const value = (name: string): number =>
    Number(new RegExp(`RENDERER_DRAIN_${name} = (\\d+),`).exec(header)?.[1]);
  assert.equal(drainState(value("EMPTY")), "empty");
  assert.equal(drainState(value("MORE")), "more");
  assert.equal(drainState(value("WAITS_FOR_GPU")), "waits-for-gpu");
  assert.throws(() => drainState(3), RangeError);
});

/** The -sGLOBAL_BASE in one of CMakeLists.txt's per-module flag lists. */
function globalBase(list: string): number {
  const match = new RegExp(`set\\(${list}\\s+-sGLOBAL_BASE=(\\d+)\\s`).exec(repoFile("CMakeLists.txt"));
  assert.ok(match, `no -sGLOBAL_BASE at the start of ${list}`);
  return Number(match[1]);
}

test("the modules' linker flags are layout.h's renderer range (§24)", () => {
  const layout = repoFile("core/common/layout.h");
  const base = /#define LAYOUT_RENDERER_BASE \(\(uint64_t\)(\d+)\)/.exec(layout);
  const endMib = /#define LAYOUT_RENDERER_END \(\(uint64_t\)(\d+) \* LAYOUT_MIB\)/.exec(layout);
  assert.ok(base && endMib, "layout.h no longer defines the renderer's range as expected");
  assert.equal(globalBase("VOLAND_RENDERER_MODULE_LINK_FLAGS"), Number(base[1]));
  assert.equal(globalBase("VOLAND_CORE_MODULE_LINK_FLAGS"), Number(endMib[1]) * 1024 * 1024);
});
