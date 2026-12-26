/**
 * platform/web/src/ui/App.tsx
 *
 * SolidJS shell mounted once the boot sequence reports all workers ready.
 * Phase 0 scope: a minimal landing surface that proves the reactive runtime
 * is alive and that the log/status streams keep flowing into the UI.
 * Phase 1+ will flesh this out into the game library + settings screens.
 */
import { For, Show, createSignal, onCleanup, onMount } from "solid-js";
import type { LoadErrorView, LoadResult } from "../load-error";
import { RESULT_OK, describeLoadError } from "../load-error";
import { KEYBOARD_HELP } from "../input";
import type { LogEntry } from "../log";
import { getLogHistory, getStatus, subscribeLogs, subscribeStatus } from "../log";

interface AppProps {
  readonly adapterLabel: string;
  readonly cpuBackend:   string;
  readonly guestRamMiB:  number;
  readonly loadProgram:  (file: File) => Promise<LoadResult>;
}

function App(props: AppProps) {
  const [logs, setLogs] = createSignal<readonly LogEntry[]>(getLogHistory().slice());
  const [status, setStatusSig] = createSignal(getStatus());
  const [loadError, setLoadError] = createSignal<LoadErrorView | null>(null);
  const [loaded, setLoaded] = createSignal<string | null>(null);

  async function onFile(event: Event): Promise<void> {
    const input = event.currentTarget as HTMLInputElement;
    const file = input.files?.[0];
    if (!file) return;
    setLoadError(null);
    setLoaded(null);
    const result = await props.loadProgram(file);
    if (result.code === RESULT_OK) setLoaded(file.name);
    else setLoadError(describeLoadError(result.code, result.message));
    input.value = ""; // allow re-selecting the same file after fixing it
  }

  onMount(() => {
    const offLogs = subscribeLogs((entry) => {
      setLogs((prev) => {
        const next = prev.length >= 500 ? prev.slice(1) : prev.slice();
        next.push(entry);
        return next;
      });
    });
    const offStatus = subscribeStatus((text) => setStatusSig(text));
    onCleanup(() => { offLogs(); offStatus(); });
  });

  return (
    <div class="voland-shell">
      <header class="voland-header">
        <div class="voland-brand">
          <span class="voland-title">Voland</span>
          <span class="voland-subtitle">Phase 0 · skeleton</span>
        </div>
        <div class="voland-status">{status()}</div>
      </header>

      <section class="voland-main">
        <div class="voland-hero">
          <h2>Runtime online.</h2>
          <p>Both workers initialised. The core is idle, waiting for a title.</p>
          <dl class="voland-facts">
            <div><dt>CPU backend</dt><dd>{props.cpuBackend}</dd></div>
            <div><dt>GPU adapter</dt><dd>{props.adapterLabel}</dd></div>
            <div><dt>Guest RAM</dt><dd>{props.guestRamMiB} MiB</dd></div>
          </dl>
          <label class="voland-load">
            Select a decrypted NCA
            <input type="file" data-testid="load-input" onChange={(e) => void onFile(e)} />
          </label>
          <details class="voland-controls">
            <summary>Controls</summary>
            <p>Press any button on a gamepad to connect it. The keyboard is player 1:</p>
            <dl>
              <For each={KEYBOARD_HELP}>
                {(row) => <><dt>{row.control}</dt><dd>{row.keys}</dd></>}
              </For>
            </dl>
          </details>
          <Show when={loaded()}>{(name) => <p class="voland-loaded">Loaded {name()}.</p>}</Show>
          <Show when={loadError()}>
            {(err) => (
              <div class="voland-error" role="alert" data-testid="load-error">
                <strong>{err().title}</strong>
                <p>{err().body}</p>
                <Show when={err().guideUrl}>
                  {(url) => <a href={url()} target="_blank" rel="noopener noreferrer">Read the dumping guide</a>}
                </Show>
              </div>
            )}
          </Show>
        </div>

        <aside class="voland-log">
          <header>event log</header>
          <div class="voland-log-scroll">
            <For each={logs()}>
              {(entry) => (
                <p class={`log-line log-${entry.level}`}>
                  {`[${entry.level.toUpperCase().padEnd(5, " ")}] ${entry.message}`}
                </p>
              )}
            </For>
          </div>
        </aside>
      </section>
    </div>
  );
}

export default App;
