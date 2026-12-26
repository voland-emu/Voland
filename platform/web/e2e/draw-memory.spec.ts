import { expect, test } from "@playwright/test";

import { TOTAL_MEMORY_PAGES } from "../src/memory";
import { readProgram } from "./program-text";

const WASM_MAGIC = Buffer.from([0x00, 0x61, 0x73, 0x6d]); // "\0asm"

/* Where tests/gpu_draw_program.h's data is in its NRO: 64 KiB of code and
 * read-only data, then .data with GP_PICTURE at 0xB000. */
const DATA_PAGE = 0x1b000;
const DATA_PAGE_BYTES = 0x1000;

/* What a draw reads or writes, one of which crosses the 2 GiB line. */
const PLACES = ["below", "target", "depth", "vertices", "indices", "constants", "programs", "texture", "above"] as const;

interface Outcome {
  readonly wrong: readonly string[];
  readonly errors: readonly string[];
}

/*
 * §4 puts guest RAM on both sides of 2 GiB, where an address no longer fits a
 * signed int32. Draw records written into the ring by hand, the renderer
 * module alone: everything a draw touches below that line, above it, and
 * across it. Their constants go through SetBindGroup's dynamic offsets,
 * which the module replaces (core/gpu/renderer/guest_draw.c).
 */
test("draws read and write guest memory on both sides of 2 GiB", async ({ page, browserName }) => {
  const responses = await Promise.all(
    ["/core/switch_core.wasm", "/core/switch_renderer.wasm"].map(path => page.request.get(path)));
  const bodies = await Promise.all(responses.map(async r => (r.ok() ? (await r.body()).subarray(0, 4) : null)));
  test.skip(bodies.some(body => body === null || !body.equals(WASM_MAGIC)), "the compiled modules are not served");
  await page.goto("/site.webmanifest");
  const hasAdapter = await page.evaluate(async () =>
    "gpu" in navigator && (await navigator.gpu.requestAdapter()) !== null);
  if (process.env.CI && browserName === "chromium") expect(hasAdapter).toBe(true);
  test.skip(!hasAdapter, "this machine offers the engine no WebGPU adapter; nothing can be drawn");

  const data = readProgram("gpu_draw_program.txt").subarray(DATA_PAGE, DATA_PAGE + DATA_PAGE_BYTES);
  const outcome = await page.evaluate(async ({ pages, places, data }): Promise<Outcome> => {
    const source = `
      const load = async (name, memory) =>
        (await import(new URL("/core/" + name, ${JSON.stringify(location.origin)}).href)).default({ wasmMemory: memory });
      const LINE = 2 ** 31;
      const PAGE_VA = 0x10003000, PAGE_BYTES = 0x1000, SPACE = 1; // GP_PICTURE_VA
      const WIDTH = 64, HEIGHT = 32, PITCH = WIDTH * 4, NEAR_ROWS = 12;
      // Offsets in the data page, and sizes.
      const PARTS = { vertices: [0x700, 168], indices: [0x900, 8], constants: [0x600, 0x100] };
      const run = async (data) => {
        const memory = new WebAssembly.Memory({ initial: ${pages}, maximum: ${pages}, shared: true });
        const view = new DataView(memory.buffer);
        const core = await load("switch_core.js", memory);
        if (core._emulator_create_ffi() === 0) throw new Error("emulator_create_ffi failed");
        const layoutPtr = core._layout_get_ffi() >>> 0;
        const guestRam = Number(view.getBigUint64(layoutPtr, true));
        const ring = Number(view.getBigUint64(layoutPtr + 5 * 8, true));
        const device = await (await navigator.gpu.requestAdapter()).requestDevice();
        const errors = [];
        device.addEventListener("uncapturederror", (event) => errors.push(event.error.message));
        const renderer = await load("switch_renderer.js", memory);
        const created = renderer._renderer_create_ffi(layoutPtr, renderer.WebGPU.importJsDevice(device), 0x16, 1);
        if (created !== 0) throw new Error("renderer_create_ffi: " + created);

        const push = (words) => {
          const words32 = new Int32Array(memory.buffer, ring, 2);
          const write = Atomics.load(words32, 0) >>> 0;
          new Uint32Array(memory.buffer, ring + 64 + write, words.length).set(words);
          Atomics.store(words32, 0, write + words.length * 4);
        };
        const float = (value) => new Uint32Array(new Float32Array([value]).buffer)[0];

        /* Gpu_Command_Draw (core/gpu/command_stream.h) and what follows it. */
        const pushDraw = (at, kind) => {
          const isIndexed = kind === "strip", isTextured = kind === "texture";
          const memories = [[at.target, PITCH * HEIGHT], [isIndexed ? at.vertexProgram : at.tableProgram, 0x200],
            [isTextured ? at.page + 0xe00 : at.fragmentProgram, 0x200],
            ...(isIndexed ? [[at.vertices, 168], [at.indices, 8]] : [[at.constants, 0x100]]),
            [at.depth, PITCH * HEIGHT]];
          const part = (index) => [index, 1, memories[index][1]];
          const words = [
            6, 0, 0, 0, 1, PITCH, 0, HEIGHT, 0, 0, 0xd5, WIDTH, HEIGHT, 0xf,
            ...[32, -16, 1, 32, 16, 0].map(float),
            ...(isIndexed ? [0, 0, WIDTH, HEIGHT] : isTextured ? [4, 4, 12, 24] : [50, 4, 12, 24]),
            1, isIndexed ? 5 : 4, 0, 0, 0, 0, isIndexed ? 4 : 3, 0, 0, 0, isIndexed ? 2 : 0,
            ...(isIndexed ? part(4) : [0, 0, 0]), ...part(1), ...part(2),
            isIndexed ? 0 : isTextured ? 2 : 1, isIndexed ? 1 : 0, isIndexed ? 2 : 0, memories.length,
            // The depth target: linear, D32_FLOAT, less, written.
            0, memories.length - 1, 1, PITCH, 0, HEIGHT, 0, 0, 0x0a, 2, 1, 0,
            // Blending: the table's color, a fifth of its red, and nothing of what was there.
            ...(isIndexed || isTextured ? new Array(10).fill(0) : [1, 12, 1, 1, 2, 1, ...[0.2, 1, 1, 1].map(float)]),
            // Textures: the pools of one entry each, and the constant buffer with the handle.
            PAGE_VA + 0xb00, 0, PAGE_VA + 0xb40, 0, 0, 0, SPACE, 1, 0, 0,
            ...memories.flatMap(([address, size]) => [address - guestRam, 0, size, 0]),
            ...(isIndexed
              ? [0, 24, ...part(3), 0, (0x02 << 21 | 7 << 27) >>> 0, 1, (12 << 7 | 0x02 << 21 | 7 << 27) >>> 0]
              : [0, 1, ...part(3), ...(isTextured ? [1, 1, ...part(3)] : [])]),
          ];
          if (words.length % 2 !== 0) words.push(0);
          words[1] = words.length * 4;
          push(words);
        };

        /* The data page as the draws' GPU addresses have it. */
        const pushMap = (page) =>
          push([9, 48, PAGE_VA, 0, PAGE_BYTES, 0, SPACE, 1, page - guestRam, 0, PAGE_BYTES, 0]);

        const finish = async () => {
          push([7, 8]); // a barrier
          for (let turn = 0; turn < 500; turn += 1) {
            const state = renderer._renderer_drain_ffi();
            if (state === 0) return;
            if (state === 2) await device.queue.onSubmittedWorkDone();
            await new Promise((resolve) => setTimeout(resolve, 0));
          }
          throw new Error("the drawn pixels never came");
        };

        const wrong = [];
        for (const place of ${JSON.stringify(places)}) {
          // Everything 64 KiB apart, on one side; then one thing over the line.
          const base = place === "above" ? LINE + 0x100000 : LINE - 0x100000;
          const at = { target: base, vertices: base + 0x10000, indices: base + 0x20000, constants: base + 0x30000,
            vertexProgram: base + 0x40000, tableProgram: base + 0x50000, fragmentProgram: base + 0x60000,
            depth: base + 0x70000, page: base + 0x80000 };
          if (place === "target") at.target = LINE - PITCH * 13 - 80;
          if (place === "depth") at.depth = LINE - PITCH * 13 - 80;
          if (place === "vertices") at.vertices = LINE - 24 * 4 - 6;
          if (place === "indices") at.indices = LINE - 4;
          if (place === "constants") at.constants = LINE - 0x20;
          if (place === "texture") at.page = LINE - 0xd00; // halfway through the texels
          if (place === "programs") at.vertexProgram = LINE - 0x60;
          const bytes = new Uint8Array(memory.buffer);
          const put = (address, offset, size) => bytes.set(data.subarray(offset, offset + size), address);
          for (const [name, [offset, size]] of Object.entries(PARTS)) put(at[name], offset, size);
          put(at.vertexProgram, 0, 0x200);
          put(at.tableProgram, 0x200, 0x200);
          put(at.fragmentProgram, 0x400, 0x200);
          for (let corner = 0; corner < 3; corner += 1) { // red
            view.setFloat32(at.constants + 0x30 + 16 * corner, 1, true);
            view.setFloat32(at.constants + 0x3c + 16 * corner, 1, true);
          }
          bytes.set(data, at.page);
          for (let i = 0; i < 0x200; i += 4) view.setUint32(at.page + 0xc00 + i, 0xff10a0f0, true);
          pushMap(at.page);
          bytes.fill(0x55, at.target, at.target + PITCH * HEIGHT);
          // Both shapes are at 0.5: the rows above NEAR_ROWS hide them.
          for (let i = 0; i < WIDTH * HEIGHT; i += 1) {
            view.setFloat32(at.depth + i * 4, i < WIDTH * NEAR_ROWS ? 0.25 : 0.75, true);
          }
          pushDraw(at, "strip");
          pushDraw(at, "table");
          pushDraw(at, "texture");
          await finish();
          for (let y = 0; y < HEIGHT; y += 1) {
            for (let x = 0; x < WIDTH; x += 1) {
              const isStrip = x >= 36 && x < 48 && y >= 8 && y < 24;
              const isTable = x >= 50 && x < 62 && y >= 4 && y < 28;
              const isTexture = x >= 4 && x < 16 && y >= 4 && y < 28;
              const isHidden = y < NEAR_ROWS;
              const isDrawn = (isStrip || isTable || isTexture) && !isHidden;
              const expected = !isDrawn ? 0x55555555 : isStrip ? 0xff66ff00 : isTable ? 0xff000033 : 0xff10a0f0;
              const shown = view.getUint32(at.target + y * PITCH + x * 4, true);
              if (shown !== expected && wrong.length < 10) {
                wrong.push(place + ": " + x + ", " + y + " is " + shown.toString(16));
              }
              const depth = view.getFloat32(at.depth + y * PITCH + x * 4, true);
              if (depth !== (isDrawn ? 0.5 : isHidden ? 0.25 : 0.75) && wrong.length < 10) {
                wrong.push(place + ": depth " + x + ", " + y + " is " + depth);
              }
            }
          }
        }
        return { wrong, errors };
      };
      onmessage = ({ data }) =>
        run(data).then(result => postMessage({ result }), e => postMessage({ error: String(e) }));
    `;
    const worker = new Worker(URL.createObjectURL(new Blob([source], { type: "text/javascript" })), { type: "module" });
    return new Promise((resolve, reject) => {
      worker.onmessage = (event: MessageEvent<{ result?: Outcome; error?: string }>) => {
        if (event.data.result) resolve(event.data.result);
        else reject(new Error(event.data.error));
      };
      worker.onerror = event => reject(new Error(event.message));
      worker.postMessage(new Uint8Array(data));
    });
  }, { pages: TOTAL_MEMORY_PAGES, places: PLACES, data: [...data] });

  expect(outcome.errors).toEqual([]);
  expect(outcome.wrong).toEqual([]);
});
