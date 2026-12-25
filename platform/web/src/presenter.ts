/**
 * The GPU worker's frame loop (docs/DESIGN.md §6 "Frame handoff"): waits
 * for the core to publish, shows the newest frame, and frees its slot.
 *
 * Presenting frees the slot: the renderer stores the publish value it read
 * into the consume counter once it has the pixels (core/gpu/framebuffer.h).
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
  /** Shows the newest frame, frees its slot and every older one, and wakes
   * the CPU worker, which may be holding a frame back. */
  present(): void;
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
      host.present();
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
