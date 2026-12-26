import { readFileSync } from "node:fs";
import { fileURLToPath } from "node:url";

/** An NRO that tests/gpu_program_test.c has written as text. */
export function readProgram(name: string): Buffer {
  const text = readFileSync(fileURLToPath(new URL(`../../../tests/${name}`, import.meta.url)), "utf8");
  const [size, ...lines] = text.trimEnd().split(/\r?\n/).map((line) => line.split(" "));
  if (size?.[0] !== "size") throw new Error(`tests/${name}: no size`);
  const nro = Buffer.alloc(Number(size[1]));
  for (const [offset = "", hex = ""] of lines) nro.write(hex, Number.parseInt(offset, 16), "hex");
  return nro;
}
