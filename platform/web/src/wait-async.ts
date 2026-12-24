/**
 * Waits on a shared int32 word without blocking the worker (docs/DESIGN.md
 * §6). Atomics.waitAsync is ES2024 and the lib target is ES2022, so it is
 * typed here. Engines without it poll every FALLBACK_POLL_MS.
 */

type WaitAsyncResult =
  | { readonly async: false; readonly value: "not-equal" | "timed-out" }
  | { readonly async: true; readonly value: Promise<"ok" | "timed-out"> };
type WaitAsync = (view: Int32Array, index: number, value: number, timeoutMs: number) => WaitAsyncResult;
const waitAsync: WaitAsync | undefined = (Atomics as unknown as { readonly waitAsync?: WaitAsync }).waitAsync;
const FALLBACK_POLL_MS = 4;

/** Resolves once `view[index]` differs from `observed` and is notified, or
 * after `timeoutMs` (undefined: no timeout). May resolve early. */
export async function waitForChange(
  view: Int32Array, index: number, observed: number, timeoutMs: number | undefined,
): Promise<void> {
  if (waitAsync !== undefined) {
    const result = waitAsync.call(Atomics, view, index, observed, timeoutMs ?? Infinity);
    if (result.async) await result.value;
    return;
  }
  const delay = Math.min(timeoutMs ?? FALLBACK_POLL_MS, FALLBACK_POLL_MS);
  await new Promise<void>((resolve) => setTimeout(resolve, delay));
}
