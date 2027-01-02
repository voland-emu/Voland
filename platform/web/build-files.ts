import { createHash } from "node:crypto";
import { existsSync, readFileSync } from "node:fs";
import { join, resolve } from "node:path";
import type { Plugin } from "vite";

/**
 * Ties everything a build needs to its index.html, for the service worker
 * (docs/DESIGN.md §16, sw.ts):
 *
 * - The C modules in public/core are emitted a second time, into a directory
 *   under assets/ named after their contents, and bindings/core-url.ts is told
 *   its name. Together they have one name, so they come from one core build.
 * - index.html lists every file of the build in <meta name="voland-files">.
 *
 * Without the compiled core the build still works, and the page reports the
 * missing core as before.
 */

const CORE_FILES = ["switch_core.js", "switch_core.wasm", "switch_renderer.js", "switch_renderer.wasm"] as const;
const HASH_LENGTH = 12;
const ASSETS = "assets/";

interface CoreFile {
  readonly name:   string;
  readonly source: Uint8Array;
}

function readCoreFiles(publicDir: string): readonly CoreFile[] {
  return CORE_FILES
    .map((name) => ({ name, path: join(publicDir, "core", name) }))
    .filter(({ path }) => existsSync(path))
    .map(({ name, path }) => ({ name, source: readFileSync(path) }));
}

function coreDirectory(files: readonly CoreFile[]): string {
  const hash = createHash("sha256");
  files.forEach(({ name, source }) => hash.update(`${name}:${source.length}:`).update(source));
  return `${ASSETS}core-${hash.digest("hex").slice(0, HASH_LENGTH)}/`;
}

export function buildFiles(): Plugin {
  let coreFiles: readonly CoreFile[] = [];

  return {
    name: "voland-build-files",
    apply: "build",
    config(config) {
      const publicDir = config.publicDir === false ? null : resolve(config.root ?? ".", config.publicDir ?? "public");
      coreFiles = publicDir === null ? [] : readCoreFiles(publicDir);
      if (coreFiles.length === 0) return {};
      return { define: { __VOLAND_CORE_BASE__: JSON.stringify(`/${coreDirectory(coreFiles)}`) } };
    },
    buildStart() {
      const directory = coreDirectory(coreFiles);
      coreFiles.forEach(({ name, source }) => {
        this.emitFile({ type: "asset", fileName: directory + name, source });
      });
    },
    transformIndexHtml: {
      order: "post",
      handler: (_html, context) => {
        const files = Object.keys(context.bundle ?? {})
          .filter((name) => name.startsWith(ASSETS) && !name.endsWith(".map"))
          .map((name) => `/${name}`);
        return [{ tag: "meta", attrs: { name: "voland-files", content: files.join(" ") }, injectTo: "head" }];
      },
    },
  };
}
