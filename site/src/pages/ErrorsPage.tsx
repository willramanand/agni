import { useEffect, useMemo, useState } from "react";
import { Link, useParams } from "react-router-dom";
import { Breadcrumbs } from "../components/Breadcrumbs.tsx";
import { DocMarkdown } from "../components/DocMarkdown.tsx";
import { ERROR_OVERLAYS } from "../data/error-overlays.ts";
import {
  DIAGNOSTIC_ERRORS,
  ERROR_BY_CODE,
  ERROR_FAMILIES,
  type DiagnosticSeverity,
} from "../generated/errors.ts";
import { highlightCode } from "../lib/highlight.tsx";

const SEVERITY_LABELS: Record<DiagnosticSeverity, { label: string; style: string }> = {
  error: { label: "Error", style: "border-red-500/40 bg-red-500/10 text-red-400" },
  warning: { label: "Warning / Lint", style: "border-amber-500/40 bg-amber-500/10 text-amber-400" },
  panic: { label: "Runtime Panic", style: "border-orange-500/40 bg-orange-500/10 text-orange-400" },
  formatter: { label: "Formatter", style: "border-sky-500/40 bg-sky-500/10 text-sky-400" },
};

function shortSummary(text: string): string {
  const firstSentence = text.split(/(?<=\.)\s+/)[0] ?? text;
  const cleaned = firstSentence.replace(/`/g, "").trim();
  return cleaned.length > 140 ? `${cleaned.slice(0, 137)}...` : cleaned;
}

export function ErrorsPage() {
  const { code } = useParams<{ code?: string }>();
  const activeCode = code ? code.toUpperCase() : undefined;
  const focusedEntry = activeCode ? ERROR_BY_CODE[activeCode] : undefined;

  const [query, setQuery] = useState("");
  const [selectedFamily, setSelectedFamily] = useState<string>("all");
  const [selectedSeverity, setSelectedSeverity] = useState<DiagnosticSeverity | "all">("all");

  useEffect(() => {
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
      const overlay = ERROR_OVERLAYS[e.code];
      return (
        e.code.toLowerCase().includes(q) ||
        e.explanation.toLowerCase().includes(q) ||
        (overlay?.shortLabel.toLowerCase().includes(q) ?? false) ||
        e.chapters.some((c) => c.title.toLowerCase().includes(q) || c.num.includes(q))
      );
    });
  }, [query, selectedFamily, selectedSeverity]);

  // Dedicated single-diagnostic detail page (/errors/:code) — no catalog dump below.
  if (activeCode) {
    if (!focusedEntry) {
      return (
        <main id="main-content" className="mx-auto max-w-3xl px-4 py-16 sm:px-6 space-y-6">
          <Breadcrumbs
            items={[
              { label: "Agni", to: "/" },
              { label: "Diagnostics", to: "/errors" },
              { label: activeCode },
            ]}
          />
          <div className="rounded-2xl border border-border-subtle bg-surface-elevated p-8 space-y-4">
            <h1 className="font-display text-3xl font-bold tracking-tight text-text-primary">
              Diagnostic not found
            </h1>
            <p className="text-sm sm:text-base text-text-secondary">
              No diagnostic matches code <code className="font-mono text-agni-orange">{activeCode}</code>.
              Verify the code or search all {DIAGNOSTIC_ERRORS.length} documented diagnostics.
            </p>
            <div className="flex flex-wrap items-center gap-3 pt-2">
              <Link to="/errors" className="agni-btn-chamfer px-5 py-2.5 text-sm">
                Browse Diagnostics
              </Link>
              <Link
                to="/docs"
                className="inline-flex items-center rounded-xl border border-border-subtle bg-surface px-4 py-2.5 text-sm font-semibold text-text-primary hover:border-agni-orange/60 transition"
              >
                Technical Manual
              </Link>
            </div>
          </div>
        </main>
      );
    }

    const sev = SEVERITY_LABELS[focusedEntry.severity];
    const family = ERROR_FAMILIES.find((f) => f.id === focusedEntry.family);
    const overlay = ERROR_OVERLAYS[focusedEntry.code];
    const headingLabel = overlay?.shortLabel ?? sev.label;
    const relatedEntries = (overlay?.relatedCodes ?? [])
      .map((c) => ERROR_BY_CODE[c])
      .filter((e): e is NonNullable<typeof e> => Boolean(e));

    return (
      <main id="main-content" className="mx-auto max-w-4xl px-4 py-10 sm:px-6 sm:py-14 space-y-8">
        <div className="space-y-4 border-b border-border-subtle pb-6">
          <Breadcrumbs
            items={[
              { label: "Agni", to: "/" },
              { label: "Diagnostics", to: "/errors" },
              { label: focusedEntry.code },
            ]}
          />

          <div className="flex flex-wrap items-center gap-2.5">
            <span className={`rounded border px-2 py-0.5 font-mono text-[11px] font-medium ${sev.style}`}>
              {sev.label}
            </span>
            {family ? (
              <span className="font-mono text-[11px] text-text-muted">{family.label}</span>
            ) : null}
          </div>

          <h1
            id={focusedEntry.code}
            className="scroll-mt-24 font-display text-3xl sm:text-4xl font-bold tracking-tight text-text-primary"
          >
            <span className="font-mono text-agni-orange">{focusedEntry.code}</span> — {headingLabel}
          </h1>

          {overlay?.opening ? (
            <p className="max-w-3xl text-base leading-relaxed text-text-secondary">
              {overlay.opening}
            </p>
          ) : null}
        </div>

        <section className="space-y-3 rounded-2xl border border-border-subtle bg-surface-elevated p-6">
          <h2 className="font-display text-lg font-bold text-text-primary">
            Compiler explanation
          </h2>
          <div className="text-sm leading-relaxed text-text-secondary">
            <DocMarkdown content={focusedEntry.explanation} />
          </div>
        </section>

        {overlay && (overlay.failingSnippet || overlay.fixedSnippet) ? (
          <section className="space-y-4 rounded-2xl border border-border-subtle bg-surface-elevated p-6">
            <div className="flex flex-wrap items-baseline justify-between gap-2">
              <h2 className="font-display text-lg font-bold text-text-primary">
                Illustrative code fragments
              </h2>
              <span className="font-mono text-[11px] text-text-muted">
                Fragments only (not complete programs)
              </span>
            </div>
            <div className="grid gap-4 md:grid-cols-2">
              {overlay.failingSnippet ? (
                <div className="overflow-hidden rounded-xl border border-red-500/35 bg-neutral-900">
                  <div className="border-b border-red-500/25 bg-red-500/10 px-3.5 py-1.5 font-mono text-[11px] font-semibold text-red-300">
                    Rejected fragment
                  </div>
                  <pre className="overflow-x-auto p-4 font-mono text-xs leading-relaxed text-neutral-100">
                    <code>{highlightCode(overlay.failingSnippet, "agni")}</code>
                  </pre>
                </div>
              ) : null}
              {overlay.fixedSnippet ? (
                <div className="overflow-hidden rounded-xl border border-emerald-500/35 bg-neutral-900">
                  <div className="border-b border-emerald-500/25 bg-emerald-500/10 px-3.5 py-1.5 font-mono text-[11px] font-semibold text-emerald-300">
                    Corrected fragment
                  </div>
                  <pre className="overflow-x-auto p-4 font-mono text-xs leading-relaxed text-neutral-100">
                    <code>{highlightCode(overlay.fixedSnippet, "agni")}</code>
                  </pre>
                </div>
              ) : null}
            </div>
            {overlay.contextNote ? (
              <p className="text-xs leading-relaxed text-text-secondary">{overlay.contextNote}</p>
            ) : null}
          </section>
        ) : null}

        <section className="overflow-hidden rounded-2xl border border-neutral-700 bg-neutral-900">
          <div className="border-b border-neutral-800 bg-neutral-800/80 px-4 py-2 font-mono text-[11px] font-semibold uppercase tracking-wider text-agni-orange">
            Explain locally
          </div>
          <pre className="overflow-x-auto px-4 py-3 font-mono text-xs sm:text-sm text-neutral-100">
            <code>{`agni explain ${focusedEntry.code}`}</code>
          </pre>
        </section>

        <div className="grid gap-6 md:grid-cols-2">
          {focusedEntry.chapters.length > 0 ? (
            <section className="rounded-2xl border border-border-subtle bg-surface-elevated p-5 space-y-3">
              <h2 className="font-display text-base font-bold text-text-primary">
                Related manual chapters
              </h2>
              <ul className="space-y-2">
                {focusedEntry.chapters.map((ch) => (
                  <li key={ch.slug}>
                    <Link
                      to={`/docs/${ch.slug}`}
                      className="inline-flex items-center gap-2 rounded-lg border border-border-subtle bg-surface px-3 py-1.5 text-xs font-medium text-text-primary hover:border-agni-orange/60 hover:text-agni-orange transition"
                    >
                      <span className="font-mono text-[11px] text-agni-orange">Ch. {ch.num}</span>
                      <span>{ch.title}</span>
                    </Link>
                  </li>
                ))}
              </ul>
            </section>
          ) : null}

          {relatedEntries.length > 0 ? (
            <section className="rounded-2xl border border-border-subtle bg-surface-elevated p-5 space-y-3">
              <h2 className="font-display text-base font-bold text-text-primary">
                Related diagnostics
              </h2>
              <ul className="space-y-2">
                {relatedEntries.map((rel) => {
                  const relOverlay = ERROR_OVERLAYS[rel.code];
                  return (
                    <li key={rel.code}>
                      <Link
                        to={`/errors/${rel.code}`}
                        className="flex items-center gap-2.5 rounded-lg border border-border-subtle bg-surface px-3 py-1.5 text-xs hover:border-agni-orange/60 transition"
                      >
                        <span className="font-mono font-bold text-agni-orange">{rel.code}</span>
                        <span className="truncate text-text-secondary">
                          {relOverlay?.shortLabel ?? shortSummary(rel.explanation)}
                        </span>
                      </Link>
                    </li>
                  );
                })}
              </ul>
            </section>
          ) : null}
        </div>

        <div className="border-t border-border-subtle pt-6">
          <Link
            to="/errors"
            className="inline-flex items-center text-sm font-semibold text-agni-orange hover:underline"
          >
            ← Back to all {DIAGNOSTIC_ERRORS.length} diagnostics
          </Link>
        </div>
      </main>
    );
  }

  // Index view (/errors)
  return (
    <main id="main-content" className="mx-auto max-w-7xl px-4 py-8 sm:px-6">
      <div className="border-b border-border-subtle pb-6">
        <div className="inline-flex items-center gap-2 rounded-md border border-agni-orange/35 bg-agni-orange/10 px-2.5 py-0.5 font-mono text-xs font-semibold text-agni-orange">
          Diagnostic Index · {DIAGNOSTIC_ERRORS.length} Codes
        </div>
        <h1 className="mt-3 font-display text-3xl sm:text-4xl font-bold tracking-tight text-text-primary">
          Agni Error &amp; Diagnostic Encyclopedia
        </h1>
        <p className="mt-2 max-w-2xl text-sm sm:text-base text-text-secondary">
          Search errors, warnings, formatter diagnostics and runtime panics. Select any code to
          read the full compiler explanation and guidance, or run{" "}
          <code className="font-mono text-xs">agni explain E0202</code> locally. See how to{" "}
          <Link to="/docs/02-toolchain#color-and-diagnostics" className="font-medium text-agni-orange hover:underline">
            show source spans and adjust color
          </Link>
          .
        </p>

        {/* Search + Severity Filters */}
        <search
          aria-label="Filter diagnostics"
          className="mt-5 flex flex-col gap-3 sm:flex-row sm:items-center sm:justify-between"
        >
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
        </search>
      </div>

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

        {/* Compact Diagnostic Index Rows */}
        <div className="min-w-0 space-y-4">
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
            <div className="divide-y divide-border-subtle/70 rounded-xl border border-border-subtle bg-surface-elevated">
              {filtered.map((entry) => {
                const sev = SEVERITY_LABELS[entry.severity];
                const overlay = ERROR_OVERLAYS[entry.code];
                const summary = overlay?.shortLabel ?? shortSummary(entry.explanation);
                return (
                  <Link
                    key={entry.code}
                    to={`/errors/${entry.code}`}
                    className="group flex flex-col gap-1.5 px-4 py-3 sm:flex-row sm:items-center sm:gap-3 hover:bg-surface-muted/60 transition"
                  >
                    <div className="flex shrink-0 items-center gap-2">
                      <span className="w-16 font-mono text-sm font-bold text-agni-orange group-hover:underline">
                        {entry.code}
                      </span>
                      <span className={`rounded border px-1.5 py-0.5 font-mono text-[10px] font-medium ${sev.style}`}>
                        {sev.label}
                      </span>
                    </div>
                    <span className="min-w-0 flex-1 truncate text-xs sm:text-sm text-text-secondary group-hover:text-text-primary transition">
                      {summary}
                    </span>
                  </Link>
                );
              })}
            </div>
          )}
        </div>
      </div>
    </main>
  );
}
