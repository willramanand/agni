import { useEffect, useState } from "react";
import { Link, useLocation, useParams } from "react-router-dom";
import { DocMarkdown } from "../components/DocMarkdown.tsx";
import {
  DOC_GROUPS,
  DOC_MANIFEST,
  loadChapter,
  type DocChapter,
} from "../generated/manifest.ts";

export function DocsPage() {
  const { slug } = useParams<{ slug?: string }>();
  const location = useLocation();
  const activeSlug = slug || "01-tour";

  const [chapter, setChapter] = useState<DocChapter | null>(null);
  const [loading, setLoading] = useState(true);
  const [mobileNavOpen, setMobileNavOpen] = useState(false);

  const currentIndex = DOC_MANIFEST.findIndex((d) => d.slug === activeSlug);
  const prevDoc = currentIndex > 0 ? DOC_MANIFEST[currentIndex - 1] : null;
  const nextDoc =
    currentIndex >= 0 && currentIndex < DOC_MANIFEST.length - 1
      ? DOC_MANIFEST[currentIndex + 1]
      : null;

  useEffect(() => {
    let cancelled = false;
    setLoading(true);
    setMobileNavOpen(false);
    void loadChapter(activeSlug).then((loaded) => {
      if (cancelled) return;
      setChapter(loaded);
      setLoading(false);
      if (loaded) {
        document.title = `${loaded.title} — Agni Technical Manual`;
      }
    });
    return () => {
      cancelled = true;
    };
  }, [activeSlug]);

  useEffect(() => {
    if (loading || (chapter && chapter.slug !== activeSlug)) return;
    if (location.hash) {
      const id = location.hash.slice(1);
      const el = document.getElementById(id);
      if (el) {
        el.scrollIntoView({ behavior: "smooth", block: "start" });
        return;
      }
    }
    window.scrollTo({ top: 0 });
  }, [loading, chapter, activeSlug, location.hash]);

  const sidebarContent = (
    <nav aria-label="Technical Manual chapters" className="space-y-5">
      <Link
        to="/tour"
        className="block rounded-xl border border-agni-orange/35 bg-agni-orange/10 p-3 text-xs transition hover:border-agni-orange/70"
      >
        <div className="font-mono text-[10px] font-semibold uppercase tracking-wider text-agni-orange">
          New to Agni?
        </div>
        <div className="mt-1 font-medium text-text-primary leading-snug">
          Looking for a beginner guide? Start the Language Tour →
        </div>
      </Link>

      <div className="px-2">
        <div className="font-display text-sm font-bold text-text-primary">Technical Manual</div>
        <p className="mt-0.5 text-[11px] text-text-muted">
          Specification, semantics &amp; systems reference
        </p>
      </div>

      {DOC_GROUPS.map((group) => {
        const items = DOC_MANIFEST.filter((d) => d.group === group.id);
        return (
          <div key={group.id}>
            <div className="mb-2 px-2 font-mono text-[11px] font-semibold uppercase tracking-wider text-text-muted">
              {group.title}
            </div>
            <ul className="space-y-0.5">
              {items.map((doc) => {
                const isActive = doc.slug === activeSlug;
                return (
                  <li key={doc.slug}>
                    <Link
                      to={`/docs/${doc.slug}`}
                      className={`flex items-baseline gap-2 rounded-lg px-2.5 py-1.5 text-[13px] transition ${
                        isActive
                          ? "bg-agni-orange/15 font-semibold text-agni-orange"
                          : "text-text-secondary hover:bg-surface-muted hover:text-text-primary"
                      }`}
                    >
                      <span className="shrink-0 font-mono text-[11px] opacity-75">
                        {doc.num === "std" ? "STD" : doc.num}
                      </span>
                      <span className="truncate">{doc.title}</span>
                    </Link>
                  </li>
                );
              })}
            </ul>
          </div>
        );
      })}
    </nav>
  );

  return (
    <div className="mx-auto max-w-7xl px-4 sm:px-6">
      {/* Mobile chapter switcher */}
      <div className="flex items-center justify-between border-b border-border-subtle py-3 lg:hidden">
        <button
          type="button"
          onClick={() => setMobileNavOpen((o) => !o)}
          className="inline-flex items-center gap-2 rounded-lg border border-border-subtle bg-surface-elevated px-3 py-1.5 text-xs font-medium text-text-primary"
        >
          <span>{mobileNavOpen ? "Close chapters" : "Manual chapters"}</span>
        </button>
        {chapter ? (
          <span className="truncate pl-3 font-mono text-xs text-text-muted">
            {chapter.num === "std" ? "STD" : `Ch. ${chapter.num}`} · {chapter.readingMinutes} min
          </span>
        ) : null}
      </div>

      {mobileNavOpen ? (
        <div className="border-b border-border-subtle py-4 lg:hidden">{sidebarContent}</div>
      ) : null}

      <div className="grid gap-8 py-8 lg:grid-cols-[260px_minmax(0,1fr)] xl:grid-cols-[260px_minmax(0,1fr)_220px]">
        {/* Left Sidebar */}
        <aside className="hidden lg:block">
          <div className="sticky top-24 max-h-[calc(100vh-7rem)] overflow-y-auto pr-3">
            {sidebarContent}
          </div>
        </aside>

        {/* Main Chapter Content */}
        <main className="min-w-0">
          {loading ? (
            <div className="space-y-4 py-8">
              <div className="h-8 w-2/3 animate-pulse rounded-lg bg-surface-elevated" />
              <div className="h-4 w-full animate-pulse rounded bg-surface-elevated" />
              <div className="h-4 w-5/6 animate-pulse rounded bg-surface-elevated" />
              <div className="h-40 w-full animate-pulse rounded-xl bg-surface-elevated" />
            </div>
          ) : !chapter ? (
            <div className="rounded-2xl border border-border-subtle bg-surface-elevated p-10 text-center">
              <h1 className="font-display text-2xl font-bold text-text-primary">
                Chapter not found
              </h1>
              <p className="mt-2 text-sm text-text-secondary">
                No manual chapter matches <code>{activeSlug}</code>.
              </p>
              <Link to="/docs/01-tour" className="agni-btn-chamfer mt-6 px-5 py-2.5 text-sm">
                Go to Chapter 01
              </Link>
            </div>
          ) : (
            <>
              <div className="mb-4 flex flex-wrap items-center gap-2 text-xs font-mono text-text-muted">
                <span className="rounded-md border border-agni-orange/35 bg-agni-orange/10 px-2 py-0.5 font-semibold text-agni-orange">
                  {chapter.num === "std" ? "Technical Manual · Reference" : `Technical Manual · Ch. ${chapter.num}`}
                </span>
                <span>·</span>
                <span>{chapter.readingMinutes} min read</span>
                <span className="hidden sm:inline">·</span>
                <Link to="/tour" className="hidden sm:inline text-agni-orange hover:underline">
                  Beginner guide? Language Tour →
                </Link>
              </div>

              <DocMarkdown content={chapter.content} toc={chapter.toc} />

              {/* Prev / Next Navigation */}
              <div className="mt-12 grid gap-4 border-t border-border-subtle pt-6 sm:grid-cols-2">
                {prevDoc ? (
                  <Link
                    to={`/docs/${prevDoc.slug}`}
                    className="group rounded-xl border border-border-subtle bg-surface-elevated p-4 transition hover:border-agni-orange/60"
                  >
                    <div className="font-mono text-[11px] uppercase tracking-wider text-text-muted">
                      ← Previous
                    </div>
                    <div className="mt-1 font-display text-sm font-semibold text-text-primary group-hover:text-agni-orange transition">
                      {prevDoc.num === "std" ? "STD" : `${prevDoc.num}.`} {prevDoc.title}
                    </div>
                  </Link>
                ) : (
                  <div />
                )}

                {nextDoc ? (
                  <Link
                    to={`/docs/${nextDoc.slug}`}
                    className="group rounded-xl border border-border-subtle bg-surface-elevated p-4 text-right transition hover:border-agni-orange/60"
                  >
                    <div className="font-mono text-[11px] uppercase tracking-wider text-text-muted">
                      Next →
                    </div>
                    <div className="mt-1 font-display text-sm font-semibold text-text-primary group-hover:text-agni-orange transition">
                      {nextDoc.num === "std" ? "STD" : `${nextDoc.num}.`} {nextDoc.title}
                    </div>
                  </Link>
                ) : null}
              </div>
            </>
          )}
        </main>

        {/* Right On-This-Page TOC */}
        <aside className="hidden xl:block">
          {chapter && chapter.toc.length > 0 ? (
            <div className="sticky top-24 max-h-[calc(100vh-7rem)] overflow-y-auto pl-4 border-l border-border-subtle">
              <div className="mb-2.5 font-mono text-[11px] font-semibold uppercase tracking-wider text-text-muted">
                On this page
              </div>
              <ul className="space-y-1.5 text-xs">
                {chapter.toc.map((item) => (
                  <li key={item.id} className={item.level === 3 ? "pl-3" : ""}>
                    <a
                      href={`#${item.id}`}
                      className="block leading-snug text-text-secondary hover:text-agni-orange transition"
                    >
                      {item.text}
                    </a>
                  </li>
                ))}
              </ul>
            </div>
          ) : null}
        </aside>
      </div>
    </div>
  );
}
