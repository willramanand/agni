import { type KeyboardEvent, useEffect, useId, useMemo, useRef, useState } from "react";
import { Link } from "react-router-dom";
import {
  PLAYGROUND_SAMPLES,
  PLAYGROUND_SAMPLE_BY_ID,
} from "../data/playground-samples.ts";
import { CURRENT_RELEASE_VERSION } from "../data/releases.ts";
import { RELEASE_SNAPSHOTS } from "../generated/release-snapshots.ts";
import {
  MAX_PLAYGROUND_SOURCE_BYTES,
  PlaygroundError,
  cancelPlaygroundJob,
  createPlaygroundJob,
  measureSourceBytes,
  type PlaygroundAction,
  type PlaygroundJobStatus,
} from "../lib/playground.ts";

const DIAGNOSTIC_CODE_RE = /^[A-Z]\d{4}$/;

const COMPILER_OPTIONS =
  RELEASE_SNAPSHOTS.length > 0
    ? RELEASE_SNAPSHOTS.map((s) => ({ id: s.tag, label: `Agni ${s.tag}` }))
    : [{ id: `v${CURRENT_RELEASE_VERSION}`, label: `Agni v${CURRENT_RELEASE_VERSION}` }];

function CopyButton({ text, label = "Copy" }: { text: string; label?: string }) {
  const [copied, setCopied] = useState(false);

  async function onCopy() {
    try {
      await navigator.clipboard.writeText(text);
      setCopied(true);
      window.setTimeout(() => setCopied(false), 1800);
    } catch {
      setCopied(false);
    }
  }

  return (
    <button
      type="button"
      onClick={() => void onCopy()}
      className="shrink-0 rounded-md border border-border-subtle bg-surface px-2 py-1 font-mono text-[11px] font-medium text-text-secondary hover:border-agni-orange/60 hover:text-text-primary transition"
    >
      {copied ? "Copied" : label}
    </button>
  );
}

export function PlayPage() {
  const [sampleId, setSampleId] = useState<string>(PLAYGROUND_SAMPLES[0].id);
  const [compilerId, setCompilerId] = useState<string>(COMPILER_OPTIONS[0].id);
  const [source, setSource] = useState<string>(PLAYGROUND_SAMPLES[0].code);
  const [job, setJob] = useState<PlaygroundJobStatus | null>(null);
  const [clientError, setClientError] = useState<string | null>(null);
  const [busyAction, setBusyAction] = useState<PlaygroundAction | null>(null);

  const abortRef = useRef<AbortController | null>(null);
  const gutterRef = useRef<HTMLDivElement>(null);
  const sampleSelectId = useId();
  const compilerSelectId = useId();
  const editorId = useId();

  const sample = PLAYGROUND_SAMPLE_BY_ID[sampleId] ?? PLAYGROUND_SAMPLES[0];
  const sourceBytes = useMemo(() => measureSourceBytes(source), [source]);
  const overLimit = sourceBytes > MAX_PLAYGROUND_SOURCE_BYTES;
  const lineCount = useMemo(() => Math.max(1, source.split("\n").length), [source]);

  useEffect(() => {
    window.scrollTo({ top: 0 });
  }, []);

  useEffect(() => {
    return () => {
      abortRef.current?.abort();
    };
  }, []);

  function handleSelectSample(nextId: string) {
    const next = PLAYGROUND_SAMPLE_BY_ID[nextId];
    if (!next) return;
    abortRef.current?.abort();
    setSampleId(next.id);
    setSource(next.code);
    setJob(null);
    setClientError(null);
    setBusyAction(null);
  }

  function handleReset() {
    abortRef.current?.abort();
    setSource(sample.code);
    setJob(null);
    setClientError(null);
    setBusyAction(null);
  }

  function handleEditorKeyDown(e: KeyboardEvent<HTMLTextAreaElement>) {
    if (e.key === "Tab" && !e.shiftKey) {
      e.preventDefault();
      const target = e.currentTarget;
      const start = target.selectionStart;
      const end = target.selectionEnd;
      const nextValue = `${source.slice(0, start)}  ${source.slice(end)}`;
      setSource(nextValue);
      window.requestAnimationFrame(() => {
        target.selectionStart = start + 2;
        target.selectionEnd = start + 2;
      });
    }
  }

  async function handleAction(action: PlaygroundAction) {
    abortRef.current?.abort();
    const controller = new AbortController();
    abortRef.current = controller;
    setBusyAction(action);
    setClientError(null);

    try {
      const result = await createPlaygroundJob(
        {
          action,
          compilerId,
          sampleId: sample.id,
          source,
        },
        {
          runnerEnabled: false,
          signal: controller.signal,
        },
      );
      if (abortRef.current === controller) {
        setJob(result);
      }
    } catch (err) {
      if (abortRef.current === controller) {
        setJob(null);
        setClientError(
          err instanceof PlaygroundError
            ? err.message
            : err instanceof Error
              ? err.message
              : "Failed to submit playground job.",
        );
      }
    } finally {
      if (abortRef.current === controller) {
        abortRef.current = null;
        setBusyAction(null);
      }
    }
  }

  async function handleCancel() {
    abortRef.current?.abort();
    abortRef.current = null;
    const cancelled = await cancelPlaygroundJob(job?.jobId ?? `cancelled-${sample.id}`, {
      runnerEnabled: false,
    });
    setJob({ ...cancelled, compilerId });
    setBusyAction(null);
    setClientError(null);
  }

  const stateBadgeClass =
    job?.state === "completed"
      ? "border-emerald-500/40 bg-emerald-500/10 text-emerald-700 dark:text-emerald-300"
      : job?.state === "cancelled"
        ? "border-border-subtle bg-surface-muted text-text-secondary"
        : job?.state === "timeout"
          ? "border-rose-500/40 bg-rose-500/10 text-rose-700 dark:text-rose-300"
          : "border-amber-500/40 bg-amber-500/10 text-amber-800 dark:text-amber-200";

  return (
    <main id="main-content" className="mx-auto max-w-7xl px-4 py-8 sm:px-6 sm:py-10 space-y-6">
      <header className="space-y-3">
        <div className="inline-flex items-center gap-2 rounded-full border border-agni-orange/35 bg-agni-orange/10 px-3 py-1 font-mono text-xs font-semibold text-agni-orange">
          Local CLI Workflow · Sandbox Preview
        </div>
        <div className="flex flex-col gap-2 sm:flex-row sm:items-end sm:justify-between">
          <div>
            <h1 className="font-display text-3xl sm:text-4xl font-bold tracking-tight text-text-primary">
              Agni <span className="agni-gradient-text">Playground</span>
            </h1>
            <p className="mt-1 max-w-3xl text-sm text-text-secondary">
              Edit vetted Agni snippets and copy ready-to-run local CLI commands for{" "}
              <code className="font-mono text-xs">agni check</code>,{" "}
              <code className="font-mono text-xs">agni run</code>, and{" "}
              <code className="font-mono text-xs">agni fmt</code>.
            </p>
          </div>
          <Link
            to="/install"
            className="shrink-0 text-xs font-semibold text-agni-orange hover:underline"
          >
            Install local toolchain →
          </Link>
        </div>
      </header>

      <div
        role="note"
        className="rounded-xl border border-amber-500/40 bg-amber-500/10 px-4 py-3 text-xs sm:text-sm text-text-primary"
      >
        <p className="font-semibold text-amber-800 dark:text-amber-200">
          Remote execution is not enabled yet
        </p>
        <p className="mt-1 text-text-secondary">
          This build runs without a remote compiler sandbox (
          <code className="font-mono text-xs">runnerEnabled: false</code>). Clicking Check, Run,
          or Format returns an honest <code className="font-mono text-xs">unavailable</code> status
          with <code className="font-mono text-xs">isLiveExecution: false</code> — example output is
          never presented as a live execution result.
        </p>
      </div>

      <section
        aria-label="Playground controls"
        className="flex flex-col gap-3 rounded-2xl border border-border-subtle bg-surface-elevated p-4 lg:flex-row lg:items-end lg:justify-between"
      >
        <div className="flex flex-col gap-3 sm:flex-row sm:items-end">
          <div className="space-y-1">
            <label htmlFor={sampleSelectId} className="block font-mono text-[11px] uppercase tracking-wider text-text-muted">
              Sample
            </label>
            <select
              id={sampleSelectId}
              value={sample.id}
              onChange={(e) => handleSelectSample(e.target.value)}
              className="w-full sm:w-64 rounded-lg border border-border-subtle bg-surface px-3 py-2 text-sm text-text-primary focus:border-agni-orange focus:outline-none"
            >
              {PLAYGROUND_SAMPLES.map((item) => (
                <option key={item.id} value={item.id}>
                  {item.title}
                </option>
              ))}
            </select>
          </div>

          <div className="space-y-1">
            <label htmlFor={compilerSelectId} className="block font-mono text-[11px] uppercase tracking-wider text-text-muted">
              Compiler
            </label>
            <select
              id={compilerSelectId}
              value={compilerId}
              onChange={(e) => setCompilerId(e.target.value)}
              className="w-full sm:w-40 rounded-lg border border-border-subtle bg-surface px-3 py-2 font-mono text-xs text-text-primary focus:border-agni-orange focus:outline-none"
            >
              {COMPILER_OPTIONS.map((opt) => (
                <option key={opt.id} value={opt.id}>
                  {opt.label}
                </option>
              ))}
            </select>
          </div>
        </div>

        <div className="flex flex-wrap items-center gap-2">
          <button
            type="button"
            disabled={busyAction !== null}
            onClick={() => void handleAction("check")}
            className="rounded-lg border border-border-subtle bg-surface px-3.5 py-2 text-xs font-semibold text-text-primary hover:border-agni-orange/60 disabled:opacity-50 transition"
          >
            {busyAction === "check" ? "Checking…" : "Check"}
          </button>
          <button
            type="button"
            disabled={busyAction !== null}
            onClick={() => void handleAction("run")}
            className="agni-btn-chamfer px-4 py-2 text-xs disabled:opacity-50"
          >
            {busyAction === "run" ? "Running…" : "Run"}
          </button>
          <button
            type="button"
            disabled={busyAction !== null}
            onClick={() => void handleAction("format")}
            className="rounded-lg border border-border-subtle bg-surface px-3.5 py-2 text-xs font-semibold text-text-primary hover:border-agni-orange/60 disabled:opacity-50 transition"
          >
            {busyAction === "format" ? "Formatting…" : "Format"}
          </button>
          <button
            type="button"
            onClick={() => void handleCancel()}
            className="rounded-lg border border-border-subtle bg-surface px-3.5 py-2 text-xs font-medium text-text-secondary hover:border-rose-500/50 hover:text-text-primary transition"
          >
            Cancel
          </button>
          <button
            type="button"
            onClick={handleReset}
            className="rounded-lg border border-border-subtle bg-surface px-3.5 py-2 text-xs font-medium text-text-secondary hover:border-agni-orange/60 hover:text-text-primary transition"
          >
            Reset
          </button>
        </div>
      </section>

      <div className="grid gap-6 lg:grid-cols-12">
        <section className="lg:col-span-7 flex flex-col overflow-hidden rounded-2xl border border-border-subtle bg-surface-elevated">
          <div className="flex flex-wrap items-center justify-between gap-2 border-b border-border-subtle bg-surface-muted/60 px-4 py-2.5">
            <div className="flex items-center gap-2 min-w-0">
              <label htmlFor={editorId} className="font-mono text-xs font-semibold text-text-primary truncate">
                {sample.filename}
              </label>
              {sample.localOnly ? (
                <span className="rounded-full border border-sky-500/40 bg-sky-500/10 px-2 py-0.5 font-mono text-[10px] font-semibold text-sky-700 dark:text-sky-300">
                  local-only
                </span>
              ) : null}
            </div>
            <span
              className={`font-mono text-[11px] ${
                overLimit ? "font-semibold text-rose-600 dark:text-rose-400" : "text-text-muted"
              }`}
            >
              {sourceBytes.toLocaleString()} / {MAX_PLAYGROUND_SOURCE_BYTES.toLocaleString()} B (64 KiB max)
            </span>
          </div>

          <div className="relative flex min-h-[24rem] flex-1 bg-surface">
            <div
              ref={gutterRef}
              aria-hidden="true"
              className="select-none overflow-hidden border-r border-border-subtle bg-surface-muted/40 px-3 py-3 text-right font-mono text-xs leading-6 text-text-muted"
            >
              {Array.from({ length: lineCount }, (_, idx) => (
                <div key={idx + 1}>{idx + 1}</div>
              ))}
            </div>
            <textarea
              id={editorId}
              value={source}
              spellCheck={false}
              autoCapitalize="off"
              autoComplete="off"
              onChange={(e) => setSource(e.target.value)}
              onKeyDown={handleEditorKeyDown}
              onScroll={(e) => {
                if (gutterRef.current) {
                  gutterRef.current.scrollTop = e.currentTarget.scrollTop;
                }
              }}
              aria-invalid={overLimit}
              className="min-h-[24rem] flex-1 resize-y bg-transparent px-4 py-3 font-mono text-xs leading-6 text-text-primary focus:outline-none focus:ring-2 focus:ring-inset focus:ring-agni-orange/60"
            />
          </div>

          <div className="border-t border-border-subtle bg-surface-muted/40 px-4 py-2 text-[11px] text-text-muted flex flex-wrap items-center justify-between gap-2">
            <span>{sample.description}</span>
            <span className="font-mono">Tab inserts 2 spaces</span>
          </div>
        </section>

        <section className="lg:col-span-5 flex flex-col gap-4">
          <div
            aria-live="polite"
            className="rounded-2xl border border-border-subtle bg-surface-elevated overflow-hidden"
          >
            <div className="flex flex-wrap items-center justify-between gap-2 border-b border-border-subtle bg-surface-muted/60 px-4 py-2.5">
              <h2 className="font-display text-sm font-bold text-text-primary">Output</h2>
              {job ? (
                <div className="flex items-center gap-2">
                  <span
                    className={`rounded-full border px-2 py-0.5 font-mono text-[10px] font-semibold ${stateBadgeClass}`}
                  >
                    {job.state}
                  </span>
                  <span className="font-mono text-[10px] text-text-muted">
                    {job.isLiveExecution ? "live" : "not executed"}
                  </span>
                </div>
              ) : (
                <span className="font-mono text-[10px] text-text-muted">idle</span>
              )}
            </div>

            <div className="p-4 space-y-3 text-xs">
              {clientError ? (
                <div
                  role="alert"
                  className="rounded-lg border border-rose-500/40 bg-rose-500/10 p-3 text-rose-800 dark:text-rose-200"
                >
                  {clientError}
                </div>
              ) : null}

              {job ? (
                <>
                  <dl className="grid grid-cols-2 gap-2 rounded-lg border border-border-subtle bg-surface p-2.5 font-mono text-[11px]">
                    <div>
                      <dt className="text-text-muted">Job ID</dt>
                      <dd className="truncate text-text-primary" title={job.jobId}>
                        {job.jobId}
                      </dd>
                    </div>
                    <div>
                      <dt className="text-text-muted">Compiler</dt>
                      <dd className="text-text-primary">{job.compilerId}</dd>
                    </div>
                    <div>
                      <dt className="text-text-muted">Exit code</dt>
                      <dd className="text-text-primary">
                        {job.exitCode === null ? "—" : job.exitCode}
                      </dd>
                    </div>
                    <div>
                      <dt className="text-text-muted">Truncated</dt>
                      <dd className="text-text-primary">{job.truncated ? "yes" : "no"}</dd>
                    </div>
                  </dl>

                  {job.stdout ? (
                    <div className="space-y-1">
                      <div className="font-mono text-[11px] uppercase tracking-wider text-text-muted">
                        stdout
                      </div>
                      <pre className="overflow-x-auto rounded-lg border border-border-subtle bg-surface p-3 font-mono text-xs text-text-primary whitespace-pre-wrap">
                        {job.stdout}
                      </pre>
                    </div>
                  ) : null}

                  {job.stderr ? (
                    <div className="space-y-1">
                      <div className="font-mono text-[11px] uppercase tracking-wider text-text-muted">
                        stderr / status
                      </div>
                      <pre className="overflow-x-auto rounded-lg border border-border-subtle bg-surface p-3 font-mono text-xs text-text-secondary whitespace-pre-wrap">
                        {job.stderr}
                      </pre>
                    </div>
                  ) : null}

                  {job.diagnostics.length > 0 ? (
                    <div className="space-y-1.5">
                      <div className="font-mono text-[11px] uppercase tracking-wider text-text-muted">
                        Diagnostics
                      </div>
                      <ul className="space-y-1.5">
                        {job.diagnostics.map((d, idx) => (
                          <li
                            key={`${d.code ?? "diag"}-${d.line}-${d.column}-${idx}`}
                            className="rounded-lg border border-border-subtle bg-surface p-2.5 text-xs"
                          >
                            <div className="flex flex-wrap items-center gap-2 font-mono text-[11px]">
                              {d.code ? (
                                DIAGNOSTIC_CODE_RE.test(d.code) ? (
                                  <Link
                                    to={`/errors/${d.code}`}
                                    className="font-semibold text-agni-orange hover:underline"
                                  >
                                    {d.code}
                                  </Link>
                                ) : (
                                  <span className="font-semibold text-text-secondary">
                                    {d.code}
                                  </span>
                                )
                              ) : null}
                              <span className="text-text-muted">
                                line {d.line}, col {d.column}
                              </span>
                            </div>
                            <p className="mt-1 text-text-primary">{d.message}</p>
                          </li>
                        ))}
                      </ul>
                    </div>
                  ) : null}
                </>
              ) : !clientError ? (
                <p className="text-text-secondary leading-relaxed">
                  Select <strong>Check</strong>, <strong>Run</strong>, or <strong>Format</strong>{" "}
                  to test the asynchronous runner contract. Because remote execution is disabled in
                  this build, no code runs in the browser and no fake stdout is displayed.
                </p>
              ) : null}
            </div>
          </div>

          <div className="rounded-2xl border border-border-subtle bg-surface-elevated p-4 space-y-3">
            <div className="flex items-center justify-between gap-2">
              <h2 className="font-display text-sm font-bold text-text-primary">
                Run locally with the Agni CLI
              </h2>
              <CopyButton text={sample.localCommands.join("\n")} label="Copy all" />
            </div>

            {sample.localOnly && sample.localOnlyReason ? (
              <p className="rounded-lg border border-sky-500/30 bg-sky-500/10 px-3 py-2 text-xs text-text-primary">
                <strong>Local-only sample:</strong> {sample.localOnlyReason}
              </p>
            ) : null}

            <ul className="space-y-2">
              {sample.localCommands.map((cmd) => (
                <li
                  key={cmd}
                  className="flex items-center justify-between gap-2 rounded-lg border border-border-subtle bg-surface px-3 py-2"
                >
                  <code className="font-mono text-xs text-text-primary truncate">{cmd}</code>
                  <CopyButton text={cmd} />
                </li>
              ))}
            </ul>

            <div className="border-t border-border-subtle pt-3 space-y-1.5">
              <h3 className="font-mono text-[11px] uppercase tracking-wider text-text-muted">
                Expected local output (reference only)
              </h3>
              <pre className="overflow-x-auto rounded-lg border border-dashed border-border-subtle bg-surface px-3 py-2 font-mono text-xs text-text-secondary whitespace-pre-wrap">
                {sample.expectedOutput}
              </pre>
            </div>

            {(sample.relatedDocs.length > 0 || sample.relatedPackages.length > 0) ? (
              <div className="flex flex-wrap gap-2 pt-1">
                {sample.relatedDocs.map((doc) => (
                  <Link
                    key={doc.to}
                    to={doc.to}
                    className="rounded-md border border-border-subtle bg-surface px-2.5 py-1 text-[11px] font-medium text-text-secondary hover:border-agni-orange/60 hover:text-text-primary transition"
                  >
                    {doc.label}
                  </Link>
                ))}
                {sample.relatedPackages.map((pkg) => (
                  <a
                    key={pkg}
                    href={`https://pkg.agnilang.org/packages/${pkg}`}
                    target="_blank"
                    rel="noreferrer"
                    className="rounded-md border border-border-subtle bg-surface px-2.5 py-1 font-mono text-[11px] text-agni-orange hover:border-agni-orange/60 transition"
                  >
                    {pkg} ↗
                  </a>
                ))}
              </div>
            ) : null}
          </div>
        </section>
      </div>
    </main>
  );
}
