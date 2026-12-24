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

/* CI runners have no GPU, so there Chromium draws with its bundled software
 * Vulkan driver, and framebuffer.spec.ts shows a real frame instead of
 * skipping. It has to run headed, under Xvfb (ci.yml): headless on such a
 * machine Chromium has no GPU compositing, and it drops the WebGPU device
 * at the first canvas it has to present. */
const CHROMIUM_CI_OPTIONS = {
  headless: false,
  launchOptions: {
    args: [
      "--enable-unsafe-webgpu",
      "--ignore-gpu-blocklist",
      "--enable-features=Vulkan",
      "--use-vulkan=swiftshader",
      "--use-angle=swiftshader",
      "--use-webgpu-adapter=swiftshader",
    ],
  },
};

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
    { name: "chromium", use: { ...devices["Desktop Chrome"], channel: CHROMIUM_CHANNEL, ...(process.env.CI ? CHROMIUM_CI_OPTIONS : {}) } },
    { name: "firefox",  use: { ...devices["Desktop Firefox"] } },
    { name: "webkit",   use: { ...devices["Desktop Safari"] } },
  ],
});
