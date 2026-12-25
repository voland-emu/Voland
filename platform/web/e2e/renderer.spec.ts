import { expect, test } from "@playwright/test";

import { TOTAL_MEMORY_PAGES } from "../src/memory";

const WASM_MAGIC = Buffer.from([0x00, 0x61, 0x73, 0x6d]); // "\0asm"
/* LAYOUT_RENDERER_END, core/common/layout.h. */
const RENDERER_END = 64 * 1024 * 1024;

interface Outcome {
  readonly coreBefore: string;
  readonly coreAfter: string;
  readonly coreBytes: number;
  readonly leftBefore: number;
  readonly leftAfter: number;
  readonly highest: number;
  readonly allocated: number;
}

/*
 * §13 gate 3: two separately linked modules in one memory. The renderer fills
 * its heap to the limit and overwrites every byte it was given; nothing of
 * the core's may change, and malloc has to fail rather than go on into the
 * core. Needs no WebGPU, so every engine runs it.
 */
test("the renderer's heap ends before the core's memory", async ({ page }) => {
  const responses = await Promise.all(
    ["/core/switch_core.wasm", "/core/switch_renderer.wasm"].map(path => page.request.get(path)));
  const bodies = await Promise.all(responses.map(async r => (r.ok() ? (await r.body()).subarray(0, 4) : null)));
  test.skip(bodies.some(body => body === null || !body.equals(WASM_MAGIC)), "the compiled modules are not served");

  // Any page of this origin that boots nothing: one 4 GiB memory is enough.
  await page.goto("/site.webmanifest");
  const outcome = await page.evaluate(async ({ pages, rendererEnd }): Promise<Outcome> => {
    const source = `
      const load = async (name, memory) =>
        (await import(new URL("/core/" + name, ${JSON.stringify(location.origin)}).href)).default({ wasmMemory: memory });
      const digest = async (memory, from, to) => {
        const hash = await crypto.subtle.digest("SHA-256", new Uint8Array(memory.buffer, from, to - from).slice());
        return Array.from(new Uint8Array(hash), b => b.toString(16).padStart(2, "0")).join("");
      };
      const run = async () => {
        const memory = new WebAssembly.Memory({ initial: ${pages}, maximum: ${pages}, shared: true });
        const core = await load("switch_core.js", memory);
        if (core._emulator_create_ffi() === 0) throw new Error("emulator_create_ffi failed");
        const renderer = await load("switch_renderer.js", memory);
        // Static data, stack and early heap: everything up to guest RAM.
        const guestRam = Number(new DataView(memory.buffer).getBigUint64(core._layout_get_ffi() >>> 0, true));
        const coreBefore = await digest(memory, ${rendererEnd}, guestRam);
        const leftBefore = renderer._renderer_heap_left_ffi();
        let highest = 0;
        let allocated = 0;
        for (const size of [1 << 20, 1 << 12, 16]) {
          for (let at = renderer._malloc(size) >>> 0; at !== 0; at = renderer._malloc(size) >>> 0) {
            new Uint8Array(memory.buffer, at, size).fill(0xa5);
            highest = Math.max(highest, at + size);
            allocated += size;
          }
        }
        return { coreBefore, coreAfter: await digest(memory, ${rendererEnd}, guestRam),
          coreBytes: guestRam - ${rendererEnd}, leftBefore, leftAfter: renderer._renderer_heap_left_ffi(), highest, allocated };
      };
      run().then(result => postMessage({ result }), e => postMessage({ error: String(e) }));
    `;
    const worker = new Worker(URL.createObjectURL(new Blob([source], { type: "text/javascript" })), { type: "module" });
    return new Promise((resolve, reject) => {
      worker.onmessage = (event: MessageEvent<{ result?: Outcome; error?: string }>) => {
        if (event.data.result) resolve(event.data.result);
        else reject(new Error(event.data.error));
      };
      worker.onerror = event => reject(new Error(event.message));
    });
  }, { pages: TOTAL_MEMORY_PAGES, rendererEnd: RENDERER_END });

  expect(outcome.coreBytes).toBeGreaterThan(0);
  expect(outcome.coreAfter).toBe(outcome.coreBefore);
  expect(outcome.highest).toBeLessThanOrEqual(RENDERER_END);
  // It really was full: nearly all of the range was handed out.
  expect(outcome.leftBefore).toBeGreaterThan(RENDERER_END - 4 * 1024 * 1024);
  expect(outcome.leftAfter).toBeLessThan(64 * 1024);
  expect(outcome.allocated).toBeGreaterThan(outcome.leftBefore * 0.9);
});
