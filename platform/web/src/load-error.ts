/**
 * Turns a core load failure into what the user sees (§1.6, §12, §25
 * Phase 1). Encrypted input is the common first-run mistake, so it gets a
 * dedicated explanation and a link to the dumping guide; everything else
 * shows the core's own message. Pure and DOM-free so it is unit-tested.
 */

/* RESULT_ENCRYPTED_INPUT, core/common/result.h (bindings/core.ts's ResultCode
 * mirrors it; a numeric constant here keeps this module loadable by Node's
 * type-stripping test runner, which cannot run `const enum`). */
const RESULT_ENCRYPTED_INPUT = 8;

/* RESULT_OK, same file and same reason. */
export const RESULT_OK = 0;

export interface LoadResult {
  readonly code: number;
  readonly message: string;
}

export const DUMP_GUIDE_URL = "https://github.com/voland-emu/Voland/blob/main/docs/DUMP.md";

export interface LoadErrorView {
  readonly title: string;
  readonly body: string;
  /** Present only when a guide helps; the UI renders it as a link. */
  readonly guideUrl: string | null;
}

export function describeLoadError(code: number, coreMessage: string): LoadErrorView {
  if (code === RESULT_ENCRYPTED_INPUT) {
    return {
      title: "This file is encrypted",
      body:
        "Voland only loads decrypted NCA files. It never reads NSP or XCI files, " +
        "and it contains no decryption code. Decrypt your own dump once with separate " +
        "tools, then select the resulting NCA.",
      guideUrl: DUMP_GUIDE_URL,
    };
  }
  const detail = coreMessage.length > 0 ? coreMessage : `error code ${code}`;
  return { title: "Could not load this file", body: detail, guideUrl: null };
}
