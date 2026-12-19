import { useEffect } from "react";
import { Link } from "react-router-dom";

export function NotFoundPage({ onOpenSearch }: { onOpenSearch: () => void }) {
  useEffect(() => {
    document.title = "Page Not Found — Agni";
  }, []);

  return (
    <main className="mx-auto max-w-3xl px-4 py-20 sm:px-6 text-center space-y-6">
      <div className="inline-flex items-center gap-2 rounded-full border border-agni-orange/40 bg-agni-orange/10 px-3.5 py-1 font-mono text-xs font-semibold text-agni-orange">
        404 · Not Found
      </div>
      <h1 className="font-display text-3xl sm:text-5xl font-bold tracking-tight text-text-primary">
        We couldn&apos;t find that page.
      </h1>
      <p className="mx-auto max-w-lg text-sm sm:text-base text-text-secondary leading-relaxed">
        The link may be outdated or mistyped. Jump back to the homepage, browse the manual or
        ecosystem guides, or search documentation, stdlib symbols, error codes, and packages.
      </p>

      <div className="flex flex-wrap items-center justify-center gap-3 pt-2">
        <Link to="/" className="agni-btn-chamfer px-5 py-2.5 text-sm">
          Go Home
        </Link>
        <Link
          to="/docs"
          className="inline-flex items-center rounded-xl border border-border-subtle bg-surface-elevated px-4 py-2.5 text-sm font-semibold text-text-primary hover:border-agni-orange/60 transition"
        >
          Browse Docs
        </Link>
        <Link
          to="/ecosystem"
          className="inline-flex items-center rounded-xl border border-border-subtle bg-surface-elevated px-4 py-2.5 text-sm font-semibold text-text-primary hover:border-agni-orange/60 transition"
        >
          Ecosystem
        </Link>
        <button
          type="button"
          onClick={onOpenSearch}
          className="inline-flex items-center gap-2 rounded-xl border border-border-subtle bg-surface px-4 py-2.5 text-sm font-medium text-text-secondary hover:border-agni-orange/60 hover:text-text-primary transition"
        >
          Search (Ctrl K)
        </button>
      </div>
    </main>
  );
}
