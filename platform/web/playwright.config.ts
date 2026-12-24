import { defineConfig, devices } from "@playwright/test";

/**
 * Boot e2e (CLAUDE.md's `npm run e2e`): each engine loads the built app,
 * asserts crossOriginIsolated is active, and asserts the full 65535-page
 * (~4GiB) shared wasm32 memory allocation succeeds (§4/§16). Chromium,
 * Firefox and WebKit, because Safari is why the core is wasm32 (§16
 * "Browser requirements"). Runs against a production build under
 * `vite preview`, which serves the same COOP/COEP/CSP headers configured
 * in vite.config.ts - the dev server would work too, but a real build is
 * what actually ships.
 */
/* Full Chromium in its headless mode, not Playwright's default
 * chromium_headless_shell: the shell loses the WebGPU device at the first
 * draw to a canvas ("A valid external Instance reference no longer exists"),
 * so framebuffer.spec.ts cannot pass there. */
const CHROMIUM_CHANNEL = "chromium";

/* CI runners have no GPU, so Chromium gets its bundled software adapter
 * there: framebuffer.spec.ts then draws a real frame instead of skipping. */
const CHROMIUM_CI_ARGS = [
  "--enable-unsafe-webgpu",
  "--enable-features=Vulkan",
  "--use-vulkan=swiftshader",
  "--use-webgpu-adapter=swiftshader",
  "--use-angle=swiftshader",
  "--disable-vulkan-surface",
];

/* TEMPORARY: which flags let a CI runner draw to a WebGPU canvas. Removed
 * in the next commit. DEBUG makes the workers print Chromium's stderr. */
const VULKAN = ["--enable-unsafe-webgpu", "--ignore-gpu-blocklist", "--enable-features=Vulkan"];
interface Probe { readonly headless: boolean; readonly args: readonly string[] }
const PROBES: Readonly<Record<string, Probe>> = process.env.CI ? {
  "probe-xvfb-mesa": { headless: false, args: [...VULKAN, "--use-angle=vulkan"] },
  "probe-xvfb-mesa-native": { headless: false, args: [...VULKAN, "--use-vulkan=native", "--use-angle=vulkan"] },
  "probe-xvfb-swiftshader": { headless: false, args: [...VULKAN, "--use-vulkan=swiftshader", "--use-angle=swiftshader", "--use-webgpu-adapter=swiftshader"] },
  "probe-headless-mesa": { headless: true, args: [...VULKAN, "--use-angle=vulkan"] },
  "probe-headless-mesa-no-surface": { headless: true, args: [...VULKAN, "--use-angle=vulkan", "--disable-vulkan-surface"] },
} : {};
if (process.env.CI) process.env.DEBUG = "pw:browser";

export default defineConfig({
  testDir: "./e2e",
  timeout: 30_000,
  fullyParallel: true,
  forbidOnly: !!process.env.CI,
  retries: process.env.CI ? 2 : 0,
  reporter: "list",
  use: {
    baseURL: "http://localhost:5174",
    trace: "retain-on-failure",
  },
  webServer: {
    command: "npm run build && npm run preview",
    url: "http://localhost:5174",
    reuseExistingServer: !process.env.CI,
    timeout: 60_000,
  },
  projects: [
    { name: "chromium", use: { ...devices["Desktop Chrome"], channel: CHROMIUM_CHANNEL, launchOptions: { args: process.env.CI ? CHROMIUM_CI_ARGS : [] } } },
    ...Object.entries(PROBES).map(([name, { headless, args }]) => ({
      name,
      testMatch: "framebuffer.spec.ts",
      retries: 0,
      use: { ...devices["Desktop Chrome"], headless, channel: CHROMIUM_CHANNEL, launchOptions: { args: [...args, "--enable-logging=stderr"] } },
    })),
    { name: "firefox",  use: { ...devices["Desktop Firefox"] } },
    { name: "webkit",   use: { ...devices["Desktop Safari"] } },
  ],
});
