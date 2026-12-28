import { useMemo, useState } from "react";
import { Link, useParams } from "react-router-dom";
import { PUBLIC_BENCHMARKS } from "../generated/benchmarks-data.ts";
import { isDatasetStale } from "../lib/benchmarks-validation.ts";

function fmtMs(v: number): string {
  return `${v.toFixed(1)} ms`;
}

function fmtRatio(v: number): string {
  return `${v.toFixed(3)}×`;
}

export function BenchmarksPage() {
  const { runId } = useParams();
  const [kindFilter, setKindFilter] = useState<string>("all");
  const stale = isDatasetStale(PUBLIC_BENCHMARKS.updated_utc);

  const visibleRuns = useMemo(() => {
    if (runId) {
      return PUBLIC_BENCHMARKS.runs.filter((r) => r.id === runId);
    }
    if (kindFilter === "all") return PUBLIC_BENCHMARKS.runs;
    return PUBLIC_BENCHMARKS.runs.filter((r) => r.kind === kindFilter);
  }, [runId, kindFilter]);

  return (
    <main id="main-content" className="mx-auto max-w-5xl px-4 py-10 sm:px-6 lg:px-8">
      <header className="mb-8 border-b border-border-subtle pb-6">
        <div className="flex flex-wrap items-center gap-2 text-xs font-mono text-text-muted">
          <span>Toolchain {PUBLIC_BENCHMARKS.toolchain_version}</span>
          <span aria-hidden="true">·</span>
          <span>Measured {PUBLIC_BENCHMARKS.updated_utc.slice(0, 10)}</span>
          <span aria-hidden="true">·</span>
          <span>Lab series (sanitized)</span>
          {stale && (
            <span className="rounded border border-amber-500/40 bg-amber-500/10 px-2 py-0.5 text-amber-700 dark:text-amber-300">
              Dataset &gt; 90 days old
            </span>
          )}
        </div>
        <h1 className="mt-2 text-3xl font-bold tracking-tight text-text-primary">
          {runId ? `Benchmark Run · ${runId}` : "Agni Benchmarks & Reproducible Demonstrations"}
        </h1>
        <p className="mt-3 max-w-3xl text-sm leading-6 text-text-secondary">
          Every number below is regenerated from sanitized raw samples (<code>samples.ndjson</code>)
          with paired A/B or A/A controls. Synthetic lab runs are labeled explicitly; unavailable
          compilers on a host are disclosed rather than estimated.
        </p>
        <div className="mt-4 flex flex-wrap gap-3 text-sm">
          <Link
            to="/benchmarks/methodology"
            className="rounded-lg border border-border-subtle bg-surface-muted px-3 py-1.5 font-medium text-text-primary hover:border-agni-orange"
          >
            Read methodology &amp; proof modes →
          </Link>
          {runId && (
            <Link
              to="/benchmarks"
              className="rounded-lg border border-border-subtle px-3 py-1.5 font-medium text-text-secondary hover:text-text-primary"
            >
              ← All benchmark runs
            </Link>
          )}
        </div>
      </header>

      {!runId && (
        <section aria-label="Filter benchmark runs" className="mb-6 flex flex-wrap items-center gap-2">
          <span className="text-xs font-semibold uppercase tracking-wide text-text-muted">Series:</span>
          {["all", "paired-ab", "aa-control"].map((k) => (
            <button
              key={k}
              type="button"
              onClick={() => setKindFilter(k)}
              aria-pressed={kindFilter === k}
              className={`rounded-md border px-3 py-1 text-xs font-mono ${
                kindFilter === k
                  ? "border-agni-orange bg-agni-orange/15 text-text-primary font-semibold"
                  : "border-border-subtle bg-surface text-text-secondary hover:text-text-primary"
              }`}
            >
              {k}
            </button>
          ))}
        </section>
      )}

      {visibleRuns.length === 0 ? (
        <section className="rounded-xl border border-border-subtle bg-surface-muted p-6">
          <h2 className="text-lg font-semibold text-text-primary">Benchmark run not found</h2>
          <p className="mt-2 text-sm text-text-secondary">
            No published series matches <code>{runId}</code>.
          </p>
        </section>
      ) : (
        <section aria-label="Measured series" className="space-y-6">
          {visibleRuns.map((run) => (
            <article
              key={run.id}
              className="rounded-xl border border-border-subtle bg-surface-muted/60 p-5"
            >
              <div className="flex flex-wrap items-baseline justify-between gap-2">
                <h2 className="text-lg font-semibold text-text-primary">
                  <Link to={`/benchmarks/runs/${run.id}`} className="hover:underline">
                    {run.title}
                  </Link>
                </h2>
                <span className="rounded-full border border-border-subtle bg-surface px-2.5 py-0.5 font-mono text-xs text-text-secondary">
                  {run.kind} · {run.status}
                </span>
              </div>
              <p className="mt-2 text-xs font-mono text-text-muted">
                Host: {run.host_os} {run.host_machine} ({run.logical_cpus} logical CPUs) · Commit:{" "}
                {run.repo_commit.slice(0, 12)} · Samples: {run.total_samples} · Date:{" "}
                {run.created_utc.slice(0, 10)}
              </p>
              <p className="mt-2 text-sm text-text-secondary">{run.notes}</p>

              <div className="mt-4 overflow-x-auto">
                <table className="w-full border-collapse text-left text-xs sm:text-sm">
                  <caption className="sr-only">{run.title} measured timings</caption>
                  <thead>
                    <tr className="border-b border-border-subtle text-text-muted">
                      <th scope="col" className="py-2 pr-4 font-semibold">Case / Edit</th>
                      <th scope="col" className="py-2 pr-4 font-semibold">Mode</th>
                      <th scope="col" className="py-2 pr-4 font-semibold">Baseline median (p95)</th>
                      <th scope="col" className="py-2 pr-4 font-semibold">Candidate median (p95)</th>
                      <th scope="col" className="py-2 pr-4 font-semibold">Paired ratio (CI95)</th>
                      <th scope="col" className="py-2 font-semibold">Pairs</th>
                    </tr>
                  </thead>
                  <tbody>
                    {run.groups.map((g, idx) => (
                      <tr key={idx} className="border-b border-border-subtle/50 font-mono">
                        <td className="py-2 pr-4 text-text-primary">
                          {g.case} / {g.edit}
                        </td>
                        <td className="py-2 pr-4 text-text-secondary">
                          {g.profile} · {g.cache} · {g.safety}
                        </td>
                        <td className="py-2 pr-4 text-text-primary">
                          {fmtMs(g.baseline_median_ms)} ({fmtMs(g.baseline_p95_ms)})
                        </td>
                        <td className="py-2 pr-4 text-text-primary">
                          {fmtMs(g.candidate_median_ms)} ({fmtMs(g.candidate_p95_ms)})
                        </td>
                        <td className="py-2 pr-4 text-text-primary">
                          {fmtRatio(g.wall_ratio_median)}
                          {g.wall_ratio_ci95
                            ? ` [${g.wall_ratio_ci95[0].toFixed(3)}, ${g.wall_ratio_ci95[1].toFixed(3)}]`
                            : ""}
                        </td>
                        <td className="py-2 text-text-secondary">{g.complete_pairs}</td>
                      </tr>
                    ))}
                  </tbody>
                </table>
              </div>
            </article>
          ))}
        </section>
      )}

      <section aria-label="Cross-language toolchain disclosures" className="mt-10">
        <h2 className="text-xl font-bold text-text-primary">Host Toolchain Disclosures</h2>
        <p className="mt-1 text-sm text-text-secondary">
          Tools absent or unsupported on the pinned host are reported explicitly and never estimated.
        </p>
        <div className="mt-4 overflow-x-auto">
          <table className="w-full border-collapse text-left text-xs sm:text-sm">
            <thead>
              <tr className="border-b border-border-subtle text-text-muted">
                <th scope="col" className="py-2 pr-4 font-semibold">Tool</th>
                <th scope="col" className="py-2 pr-4 font-semibold">Status</th>
                <th scope="col" className="py-2 font-semibold">Disclosure</th>
              </tr>
            </thead>
            <tbody>
              {PUBLIC_BENCHMARKS.tool_disclosures.map((td) => (
                <tr key={td.tool} className="border-b border-border-subtle/50">
                  <td className="py-2 pr-4 font-mono font-semibold text-text-primary">{td.tool}</td>
                  <td className="py-2 pr-4 font-mono text-text-secondary">{td.status}</td>
                  <td className="py-2 text-text-secondary">{td.notes}</td>
                </tr>
              ))}
            </tbody>
          </table>
        </div>
      </section>

      <section aria-label="Reproducible public demonstrations" className="mt-10">
        <h2 className="text-xl font-bold text-text-primary">Reproducible Public Demonstrations</h2>
        <p className="mt-1 text-sm text-text-secondary">
          Self-contained MIT-licensed fixtures checked into <code>benchmarks/public/demos/</code>{" "}
          with positive and deliberate failure cases.
        </p>
        <div className="mt-4 grid gap-4 md:grid-cols-3">
          {PUBLIC_BENCHMARKS.demos.map((demo) => (
            <article
              key={demo.id}
              className="flex flex-col rounded-xl border border-border-subtle bg-surface-muted/60 p-4"
            >
              <h3 className="text-base font-semibold text-text-primary">{demo.title}</h3>
              <p className="mt-1 text-xs text-text-muted">{demo.origin}</p>
              {demo.reload_disclosure && (
                <p className="mt-2 rounded border border-amber-500/30 bg-amber-500/10 p-2 text-xs text-text-secondary">
                  {demo.reload_disclosure}
                </p>
              )}
              <dl className="mt-3 space-y-1 font-mono text-xs text-text-secondary">
                <div>
                  <dt className="inline font-semibold text-text-primary">Path: </dt>
                  <dd className="inline">{demo.path}</dd>
                </div>
                {Object.entries(demo.commands).map(([name, cmd]) => (
                  <div key={name}>
                    <dt className="inline font-semibold text-text-primary">{name}: </dt>
                    <dd className="inline">
                      <code>{cmd}</code>
                    </dd>
                  </div>
                ))}
              </dl>
            </article>
          ))}
        </div>
      </section>
    </main>
  );
}
