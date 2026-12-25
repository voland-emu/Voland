/**
 * Self-yield (docs/DESIGN.md §6): a MessageChannel round trip is one macrotask
 * with no clamp (setTimeout clamps nested calls to 4 ms). The message carries
 * nothing; it never leaves the worker.
 */
const channel = new MessageChannel();
const pending: Array<() => void> = [];
channel.port1.onmessage = (): void => {
  pending.shift()?.();
};

/** One turn of the event loop, so queued messages run. */
export function yieldToEvents(): Promise<void> {
  return new Promise((resolve) => {
    pending.push(resolve);
    channel.port2.postMessage(null);
  });
}
