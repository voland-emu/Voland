/**
 * src/load-error.ts: what the user sees when the core refuses a file (§1.6).
 */
import assert from "node:assert/strict";
import { test } from "node:test";

import { DUMP_GUIDE_URL, describeLoadError } from "../../src/load-error.ts";

test("encrypted input explains itself and links the dumping guide", () => {
  const view = describeLoadError(8, "NCA header magic missing: ... (docs/DUMP.md)");
  assert.equal(view.title, "This file is encrypted");
  assert.equal(view.guideUrl, DUMP_GUIDE_URL);
  assert.ok(DUMP_GUIDE_URL.endsWith("/docs/DUMP.md"));
  assert.match(view.body, /decrypted NCA/);
  assert.match(view.body, /never reads NSP or XCI/);
});

test("other failures show the core message and no guide link", () => {
  const view = describeLoadError(2, "NSO segment ranges overlap");
  assert.equal(view.title, "Could not load this file");
  assert.equal(view.body, "NSO segment ranges overlap");
  assert.equal(view.guideUrl, null);
});

test("a failure with no message falls back to the code", () => {
  assert.equal(describeLoadError(4, "").body, "error code 4");
});
