import { useEffect } from "react";
import { Link, useParams } from "react-router-dom";
import {
  CURATED_EXAMPLES,
  EXAMPLE_BY_SLUG,
  type VerificationStatus,
} from "../data/examples.ts";
import { highlightCode } from "../lib/highlight.tsx";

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
    label: "local-only",
    className: "border-border-subtle bg-surface-muted text-text-secondary",
  },
};

export function ExamplesPage() {
  const { slug } = useParams();
  const example = slug ? EXAMPLE_BY_SLUG[slug] : undefined;

  useEffect(() => {
    document.title = example
      ? `${example.title} — Agni Examples`
      : "Examples — Agni";
    window.scrollTo({ top: 0 });
  }, [example]);

  if (slug && !example) {
    return (
      <main className="mx-auto max-w-4xl px-4 py-16 sm:px-6 space-y-4">
        <h1 className="font-display text-3xl font-bold text-text-primary">Example not found</h1>
        <p className="text-sm text-text-secondary">
          No curated example matches <code className="font-mono">{slug}</code>.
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

    return (
      <main className="mx-auto max-w-5xl px-4 py-10 sm:px-6 sm:py-14 space-y-8">
        <div className="space-y-4">
          <Link
            to="/examples"
            className="inline-flex items-center text-xs font-mono text-text-muted hover:text-agni-orange transition"
          >
            ← Back to Examples
          </Link>
          <div className="flex flex-wrap items-center gap-2.5">
            <span
              className={`rounded-full border px-2.5 py-0.5 font-mono text-xs font-semibold ${badge.className}`}
            >
              {badge.label}
            </span>
            <span className="font-mono text-xs text-text-muted">{example.filename}</span>
          </div>
          <h1 className="font-display text-3xl sm:text-4xl font-bold tracking-tight text-text-primary">
            {example.title}
          </h1>
          <p className="max-w-3xl text-base text-text-secondary leading-relaxed">{example.goal}</p>
        </div>

        <section className="rounded-2xl border border-border-subtle bg-surface-elevated p-5 space-y-2.5">
          <h2 className="font-display text-sm font-bold uppercase tracking-wider text-agni-orange">
            Prerequisites
          </h2>
          <ul className="list-disc space-y-1 pl-5 text-sm text-text-secondary">
            {example.prerequisites.map((p) => (
              <li key={p}>{p}</li>
            ))}
          </ul>
          <p className="pt-1 text-xs text-text-muted">{example.verificationNote}</p>
        </section>

        <section className="overflow-hidden rounded-2xl border border-neutral-700 bg-neutral-900">
          <div className="flex items-center justify-between border-b border-neutral-800 bg-neutral-800/80 px-4 py-2 text-xs font-mono">
            <span className="text-agni-orange">{example.filename}</span>
            <span className="text-neutral-400">{lang}</span>
          </div>
          <pre className="overflow-x-auto p-4 sm:p-5 font-mono text-xs sm:text-[13px] leading-relaxed text-neutral-100">
            <code>{highlightCode(example.code, lang)}</code>
          </pre>
        </section>

        <div className="grid gap-6 md:grid-cols-2">
          <section className="rounded-2xl border border-neutral-700 bg-neutral-900 p-5 space-y-2">
            <h2 className="font-mono text-xs font-semibold uppercase tracking-wider text-agni-orange">
              Commands
            </h2>
            <pre className="overflow-x-auto font-mono text-xs sm:text-[13px] leading-relaxed text-neutral-100">
              <code>{example.commands.map((c) => `$ ${c}`).join("\n")}</code>
            </pre>
          </section>

          <section className="rounded-2xl border border-neutral-700 bg-neutral-950 p-5 space-y-2">
            <h2 className="font-mono text-xs font-semibold uppercase tracking-wider text-emerald-400">
              Expected output
            </h2>
            <pre className="overflow-x-auto whitespace-pre-wrap font-mono text-xs sm:text-[13px] leading-relaxed text-emerald-200">
              <code>{example.expectedOutput}</code>
            </pre>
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
      </main>
    );
  }

  return (
    <main className="mx-auto max-w-7xl px-4 py-10 sm:px-6 sm:py-14 space-y-10">
      <section className="space-y-4">
        <div className="inline-flex items-center gap-2 rounded-full border border-agni-orange/35 bg-agni-orange/10 px-3 py-1 font-mono text-xs font-semibold text-agni-orange">
          Curated Examples
        </div>
        <h1 className="font-display text-3xl sm:text-4xl lg:text-5xl font-bold tracking-tight text-text-primary">
          Learn by <span className="agni-gradient-text">running real Agni code</span>
        </h1>
        <p className="max-w-3xl text-base text-text-secondary leading-relaxed">
          Every example lists its exact prerequisites, commands, expected output, and verification
          status — distinguishing checked programs from illustrative package manifests.
        </p>
        <div className="flex flex-wrap items-center gap-2 text-xs">
          {(["verified", "check-only", "local-only"] as VerificationStatus[]).map((status) => (
            <span
              key={status}
              className={`rounded-full border px-2.5 py-0.5 font-mono font-semibold ${STATUS_BADGES[status].className}`}
            >
              {STATUS_BADGES[status].label}
            </span>
          ))}
        </div>
      </section>

      <div className="grid gap-5 md:grid-cols-2 lg:grid-cols-3">
        {CURATED_EXAMPLES.map((ex) => {
          const badge = STATUS_BADGES[ex.verificationStatus];
          return (
            <article
              key={ex.slug}
              className="flex flex-col justify-between rounded-2xl border border-border-subtle bg-surface-elevated p-5 transition hover:-translate-y-0.5 hover:border-agni-orange/60"
            >
              <div>
                <div className="flex items-center justify-between gap-2">
                  <span
                    className={`rounded-full border px-2 py-0.5 font-mono text-[10px] font-semibold ${badge.className}`}
                  >
                    {badge.label}
                  </span>
                  <span className="font-mono text-[11px] text-text-muted">{ex.filename}</span>
                </div>
                <h2 className="mt-3 font-display text-lg font-bold text-text-primary">
                  {ex.title}
                </h2>
                <p className="mt-1.5 text-sm leading-relaxed text-text-secondary">{ex.goal}</p>
              </div>
              <div className="mt-5 flex items-center justify-between border-t border-border-subtle pt-3 text-xs">
                <Link
                  to={`/examples/${ex.slug}`}
                  className="font-semibold text-agni-orange hover:underline"
                >
                  Open example →
                </Link>
                <span className="font-mono text-text-muted">{ex.commands[0]}</span>
              </div>
            </article>
          );
        })}
      </div>
    </main>
  );
}
