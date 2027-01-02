/**
 * Service Worker (docs/DESIGN.md section 16). Two jobs:
 *
 * 1. Re-inject COOP/COEP/CSP on every served response. Real deployments
 *    should set these at the server/hosting-config level; the SW path is
 *    the fallback for self-hosters who can't - and requires one reload on
 *    first visit before it can control the page (handled in main.ts).
 * 2. Serve one whole build, the newest one (see "Service Worker" there):
 *    - Navigations: index.html from the network, else the stored one. Any
 *      route gets it, so client-side routing survives a hard refresh at
 *      e.g. /game/:titleId.
 *    - /assets/: cache-first. Every name there, the C modules' included, is
 *      made from the file's contents (build-files.ts), so index.html decides
 *      which JavaScript, core and renderer run, and they belong together.
 *    - /api/: network only. Everything else: network-first.
 *
 * index.html is stored only after every file it lists, so the stored page
 * always works offline.
 */

const sw: ServiceWorkerGlobalScope = globalThis as unknown as ServiceWorkerGlobalScope;

const CACHE = "voland-v3";
const SHELL_URL = "/index.html";
const ASSETS_PATH = "/assets/";
/* What build-files.ts writes into index.html. */
const FILE_LIST_PATTERN = /<meta name="voland-files" content="([^"]*)"/;

/* COOP must be strict "same-origin" - "same-origin-allow-popups" never
 * yields crossOriginIsolated in shipping Chromium regardless of COEP (see
 * vite.config.ts for the full explanation and docs/DESIGN.md §16). */
const CROSS_ORIGIN_ISOLATION_HEADERS: ReadonlyArray<readonly [string, string]> = [
  ["Cross-Origin-Opener-Policy", "same-origin"],
  ["Cross-Origin-Embedder-Policy", "require-corp"],
  ["Content-Security-Policy", "frame-ancestors 'none'"],
];

function addCrossOriginIsolationHeaders(response: Response): Response {
  const headers = new Headers(response.headers);
  for (const [key, value] of CROSS_ORIGIN_ISOLATION_HEADERS) {
    headers.set(key, value);
  }
  return new Response(response.body, {
    status: response.status,
    statusText: response.statusText,
    headers,
  });
}

/** Downloads of assets under way, so that the page and storeShell() asking
 * for the same file share one. */
const downloads = new Map<string, Promise<Response>>();

async function downloadAsset(url: string): Promise<Response> {
  const response = await fetch(url);
  // Hosts set up for client-side routes answer a missing file with the page.
  const isPage = response.headers.get("Content-Type")?.startsWith("text/html") ?? false;
  if (isPage) return new Response(null, { status: 404, statusText: "Not Found" });
  if (response.ok) {
    const cache = await sw.caches.open(CACHE);
    await cache.put(url, response.clone());
  }
  return response;
}

async function asset(url: string): Promise<Response> {
  const cache = await sw.caches.open(CACHE);
  const cached = await cache.match(url);
  if (cached) return cached;

  const underWay = downloads.get(url);
  if (underWay) return (await underWay).clone();

  const download = downloadAsset(url).finally(() => downloads.delete(url));
  downloads.set(url, download);
  return (await download).clone();
}

/** The URLs of the assets an index.html lists, or null if it is not one of ours. */
function listedFiles(html: string): readonly string[] | null {
  const list = FILE_LIST_PATTERN.exec(html)?.[1];
  return list === undefined ? null : list.split(" ").filter(path => path !== "").map(path => new URL(path, location.origin).href);
}

/** Makes `shell` the page that is served offline, once all its files are
 * here. Until then, and if one cannot be had, the previous one stays. */
async function storeShell(shell: Response): Promise<void> {
  const html = await shell.clone().text();
  const files = listedFiles(html);
  if (!files) return;

  const cache = await sw.caches.open(CACHE);
  const previous = await cache.match(SHELL_URL);
  const previousHtml = await previous?.text();

  const responses = await Promise.all(files.map(asset));
  if (!responses.every(response => response.ok)) return;
  if (previousHtml === html) return;
  await cache.put(SHELL_URL, shell);

  // A page of the previous build may still be open, so its files stay too.
  const kept = new Set([...files, ...(listedFiles(previousHtml ?? "") ?? [])]);
  const stale = (await cache.keys()).filter(({ url }) => new URL(url).pathname.startsWith(ASSETS_PATH) && !kept.has(url));
  await Promise.all(stale.map(request => cache.delete(request)));
}

async function navigate(event: FetchEvent): Promise<Response> {
  const cache = await sw.caches.open(CACHE);
  let response: Response;
  try {
    // "no-cache": the browser's own HTTP cache must not answer with an old page.
    response = await fetch(SHELL_URL, { cache: "no-cache" });
  } catch (e) {
    const cached = await cache.match(SHELL_URL);
    if (cached) return addCrossOriginIsolationHeaders(cached);
    throw e;
  }
  if (!response.ok) {
    return addCrossOriginIsolationHeaders((await cache.match(SHELL_URL)) ?? response);
  }
  event.waitUntil(storeShell(response.clone()).catch((e: unknown) => {
    console.warn("this build is not stored for offline use:", e);
  }));
  return addCrossOriginIsolationHeaders(response);
}

async function networkFirst(request: Request): Promise<Response> {
  const cache = await sw.caches.open(CACHE);
  try {
    const response = await fetch(request);
    if (response.ok) await cache.put(request, response.clone());
    return addCrossOriginIsolationHeaders(response);
  } catch (e) {
    const cached = await cache.match(request);
    if (cached) return addCrossOriginIsolationHeaders(cached);
    throw e;
  }
}

sw.addEventListener("install", () => {
  sw.skipWaiting();
});

sw.addEventListener("activate", (event: ExtendableEvent) => {
  event.waitUntil((async () => {
    const stale = (await sw.caches.keys()).filter(name => name.startsWith("voland-") && name !== CACHE);
    await Promise.all(stale.map(name => sw.caches.delete(name)));
    await sw.clients.claim();
  })());
});

sw.addEventListener("fetch", (event: FetchEvent) => {
  const url = new URL(event.request.url);
  if (url.origin !== location.origin) return; // let cross-origin requests through untouched

  if (url.pathname.startsWith("/api/")) {
    event.respondWith(fetch(event.request).then(addCrossOriginIsolationHeaders));
    return;
  }

  if (event.request.mode === "navigate") {
    event.respondWith(navigate(event));
    return;
  }

  if (url.pathname.startsWith(ASSETS_PATH)) {
    event.respondWith(asset(event.request.url).then(addCrossOriginIsolationHeaders));
    return;
  }

  event.respondWith(networkFirst(event.request));
});
