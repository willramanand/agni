import { useEffect, useMemo, useState } from "react";
import { Link, Navigate, useParams } from "react-router-dom";
import { Breadcrumbs } from "../components/Breadcrumbs.tsx";
import {
  CURATED_EXAMPLES,
  EXAMPLE_CATEGORIES,
  LEGACY_EXAMPLE_ALIASES,
  REPO_CURATED_EXAMPLES,
  resolveExample,
  type CuratedExample,
  type ExampleCategoryId,
  type VerificationStatus,
} from "../data/examples.ts";
import { highlightCode } from "../lib/highlight.tsx";

const GITHUB_REPO_BLOB_BASE = "https://github.com/willramanand/agni/blob/main";

const STATUS_BADGES: Record<VerificationStatus, { label: string; className: string }> = {
  verified: {
    label: "verified",
    className: "border-emerald-500/40 bg-emerald-500/10 text-emerald-700 dark:text-emerald-300",
  },
  "check-only": {
    label: "check-only",
    className: "border-amber-500/40 bg-amber-500/10 text-amber-700 dark:text-amber-300",
  },
  "local-only": {
    label: "manifest",
    className: "border-border-subtle bg-surface-muted text-text-secondary",
  },
};

function CopyButton({ text, label = "Copy" }: { text: string; label?: string }) {
  const [copied, setCopied] = useState(false);

  async function onCopy() {
    try {
      await navigator.clipboard.writeText(text);
      setCopied(true);
      window.setTimeout(() => setCopied(false), 1500);
    } catch {
      // ignore clipboard errors
    }
  }

  return (
    <button
      type="button"
      onClick={() => void onCopy()}
      className="inline-flex shrink-0 items-center rounded-md border border-neutral-600 bg-neutral-800 px-2 py-0.5 font-mono text-[11px] font-medium text-neutral-200 hover:border-agni-orange hover:text-white transition"
    >
      {copied ? "Copied" : label}
    </button>
  );
}

function ExampleCard({ example }: { example: CuratedExample }) {
  const badge = STATUS_BADGES[example.verificationStatus];
  const lang = example.filename.endsWith(".toml") ? "toml" : "agni";
  const lineCount = example.code.split("\n").length;
  const isLong = lineCount > 26;
  const [expanded, setExpanded] = useState(!isLong);

  return (
    <article
      id={example.slug}
      className="flex flex-col overflow-hidden rounded-2xl border border-border-subtle bg-surface-elevated"
    >
      <div className="flex flex-wrap items-start justify-between gap-3 border-b border-border-subtle p-4 sm:p-5">
        <div className="min-w-0 space-y-1">
          <div className="flex flex-wrap items-center gap-2">
            <h3 className="font-display text-lg font-bold text-text-primary">{example.title}</h3>
            <span
              className={`rounded-full border px-2 py-0.5 font-mono text-[10px] font-semibold ${badge.className}`}
            >
              {badge.label}
            </span>
          </div>
          <p className="text-sm text-text-secondary leading-snug">{example.goal}</p>
        </div>

        <div className="flex shrink-0 items-center gap-2 text-xs">
          <Link
            to={`/examples/${example.slug}`}
            className="rounded-lg border border-border-subtle bg-surface px-2.5 py-1 font-medium text-agni-orange hover:border-agni-orange/60 transition"
          >
            Full view →
          </Link>
        </div>
      </div>

      <div className="relative bg-neutral-900">
        <div className="flex items-center justify-between gap-2 border-b border-neutral-800 bg-neutral-800/80 px-4 py-1.5 font-mono text-[11px]">
          <span className="truncate text-agni-orange">{example.relPath ?? example.filename}</span>
          <div className="flex shrink-0 items-center gap-2">
            <span className="text-neutral-400">{lang}</span>
            <CopyButton text={example.code} />
          </div>
        </div>
        <pre
          className={`overflow-x-auto p-4 font-mono text-xs leading-relaxed text-neutral-100 ${
            !expanded ? "max-h-64 overflow-y-hidden" : ""
          }`}
        >
          <code>{highlightCode(example.code, lang)}</code>
        </pre>
        {isLong && !expanded ? (
          <div className="absolute inset-x-0 bottom-0 flex items-end justify-center bg-gradient-to-t from-neutral-900 via-neutral-900/90 to-transparent pb-3 pt-10">
            <button
              type="button"
              onClick={() => setExpanded(true)}
              className="rounded-lg border border-neutral-600 bg-neutral-800 px-3 py-1 font-mono text-xs text-neutral-100 hover:border-agni-orange hover:text-agni-orange transition"
            >
              Expand all {lineCount} lines
            </button>
          </div>
        ) : null}
      </div>

      <div className="flex flex-wrap items-center justify-between gap-2 border-t border-border-subtle bg-neutral-950/90 px-4 py-2.5 font-mono text-xs text-neutral-300">
        <div className="min-w-0 truncate">
          <span className="text-agni-orange select-none">$ </span>
          <span>{example.commands[0]}</span>
        </div>
        {isLong && expanded ? (
          <button
            type="button"
            onClick={() => setExpanded(false)}
            className="text-[11px] text-neutral-400 hover:text-neutral-200 transition"
          >
            Collapse
          </button>
        ) : null}
      </div>
    </article>
  );
}

export function ExamplesPage() {
  const { slug } = useParams();
  const canonicalAlias =
    slug && Object.prototype.hasOwnProperty.call(LEGACY_EXAMPLE_ALIASES, slug)
      ? LEGACY_EXAMPLE_ALIASES[slug]
      : undefined;
  const example = resolveExample(slug);
  const [selectedCategory, setSelectedCategory] = useState<ExampleCategoryId | "all">("all");

  useEffect(() => {
    window.scrollTo({ top: 0 });
  }, [example]);

  const categoryCounts = useMemo(() => {
    const counts = new Map<ExampleCategoryId, number>();
    for (const ex of CURATED_EXAMPLES) {
      counts.set(ex.category, (counts.get(ex.category) ?? 0) + 1);
    }
    return counts;
  }, []);

  const visibleCategories = useMemo(() => {
    if (selectedCategory === "all") return EXAMPLE_CATEGORIES;
    return EXAMPLE_CATEGORIES.filter((c) => c.id === selectedCategory);
  }, [selectedCategory]);

  if (canonicalAlias) {
    return <Navigate to={`/examples/${canonicalAlias}`} replace />;
  }

  if (slug && !example) {
    return (
      <main id="main-content" className="mx-auto max-w-4xl px-4 py-16 sm:px-6 space-y-4">
        <Breadcrumbs
          items={[
            { label: "Agni", to: "/" },
            { label: "Examples", to: "/examples" },
            { label: slug },
          ]}
        />
        <h1 className="font-display text-3xl font-bold text-text-primary">Example not found</h1>
        <p className="text-sm text-text-secondary">
          No example matches <code className="font-mono">{slug}</code>.
        </p>
        <Link to="/examples" className="agni-btn-chamfer px-4 py-2 text-sm">
          Browse all examples
        </Link>
      </main>
    );
  }

  if (example) {
    const badge = STATUS_BADGES[example.verificationStatus];
    const lang = example.filename.endsWith(".toml") ? "toml" : "agni";
    const categoryMeta = EXAMPLE_CATEGORIES.find((c) => c.id === example.category);
    const sameCategory = CURATED_EXAMPLES.filter((e) => e.category === example.category);
    const idx = sameCategory.findIndex((e) => e.slug === example.slug);
    const prevEx = idx > 0 ? sameCategory[idx - 1] : null;
    const nextEx = idx >= 0 && idx < sameCategory.length - 1 ? sameCategory[idx + 1] : null;

    return (
      <main id="main-content" className="mx-auto max-w-5xl px-4 py-10 sm:px-6 sm:py-14 space-y-8">
        <div className="space-y-4">
          <Breadcrumbs
            items={[
              { label: "Agni", to: "/" },
              { label: "Examples", to: "/examples" },
              { label: example.title },
            ]}
          />
          <div className="flex flex-wrap items-center gap-2.5">
            {categoryMeta ? (
              <span className="rounded-full border border-agni-orange/35 bg-agni-orange/10 px-2.5 py-0.5 font-mono text-xs font-semibold text-agni-orange">
                {categoryMeta.label}
              </span>
            ) : null}
            <span
              className={`rounded-full border px-2.5 py-0.5 font-mono text-xs font-semibold ${badge.className}`}
            >
              {badge.label}
            </span>
            {example.relPath ? (
              <a
                href={`${GITHUB_REPO_BLOB_BASE}/${example.relPath}`}
                target="_blank"
                rel="noreferrer"
                className="font-mono text-xs text-text-muted hover:text-agni-orange transition"
              >
                {example.relPath} ↗
              </a>
            ) : (
              <span className="font-mono text-xs text-text-muted">{example.filename}</span>
            )}
          </div>
          <h1 className="font-display text-3xl sm:text-4xl font-bold tracking-tight text-text-primary">
            {example.title}
          </h1>
          <p className="max-w-3xl text-base text-text-secondary leading-relaxed">{example.goal}</p>
        </div>

        <section className="overflow-hidden rounded-2xl border border-neutral-700 bg-neutral-900">
          <div className="flex items-center justify-between gap-2 border-b border-neutral-800 bg-neutral-800/80 px-4 py-2 text-xs font-mono">
            <span className="truncate text-agni-orange">{example.relPath ?? example.filename}</span>
            <div className="flex shrink-0 items-center gap-2">
              <span className="text-neutral-400">{lang}</span>
              <CopyButton text={example.code} />
            </div>
          </div>
          <pre className="overflow-x-auto p-4 sm:p-5 font-mono text-xs sm:text-[13px] leading-relaxed text-neutral-100">
            <code>{highlightCode(example.code, lang)}</code>
          </pre>
        </section>

        <div className="grid gap-6 md:grid-cols-2">
          <section className="rounded-2xl border border-neutral-700 bg-neutral-900 p-5 space-y-2">
            <div className="flex items-center justify-between gap-2">
              <h2 className="font-mono text-xs font-semibold uppercase tracking-wider text-agni-orange">
                Run locally
              </h2>
              <CopyButton text={example.commands.join("\n")} label="Copy cmd" />
            </div>
            <pre className="overflow-x-auto font-mono text-xs sm:text-[13px] leading-relaxed text-neutral-100">
              <code>{example.commands.map((c) => `$ ${c}`).join("\n")}</code>
            </pre>
          </section>

          <section className="rounded-2xl border border-neutral-700 bg-neutral-950 p-5 space-y-2">
            <h2 className="font-mono text-xs font-semibold uppercase tracking-wider text-emerald-400">
              Notes &amp; verification
            </h2>
            <p className="text-xs sm:text-sm leading-relaxed text-emerald-200">
              {example.expectedOutput}
            </p>
            <p className="text-xs text-neutral-400">{example.verificationNote}</p>
          </section>
        </div>

        <div className="grid gap-6 md:grid-cols-2">
          <section className="rounded-2xl border border-border-subtle bg-surface-elevated p-5 space-y-3">
            <h2 className="font-display text-base font-bold text-text-primary">Related docs</h2>
            <ul className="space-y-2 text-sm">
              {example.relatedDocs.map((doc) => (
                <li key={doc.to}>
                  <Link to={doc.to} className="text-agni-orange hover:underline">
                    {doc.label} →
                  </Link>
                </li>
              ))}
            </ul>
          </section>

          <section className="rounded-2xl border border-border-subtle bg-surface-elevated p-5 space-y-3">
            <h2 className="font-display text-base font-bold text-text-primary">
              Common diagnostics
            </h2>
            <ul className="space-y-2 text-sm">
              {example.relatedErrors.map((err) => (
                <li key={err.code}>
                  <Link
                    to={`/errors/${err.code}`}
                    className="inline-flex items-center gap-2 text-text-primary hover:text-agni-orange transition"
                  >
                    <span className="rounded bg-surface-muted px-1.5 py-0.5 font-mono text-xs font-semibold text-agni-orange">
                      {err.code}
                    </span>
                    <span className="text-xs text-text-secondary">{err.label}</span>
                  </Link>
                </li>
              ))}
            </ul>
            {example.relatedPackages.length > 0 ? (
              <div className="flex flex-wrap gap-2 border-t border-border-subtle pt-3">
                {example.relatedPackages.map((name) => (
                  <a
                    key={name}
                    href={`https://pkg.agnilang.org/packages/${name}`}
                    target="_blank"
                    rel="noreferrer"
                    className="rounded border border-border-subtle bg-surface px-2.5 py-1 font-mono text-xs text-text-primary hover:border-agni-orange transition"
                  >
                    {name} ↗
                  </a>
                ))}
              </div>
            ) : null}
          </section>
        </div>

        <div className="grid gap-4 border-t border-border-subtle pt-6 sm:grid-cols-2">
          {prevEx ? (
            <Link
              to={`/examples/${prevEx.slug}`}
              className="group rounded-xl border border-border-subtle bg-surface-elevated p-4 transition hover:border-agni-orange/60"
            >
              <div className="font-mono text-[11px] uppercase tracking-wider text-text-muted">
                ← Previous in {categoryMeta?.label ?? "category"}
              </div>
              <div className="mt-1 font-display text-sm font-semibold text-text-primary group-hover:text-agni-orange transition">
                {prevEx.title}
              </div>
            </Link>
          ) : (
            <div />
          )}
          {nextEx ? (
            <Link
              to={`/examples/${nextEx.slug}`}
              className="group rounded-xl border border-border-subtle bg-surface-elevated p-4 text-right transition hover:border-agni-orange/60"
            >
              <div className="font-mono text-[11px] uppercase tracking-wider text-text-muted">
                Next in {categoryMeta?.label ?? "category"} →
              </div>
              <div className="mt-1 font-display text-sm font-semibold text-text-primary group-hover:text-agni-orange transition">
                {nextEx.title}
              </div>
            </Link>
          ) : null}
        </div>
      </main>
    );
  }

  return (
    <main id="main-content" className="mx-auto max-w-7xl px-4 py-10 sm:px-6 sm:py-14 space-y-10">
      <section className="space-y-4">
        <div className="flex flex-wrap items-center gap-2">
          <div className="inline-flex items-center gap-2 rounded-full border border-agni-orange/35 bg-agni-orange/10 px-3 py-1 font-mono text-xs font-semibold text-agni-orange">
            {REPO_CURATED_EXAMPLES.length} Concise Feature Samples
          </div>
          <Link
            to="/tour"
            className="inline-flex items-center gap-1 rounded-full border border-border-subtle bg-surface-elevated px-3 py-1 font-mono text-xs text-text-secondary hover:border-agni-orange/60 hover:text-agni-orange transition"
          >
            New? Start the Language Tour →
          </Link>
        </div>

        <h1 className="font-display text-3xl sm:text-4xl lg:text-5xl font-bold tracking-tight text-text-primary">
          Agni <span className="agni-gradient-text">by example</span>
        </h1>
        <p className="max-w-3xl text-base text-text-secondary leading-relaxed">
          Concise, single-topic programs sourced directly from{" "}
          <code className="font-mono text-sm">examples/</code> in the Agni repository, plus starter
          package manifests for Weft, Warp, and Cord.
        </p>

        {/* Category Filter Pills */}
        <div
          className="flex flex-wrap items-center gap-2 pt-2"
          role="tablist"
          aria-label="Filter examples by category"
        >
          <button
            type="button"
            role="tab"
            aria-selected={selectedCategory === "all"}
            onClick={() => setSelectedCategory("all")}
            className={`rounded-full px-3.5 py-1.5 font-mono text-xs font-semibold transition ${
              selectedCategory === "all"
                ? "bg-agni-orange text-neutral-950"
                : "border border-border-subtle bg-surface-elevated text-text-secondary hover:border-agni-orange/60 hover:text-text-primary"
            }`}
          >
            All ({CURATED_EXAMPLES.length})
          </button>
          {EXAMPLE_CATEGORIES.map((cat) => {
            const active = selectedCategory === cat.id;
            const count = categoryCounts.get(cat.id) ?? 0;
            return (
              <button
                key={cat.id}
                type="button"
                role="tab"
                aria-selected={active}
                onClick={() => setSelectedCategory(cat.id)}
                className={`rounded-full px-3.5 py-1.5 font-mono text-xs font-semibold transition ${
                  active
                    ? "bg-agni-orange text-neutral-950"
                    : "border border-border-subtle bg-surface-elevated text-text-secondary hover:border-agni-orange/60 hover:text-text-primary"
                }`}
              >
                {cat.label} ({count})
              </button>
            );
          })}
        </div>
      </section>

      <div className="space-y-12">
        {visibleCategories.map((cat) => {
          const items = CURATED_EXAMPLES.filter((e) => e.category === cat.id);
          if (items.length === 0) return null;
          return (
            <section key={cat.id} id={`category-${cat.id}`} className="space-y-4">
              <div className="flex flex-col gap-1 border-b border-border-subtle pb-3 sm:flex-row sm:items-baseline sm:justify-between">
                <div>
                  <h2 className="font-display text-2xl font-bold text-text-primary">
                    {cat.label}
                  </h2>
                  <p className="text-sm text-text-secondary">{cat.description}</p>
                </div>
                <span className="font-mono text-xs text-text-muted">
                  {items.length} {items.length === 1 ? "sample" : "samples"}
                </span>
              </div>

              <div className="grid gap-6 lg:grid-cols-2">
                {items.map((ex) => (
                  <ExampleCard key={ex.slug} example={ex} />
                ))}
              </div>
            </section>
          );
        })}
      </div>
    </main>
  );
}
