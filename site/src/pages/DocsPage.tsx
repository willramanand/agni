import { useEffect, useState } from "react";
import { Link, useLocation, useNavigate, useParams } from "react-router-dom";
import { Breadcrumbs } from "../components/Breadcrumbs.tsx";
import { DocMarkdown } from "../components/DocMarkdown.tsx";
import {
  DOC_GROUPS,
  DOC_MANIFEST,
  loadChapter,
  type DocChapter,
} from "../generated/manifest.ts";
import { useInitialRouteData } from "../lib/initial-data.tsx";

const SPEC_URL = "https://github.com/willramanand/agni/blob/main/docs/Agni_Language_Spec.md";

export function DocsPage() {
  const { slug } = useParams<{ slug?: string }>();
  const location = useLocation();
  const navigate = useNavigate();
  const initialData = useInitialRouteData();

  const ssrChapter =
    slug && initialData?.pathname === `/docs/${slug}` && initialData.chapter
      ? initialData.chapter
      : null;

  const [chapter, setChapter] = useState<DocChapter | null>(ssrChapter);
  const [loading, setLoading] = useState(Boolean(slug && !ssrChapter));
  const [loadError, setLoadError] = useState(false);
  const [reloadToken, setReloadToken] = useState(0);
  const [mobileNavOpen, setMobileNavOpen] = useState(false);

  const activeSlug = slug ?? "";
  const currentIndex = activeSlug ? DOC_MANIFEST.findIndex((d) => d.slug === activeSlug) : -1;
  const prevDoc = currentIndex > 0 ? DOC_MANIFEST[currentIndex - 1] : null;
  const nextDoc =
    currentIndex >= 0 && currentIndex < DOC_MANIFEST.length - 1
      ? DOC_MANIFEST[currentIndex + 1]
      : null;

  // Redirect historic /docs#<heading> fragments only if they match Chapter 01 TOC.
  useEffect(() => {
    if (slug || !location.hash) return;
    const hashId = location.hash.slice(1);
    const firstDoc = DOC_MANIFEST[0];
    if (firstDoc && firstDoc.toc.some((item) => item.id === hashId)) {
      navigate(`/docs/${firstDoc.slug}${location.hash}`, { replace: true });
    }
  }, [slug, location.hash, navigate]);

  useEffect(() => {
    if (!slug) {
      setChapter(null);
      setLoading(false);
      setLoadError(false);
      setMobileNavOpen(false);
      return;
    }

    if (ssrChapter && ssrChapter.slug === slug && reloadToken === 0) {
      setChapter(ssrChapter);
      setLoading(false);
      setLoadError(false);
      return;
    }

    let cancelled = false;
    setLoading(true);
    setLoadError(false);
    setMobileNavOpen(false);
    loadChapter(slug)
      .then((loaded) => {
        if (cancelled) return;
        setChapter(loaded);
        setLoading(false);
      })
      .catch(() => {
        if (cancelled) return;
        setChapter(null);
        setLoadError(true);
        setLoading(false);
      });
    return () => {
      cancelled = true;
    };
  }, [slug, ssrChapter, reloadToken]);

  useEffect(() => {
    if (!slug) {
      if (!location.hash) window.scrollTo({ top: 0 });
      return;
    }
    if (loading || (chapter && chapter.slug !== slug)) return;
    if (location.hash) {
      const id = location.hash.slice(1);
      const el = document.getElementById(id);
      if (el) {
        el.scrollIntoView({ behavior: "smooth", block: "start" });
        return;
      }
    }
    window.scrollTo({ top: 0 });
  }, [slug, loading, chapter, location.hash]);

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
        <Link
          to="/docs"
          className={`font-display text-sm font-bold transition ${
            !slug ? "text-agni-orange" : "text-text-primary hover:text-agni-orange"
          }`}
        >
          Technical Manual
        </Link>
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

  // Dedicated index view for /docs
  if (!slug) {
    return (
      <main id="main-content" className="mx-auto max-w-7xl px-4 py-10 sm:px-6 sm:py-14 space-y-12">
        <section className="space-y-5 border-b border-border-subtle pb-10">
          <div className="inline-flex items-center gap-2 rounded-full border border-agni-orange/35 bg-agni-orange/10 px-3 py-1 font-mono text-xs font-semibold text-agni-orange">
            Technical Manual · {DOC_MANIFEST.length} Chapters
          </div>
          <h1 className="font-display text-3xl sm:text-4xl lg:text-5xl font-bold tracking-tight text-text-primary">
            Agni Technical Manual
          </h1>
          <p className="max-w-3xl text-base leading-relaxed text-text-secondary">
            Task-oriented reference covering language semantics, ownership, borrowing, error
            handling, toolchain flags, targets, unsafe memory, SIMD, and C interop. The normative
            authority is{" "}
            <a
              href={SPEC_URL}
              target="_blank"
              rel="noreferrer"
              className="font-medium text-agni-orange hover:underline"
            >
              docs/Agni_Language_Spec.md ↗
            </a>
            . New to Agni? Start with the{" "}
            <Link to="/tour" className="font-medium text-agni-orange hover:underline">
              Language Tour
            </Link>
            .
          </p>
          <div className="flex flex-wrap items-center gap-3 pt-1">
            <Link to="/docs/01-tour" className="agni-btn-chamfer px-5 py-2.5 text-sm">
              Read Chapter 01 — Overview &amp; Architecture
            </Link>
            <Link
              to="/std"
              className="inline-flex items-center rounded-xl border border-border-subtle bg-surface-elevated px-4 py-2.5 text-sm font-semibold text-text-primary hover:border-agni-orange/60 transition"
            >
              Standard Library Reference →
            </Link>
            <Link
              to="/errors"
              className="inline-flex items-center rounded-xl border border-border-subtle bg-surface px-4 py-2.5 text-sm font-medium text-text-secondary hover:border-agni-orange/60 hover:text-text-primary transition"
            >
              Diagnostics Encyclopedia →
            </Link>
          </div>
        </section>

        <div className="space-y-10">
          {DOC_GROUPS.map((group) => {
            const items = DOC_MANIFEST.filter((d) => d.group === group.id);
            return (
              <section key={group.id} className="space-y-4">
                <h2 className="font-display text-xl font-bold text-text-primary border-b border-border-subtle pb-2">
                  {group.title}
                </h2>
                <div className="grid gap-4 md:grid-cols-2 lg:grid-cols-3">
                  {items.map((doc) => (
                    <Link
                      key={doc.slug}
                      to={`/docs/${doc.slug}`}
                      className="group flex flex-col justify-between rounded-2xl border border-border-subtle bg-surface-elevated p-5 transition hover:-translate-y-0.5 hover:border-agni-orange/60"
                    >
                      <div className="space-y-2">
                        <div className="flex items-center justify-between gap-2 font-mono text-xs text-text-muted">
                          <span className="font-semibold text-agni-orange">
                            {doc.num === "std" ? "STD" : `Ch. ${doc.num}`}
                          </span>
                          <span>{doc.readingMinutes} min read</span>
                        </div>
                        <h3 className="font-display text-base font-bold text-text-primary group-hover:text-agni-orange transition">
                          {doc.title}
                        </h3>
                        <p className="text-xs leading-relaxed text-text-secondary line-clamp-3">
                          {doc.summary}
                        </p>
                      </div>
                    </Link>
                  ))}
                </div>
              </section>
            );
          })}
        </div>
      </main>
    );
  }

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
        <main id="main-content" className="min-w-0">
          {loading ? (
            <div className="space-y-4 py-8">
              <div className="h-8 w-2/3 animate-pulse rounded-lg bg-surface-elevated" />
              <div className="h-4 w-full animate-pulse rounded bg-surface-elevated" />
              <div className="h-4 w-5/6 animate-pulse rounded bg-surface-elevated" />
              <div className="h-40 w-full animate-pulse rounded-xl bg-surface-elevated" />
            </div>
          ) : loadError ? (
            <div className="rounded-2xl border border-border-subtle bg-surface-elevated p-10 text-center space-y-4">
              <h1 className="font-display text-2xl font-bold text-text-primary">
                Failed to load chapter
              </h1>
              <p className="text-sm text-text-secondary">
                Could not load manual chapter <code>{activeSlug}</code>. Check your connection and try again.
              </p>
              <div className="flex flex-wrap items-center justify-center gap-3">
                <button
                  type="button"
                  onClick={() => setReloadToken((n) => n + 1)}
                  className="agni-btn-chamfer px-5 py-2.5 text-sm"
                >
                  Retry
                </button>
                <a
                  href={`/docs/${activeSlug}`}
                  className="inline-flex items-center rounded-xl border border-border-subtle bg-surface px-4 py-2.5 text-sm font-medium text-text-primary hover:border-agni-orange/60 transition"
                >
                  Open full page
                </a>
              </div>
            </div>
          ) : !chapter ? (
            <div className="rounded-2xl border border-border-subtle bg-surface-elevated p-10 text-center">
              <h1 className="font-display text-2xl font-bold text-text-primary">
                Chapter not found
              </h1>
              <p className="mt-2 text-sm text-text-secondary">
                No manual chapter matches <code>{activeSlug}</code>.
              </p>
              <div className="mt-6 flex flex-wrap items-center justify-center gap-3">
                <Link to="/docs" className="agni-btn-chamfer px-5 py-2.5 text-sm">
                  Manual index
                </Link>
                <Link
                  to="/docs/01-tour"
                  className="inline-flex items-center rounded-xl border border-border-subtle bg-surface px-4 py-2.5 text-sm font-medium text-text-primary hover:border-agni-orange/60 transition"
                >
                  Go to Chapter 01
                </Link>
              </div>
            </div>
          ) : (
            <>
              <Breadcrumbs
                items={[
                  { label: "Agni", to: "/" },
                  { label: "Technical Manual", to: "/docs" },
                  { label: chapter.title },
                ]}
              />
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
