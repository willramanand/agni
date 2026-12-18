import { useEffect, useMemo, useState } from "react";
import { Link, useParams } from "react-router-dom";
import { DocMarkdown } from "../components/DocMarkdown.tsx";
import {
  DIAGNOSTIC_ERRORS,
  ERROR_BY_CODE,
  ERROR_FAMILIES,
  type DiagnosticEntry,
  type DiagnosticSeverity,
} from "../generated/errors.ts";

const SEVERITY_LABELS: Record<DiagnosticSeverity, { label: string; style: string }> = {
  error: { label: "Error", style: "border-red-500/40 bg-red-500/10 text-red-400" },
  warning: { label: "Warning / Lint", style: "border-amber-500/40 bg-amber-500/10 text-amber-400" },
  panic: { label: "Runtime Panic", style: "border-orange-500/40 bg-orange-500/10 text-orange-400" },
  formatter: { label: "Formatter", style: "border-sky-500/40 bg-sky-500/10 text-sky-400" },
};

function ErrorCard({ entry, highlighted }: { entry: DiagnosticEntry; highlighted?: boolean }) {
  const sev = SEVERITY_LABELS[entry.severity];
  const family = ERROR_FAMILIES.find((f) => f.id === entry.family);

  return (
    <article
      id={entry.code}
      className={`scroll-mt-24 rounded-xl border p-5 transition ${
        highlighted
          ? "border-agni-orange bg-agni-orange/5 ring-1 ring-agni-orange/40"
          : "border-border-subtle bg-surface-elevated hover:border-agni-orange/50"
      }`}
    >
      <div className="flex flex-wrap items-center justify-between gap-2">
        <div className="flex flex-wrap items-center gap-2.5">
          <Link
            to={`/errors/${entry.code}`}
            className="rounded-md border border-agni-orange/40 bg-surface px-2.5 py-0.5 font-mono text-sm font-bold text-agni-orange hover:bg-agni-orange/15 transition"
          >
            {entry.code}
          </Link>
          <span className={`rounded border px-2 py-0.5 font-mono text-[11px] font-medium ${sev.style}`}>
            {sev.label}
          </span>
          {family ? (
            <span className="font-mono text-[11px] text-text-muted">{family.label}</span>
          ) : null}
        </div>
      </div>

      <div className="mt-3 text-sm text-text-secondary">
        <DocMarkdown content={entry.explanation} />
      </div>

      {entry.chapters.length > 0 ? (
        <div className="mt-3 flex flex-wrap items-center gap-2 border-t border-border-subtle/70 pt-3">
          <span className="font-mono text-[11px] text-text-muted">Manual:</span>
          {entry.chapters.map((ch) => (
            <Link
              key={ch.slug}
              to={`/docs/${ch.slug}`}
              className="inline-flex items-center gap-1.5 rounded-lg border border-border-subtle bg-surface px-2.5 py-1 text-xs font-medium text-text-primary hover:border-agni-orange/60 hover:text-agni-orange transition"
            >
              <span className="font-mono text-[11px] text-agni-orange">Ch. {ch.num}</span>
              <span>{ch.title}</span>
            </Link>
          ))}
        </div>
      ) : null}
    </article>
  );
}

export function ErrorsPage() {
  const { code } = useParams<{ code?: string }>();
  const activeCode = code ? code.toUpperCase() : undefined;
  const focusedEntry = activeCode ? ERROR_BY_CODE[activeCode] : undefined;

  const [query, setQuery] = useState("");
  const [selectedFamily, setSelectedFamily] = useState<string>("all");
  const [selectedSeverity, setSelectedSeverity] = useState<DiagnosticSeverity | "all">("all");

  useEffect(() => {
    document.title = focusedEntry
      ? `${focusedEntry.code} — Agni Diagnostic Encyclopedia`
      : "Diagnostic Encyclopedia — Agni";
  }, [focusedEntry]);

  useEffect(() => {
    if (activeCode) {
      const el = document.getElementById(activeCode);
      if (el) {
        el.scrollIntoView({ behavior: "smooth", block: "start" });
        return;
      }
    }
    window.scrollTo({ top: 0 });
  }, [activeCode]);

  const familyCounts = useMemo(() => {
    const counts = new Map<string, number>();
    for (const e of DIAGNOSTIC_ERRORS) {
      counts.set(e.family, (counts.get(e.family) ?? 0) + 1);
    }
    return counts;
  }, []);

  const filtered = useMemo(() => {
    const q = query.trim().toLowerCase();
    return DIAGNOSTIC_ERRORS.filter((e) => {
      if (selectedFamily !== "all" && e.family !== selectedFamily) return false;
      if (selectedSeverity !== "all" && e.severity !== selectedSeverity) return false;
      if (!q) return true;
      return (
        e.code.toLowerCase().includes(q) ||
        e.explanation.toLowerCase().includes(q) ||
        e.chapters.some((c) => c.title.toLowerCase().includes(q) || c.num.includes(q))
      );
    });
  }, [query, selectedFamily, selectedSeverity]);

  return (
    <div className="mx-auto max-w-7xl px-4 py-8 sm:px-6">
      <div className="border-b border-border-subtle pb-6">
        <div className="inline-flex items-center gap-2 rounded-md border border-agni-orange/35 bg-agni-orange/10 px-2.5 py-0.5 font-mono text-xs font-semibold text-agni-orange">
          Diagnostic Index · {DIAGNOSTIC_ERRORS.length} Codes
        </div>
        <h1 className="mt-3 font-display text-3xl sm:text-4xl font-bold tracking-tight text-text-primary">
          Agni Error &amp; Diagnostic Encyclopedia
        </h1>
        <p className="mt-2 max-w-2xl text-sm sm:text-base text-text-secondary">
          Search errors, warnings, formatter diagnostics and runtime panics. For the explanation
          from your installed compiler, run{" "}
          <code className="font-mono text-xs">agni explain {focusedEntry?.code ?? "E0202"}</code>.
          See how to{" "}
          <Link to="/docs/02-toolchain#color-and-diagnostics" className="font-medium text-agni-orange hover:underline">
            show source spans and adjust color
          </Link>
          .
        </p>

        {/* Search + Severity Filters */}
        <div className="mt-5 flex flex-col gap-3 sm:flex-row sm:items-center sm:justify-between">
          <input
            type="search"
            aria-label="Search diagnostics by code, keyword or chapter"
            value={query}
            onChange={(e) => setQuery(e.target.value)}
            placeholder="Search by code (E0204), keyword (borrow, unsafe), or chapter…"
            className="w-full sm:max-w-md rounded-xl border border-border-subtle bg-surface-elevated px-3.5 py-2 text-sm text-text-primary placeholder:text-text-muted focus:border-agni-orange focus:outline-none"
          />

          <div className="flex flex-wrap gap-1.5">
            {(
              [
                ["all", "All"],
                ["error", "Errors"],
                ["warning", "Warnings / Lints"],
                ["panic", "Panics"],
                ["formatter", "Formatter"],
              ] as const
            ).map(([sev, label]) => (
              <button
                key={sev}
                type="button"
                onClick={() => setSelectedSeverity(sev)}
                className={`rounded-lg border px-2.5 py-1 font-mono text-xs transition ${
                  selectedSeverity === sev
                    ? "border-agni-orange bg-agni-orange/15 font-semibold text-agni-orange"
                    : "border-border-subtle bg-surface-elevated text-text-secondary hover:text-text-primary"
                }`}
              >
                {label}
              </button>
            ))}
          </div>
        </div>
      </div>

      {/* Focused single diagnostic card when navigating to /errors/:code */}
      {activeCode ? (
        <div className="mt-6">
          {focusedEntry ? (
            <div className="space-y-3">
              <div className="flex items-center justify-between">
                <span className="font-mono text-xs uppercase tracking-wider text-agni-orange">
                  Selected Diagnostic
                </span>
                <Link to="/errors" className="text-xs font-medium text-text-secondary hover:text-agni-orange">
                  Clear selection ×
                </Link>
              </div>
              <ErrorCard entry={focusedEntry} highlighted />
            </div>
          ) : (
            <div className="rounded-xl border border-border-subtle bg-surface-elevated p-6 text-center">
              <p className="text-sm text-text-secondary">
                No diagnostic matches code <code className="font-mono text-agni-orange">{activeCode}</code>.
              </p>
              <Link to="/errors" className="mt-3 inline-block text-xs font-semibold text-agni-orange hover:underline">
                View all {DIAGNOSTIC_ERRORS.length} diagnostics →
              </Link>
            </div>
          )}
        </div>
      ) : null}

      <div className="mt-8 grid gap-8 lg:grid-cols-[270px_minmax(0,1fr)]">
        {/* Family Sidebar */}
        <aside>
          <div className="sticky top-24 space-y-1.5">
            <div className="mb-2 px-2 font-mono text-[11px] font-semibold uppercase tracking-wider text-text-muted">
              Error Families
            </div>
            <button
              type="button"
              onClick={() => setSelectedFamily("all")}
              className={`flex w-full items-center justify-between rounded-lg px-2.5 py-1.5 text-left text-xs transition ${
                selectedFamily === "all"
                  ? "bg-agni-orange/15 font-semibold text-agni-orange"
                  : "text-text-secondary hover:bg-surface-muted hover:text-text-primary"
              }`}
            >
              <span>All families</span>
              <span className="font-mono text-[11px] opacity-80">{DIAGNOSTIC_ERRORS.length}</span>
            </button>
            {ERROR_FAMILIES.map((fam) => {
              const count = familyCounts.get(fam.id) ?? 0;
              if (count === 0) return null;
              return (
                <button
                  key={fam.id}
                  type="button"
                  onClick={() => setSelectedFamily(fam.id)}
                  className={`flex w-full items-center justify-between gap-2 rounded-lg px-2.5 py-1.5 text-left text-xs transition ${
                    selectedFamily === fam.id
                      ? "bg-agni-orange/15 font-semibold text-agni-orange"
                      : "text-text-secondary hover:bg-surface-muted hover:text-text-primary"
                  }`}
                >
                  <span className="truncate">{fam.label}</span>
                  <span className="shrink-0 font-mono text-[11px] opacity-80">{count}</span>
                </button>
              );
            })}
          </div>
        </aside>

        {/* Diagnostic List */}
        <main className="min-w-0 space-y-4">
          <div className="flex items-center justify-between text-xs text-text-muted">
            <span>
              Showing <strong className="text-text-primary">{filtered.length}</strong> of{" "}
              {DIAGNOSTIC_ERRORS.length} diagnostics
            </span>
            {selectedFamily !== "all" ? (
              <button
                type="button"
                onClick={() => setSelectedFamily("all")}
                className="text-agni-orange hover:underline"
              >
                Reset family filter
              </button>
            ) : null}
          </div>

          {filtered.length === 0 ? (
            <div className="rounded-xl border border-border-subtle bg-surface-elevated p-10 text-center text-sm text-text-muted">
              No diagnostics match your filter.
            </div>
          ) : (
            <div className="space-y-3">
              {filtered.map((entry) => (
                <ErrorCard
                  key={entry.code}
                  entry={entry}
                  highlighted={entry.code === activeCode}
                />
              ))}
            </div>
          )}
        </main>
      </div>
    </div>
  );
}
