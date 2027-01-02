import { mkdir, mkdtemp, readFile, rm, writeFile } from "node:fs/promises";
import { createServer, type Server } from "node:http";
import type { AddressInfo } from "node:net";
import { tmpdir } from "node:os";
import { extname, join, normalize } from "node:path";
import { fileURLToPath } from "node:url";

import { expect, test, type Page } from "@playwright/test";
import { build, type Plugin } from "vite";

/*
 * A returning visitor gets what the server has now, and never parts of two
 * builds (docs/DESIGN.md §16, Service Worker). Two real production builds of
 * the page, one after the other on the same address. Their core is a stand-in
 * that only reports which build its .js and its .wasm came from, so this runs
 * without the compiled core.
 *
 * The server sends no COOP/COEP headers: a page that is isolated here got
 * them from the service worker.
 */

const WEB_ROOT = fileURLToPath(new URL("..", import.meta.url));
const MODULES = ["switch_core", "switch_renderer"] as const;
const GAME_ROUTE = "/game/0100000000010000";
const BUILD_TIMEOUT_MS = 60_000;

const CONTENT_TYPES: Readonly<Record<string, string>> = {
  ".css": "text/css",
  ".html": "text/html",
  ".js": "text/javascript",
  ".json": "application/json",
  ".wasm": "application/wasm",
};

type BuildName = "old" | "new";

/** What its loader throws ends up in the page's boot log. */
function standInModule(module: string, name: BuildName): string {
  return `export default async () => {
    const wasm = await (await fetch(new URL("${module}.wasm", import.meta.url))).text();
    throw new Error("${module} js=${name} wasm=" + wasm);
  };`;
}

/** Makes the page's own JavaScript say which build it is from. */
function markPage(name: BuildName): Plugin {
  return {
    name: "mark-page",
    transform: (code, id) =>
      (id.endsWith("/src/main.ts") ? { code: `${code}\ndocument.documentElement.dataset.build = "${name}";`, map: null } : null),
  };
}

async function buildPage(directory: string, name: BuildName): Promise<string> {
  const publicDir = join(directory, `${name}-public`);
  const outDir = join(directory, name);
  await mkdir(join(publicDir, "core"), { recursive: true });
  for (const module of MODULES) {
    await writeFile(join(publicDir, "core", `${module}.js`), standInModule(module, name));
    await writeFile(join(publicDir, "core", `${module}.wasm`), name);
  }
  await build({
    root: WEB_ROOT,
    configFile: join(WEB_ROOT, "vite.config.ts"),
    logLevel: "error",
    publicDir,
    plugins: [markPage(name)],
    build: { outDir, emptyOutDir: true },
  });
  return outDir;
}

interface Deployment {
  readonly origin: string;
  /** Serves another build from now on. Paths that `isBroken` picks get a 503. */
  readonly deploy: (root: string, isBroken?: (path: string) => boolean) => void;
  readonly stop: () => Promise<void>;
}

async function startDeployment(firstRoot: string): Promise<Deployment> {
  let root = firstRoot;
  let broken: (path: string) => boolean = () => false;

  const server: Server = createServer((request, response) => {
    const path = normalize(new URL(request.url ?? "/", "http://localhost").pathname);
    if (broken(path)) {
      response.writeHead(503).end();
      return;
    }
    const send = (file: string, body: Buffer): void => {
      response.writeHead(200, { "Content-Type": CONTENT_TYPES[extname(file)] ?? "application/octet-stream" }).end(body);
    };
    // Anything missing is the page, as on a host set up for client-side routes.
    readFile(join(root, path)).then(
      (body) => send(path, body),
      () => readFile(join(root, "index.html")).then((body) => send("index.html", body), () => response.writeHead(500).end()),
    );
  });
  await new Promise<void>((resolve) => { server.listen(0, "localhost", resolve); });

  return {
    origin: `http://localhost:${(server.address() as AddressInfo).port}`,
    deploy: (nextRoot, isBroken = () => false) => {
      root = nextRoot;
      broken = isBroken;
    },
    stop: async () => {
      if (!server.listening) return;
      const closed = new Promise<void>((resolve) => { server.close(() => resolve()); });
      server.closeAllConnections();
      await closed;
    },
  };
}

async function expectBuild(page: Page, name: BuildName): Promise<void> {
  await page.waitForFunction(() => crossOriginIsolated, undefined, { timeout: 15_000 });
  await expect(page.locator("html")).toHaveAttribute("data-build", name);
  await expect(page.locator("#boot-log")).toContainText(`switch_core js=${name} wasm=${name}`, { timeout: 15_000 });
}

/** Both modules, as the files the stored page names: they work offline. */
async function expectStored(page: Page, name: BuildName): Promise<void> {
  await expect.poll(() => page.evaluate(async () => {
    const shell = await caches.match("/index.html");
    const files = /<meta name="voland-files" content="([^"]*)"/.exec((await shell?.text()) ?? "")?.[1]?.split(" ") ?? [];
    const modules = files.filter((file) => file.endsWith(".wasm"));
    return Promise.all(modules.map(async (file) => (await caches.match(file))?.text()));
  }), { timeout: 15_000 }).toEqual([name, name]);
}

test.describe("a new build on the same address", () => {
  let directory = "";
  let oldBuild = "";
  let newBuild = "";
  let deployment: Deployment;

  test.beforeAll(async () => {
    test.setTimeout(BUILD_TIMEOUT_MS);
    directory = await mkdtemp(join(tmpdir(), "voland-redeploy-"));
    oldBuild = await buildPage(directory, "old");
    newBuild = await buildPage(directory, "new");
  });

  test.afterAll(async () => {
    await rm(directory, { recursive: true, force: true });
  });

  test.beforeEach(async ({ page }) => {
    deployment = await startDeployment(oldBuild);
    // The CPU worker, which loads the core, starts behind the WebGPU gate;
    // nothing here draws, so an engine build without WebGPU can pass it.
    await page.addInitScript(() => {
      if (!("gpu" in navigator)) Object.defineProperty(Navigator.prototype, "gpu", { value: {} });
    });
    await page.goto(deployment.origin);
    await expectBuild(page, "old");
    expect(await page.evaluate(() => navigator.serviceWorker.controller !== null)).toBe(true);
  });

  test.afterEach(async () => {
    await deployment.stop();
  });

  test("a reload shows it, with its own core", async ({ page }) => {
    deployment.deploy(newBuild);
    await page.reload();
    await expectBuild(page, "new");
  });

  test("it loads offline afterwards, at any route", async ({ page }) => {
    deployment.deploy(newBuild);
    await page.reload();
    await expectBuild(page, "new");
    await expectStored(page, "new");

    await deployment.stop();
    await page.goto(deployment.origin + GAME_ROUTE);
    await expectBuild(page, "new");
  });

  test("the old one stays whole offline when the new one did not arrive completely", async ({ page }) => {
    await expectStored(page, "old");
    deployment.deploy(newBuild, (path) => path.endsWith("switch_core.wasm"));
    await page.reload();
    await expect(page.locator("html")).toHaveAttribute("data-build", "new");

    await deployment.stop();
    await page.reload();
    await expectBuild(page, "old");
  });
});
