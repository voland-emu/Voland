/**
 * The GPU worker's frame loop (docs/DESIGN.md §6 "Frame handoff"): waits
 * for the core to publish, shows the newest frame, and frees its slot.
 *
 * Consume is a store of the publish value that was read, not an increment:
 * after a skipped frame an increment would leave it behind the frame just
 * shown. It is stored only once `present` has finished reading the pixels,
 * which is what lets the core reuse the slot.
 *
 * After each frame the loop waits for the next display refresh, so a guest
 * that outruns the display has its older frames skipped and the worker's
 * event loop keeps running.
 *
 * Pure: everything is injected, so tests/unit/presenter.test.ts runs this
 * under Node with fakes. No imports, for the same reason.
 */

export interface PresenterHost {
  /** The publish and consume counters, as int32. */
  readPublish(): number;
  readConsume(): number;
  /** Stores `published` into the consume counter and wakes the CPU worker,
   * which may be holding a frame back. */
  storeConsume(published: number): void;
  /** Reads and shows the frame that made the publish counter `published`.
   * Must be done with its pixels when it returns. */
  present(published: number): void;
  /** Resolves once the publish counter differs from `observed`. May
   * resolve early. */
  waitForPublish(observed: number): Promise<void>;
  /** Resolves at the next display refresh. */
  nextRefresh(): Promise<void>;
}

export interface Presenter {
  /** Resolves once stop() has ended the loop; rejects if the host throws. */
  readonly done: Promise<void>;
  /** Ends the loop before its next frame. */
  stop(): void;
}

export function startPresenter(host: PresenterHost): Presenter {
  let stopped = false;

  const loop = async (): Promise<void> => {
    while (!stopped) {
      const published = host.readPublish();
      if (published === host.readConsume()) {
        await host.waitForPublish(published);
        continue;
      }
      host.present(published);
      host.storeConsume(published);
      await host.nextRefresh();
    }
  };

  return {
    done: loop(),
    stop: () => {
      stopped = true;
    },
  };
}
