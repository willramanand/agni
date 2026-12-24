import { useEffect, useState } from "react";
import { Link, useLocation, useParams } from "react-router-dom";
import { DocMarkdown } from "../components/DocMarkdown.tsx";
import {
  TOUR_MANIFEST,
  loadTourLesson,
  type TourLesson,
} from "../generated/tour-manifest.ts";

export function TourPage() {
  const { slug } = useParams<{ slug?: string }>();
  const location = useLocation();
  const defaultSlug = TOUR_MANIFEST[0]?.slug ?? "01-getting-started";
  const activeSlug = slug || defaultSlug;

  const [lesson, setLesson] = useState<TourLesson | null>(null);
  const [loading, setLoading] = useState(true);
  const [mobileNavOpen, setMobileNavOpen] = useState(false);

  const totalLessons = TOUR_MANIFEST.length;
  const currentIndex = TOUR_MANIFEST.findIndex((l) => l.slug === activeSlug);
  const lessonNumber = currentIndex >= 0 ? currentIndex + 1 : 0;
  const progressPct =
    currentIndex >= 0 && totalLessons > 0
      ? Math.round(((currentIndex + 1) / totalLessons) * 100)
      : 0;
  const prevLesson = currentIndex > 0 ? TOUR_MANIFEST[currentIndex - 1] : null;
  const nextLesson =
    currentIndex >= 0 && currentIndex < totalLessons - 1
      ? TOUR_MANIFEST[currentIndex + 1]
      : null;
  const isFinalLesson = currentIndex >= 0 && currentIndex === totalLessons - 1;

  useEffect(() => {
    let cancelled = false;
    setLoading(true);
    setMobileNavOpen(false);
    void loadTourLesson(activeSlug).then((loaded) => {
      if (cancelled) return;
      setLesson(loaded);
      setLoading(false);
      if (loaded) {
        document.title = `${loaded.title} — Agni Language Tour`;
      } else {
        document.title = "Lesson not found — Agni Language Tour";
      }
    });
    return () => {
      cancelled = true;
    };
  }, [activeSlug]);

  useEffect(() => {
    if (loading || (lesson && lesson.slug !== activeSlug)) return;
    if (location.hash) {
      const id = location.hash.slice(1);
      const el = document.getElementById(id);
      if (el) {
        el.scrollIntoView({ behavior: "smooth", block: "start" });
        return;
      }
    }
    window.scrollTo({ top: 0 });
  }, [loading, lesson, activeSlug, location.hash]);

  const sidebarContent = (
    <nav aria-label="Language Tour lessons" className="space-y-5">
      <div className="rounded-xl border border-border-subtle bg-surface-elevated p-3.5 space-y-2.5">
        <div className="flex items-center justify-between gap-2">
          <span className="font-mono text-[11px] font-semibold uppercase tracking-wider text-agni-orange">
            Language Tour
          </span>
          <span className="font-mono text-[11px] text-text-muted">
            {lessonNumber > 0 ? `${lessonNumber} / ${totalLessons}` : `${totalLessons} lessons`}
          </span>
        </div>
        <div className="h-1.5 w-full overflow-hidden rounded-full bg-surface-muted">
          <div
            className="h-full rounded-full bg-agni-orange transition-all duration-300"
            style={{ width: `${progressPct}%` }}
          />
        </div>
        <p className="text-[11px] leading-snug text-text-secondary">
          Beginner-first walkthrough with runnable programs at every step.
        </p>
      </div>

      <ul className="space-y-0.5">
        {TOUR_MANIFEST.map((item, idx) => {
          const isActive = item.slug === activeSlug;
          const isDone = currentIndex >= 0 && idx < currentIndex;
          return (
            <li key={item.slug}>
              <Link
                to={`/tour/${item.slug}`}
                className={`flex items-baseline gap-2.5 rounded-lg px-2.5 py-2 text-[13px] transition ${
                  isActive
                    ? "bg-agni-orange/15 font-semibold text-agni-orange"
                    : "text-text-secondary hover:bg-surface-muted hover:text-text-primary"
                }`}
              >
                <span
                  className={`shrink-0 font-mono text-[11px] ${
                    isActive
                      ? "text-agni-orange"
                      : isDone
                        ? "text-emerald-600 dark:text-emerald-400"
                        : "opacity-70"
                  }`}
                >
                  {item.num}
                </span>
                <span className="truncate">{item.title}</span>
              </Link>
            </li>
          );
        })}
      </ul>

      <div className="border-t border-border-subtle pt-3 px-2 space-y-2 text-xs">
        <Link
          to="/examples"
          className="block font-medium text-text-secondary hover:text-agni-orange transition"
        >
          Browse concise examples →
        </Link>
        <Link
          to="/docs"
          className="block font-medium text-text-secondary hover:text-agni-orange transition"
        >
          Technical Manual →
        </Link>
      </div>
    </nav>
  );

  return (
    <div className="mx-auto max-w-7xl px-4 sm:px-6">
      {/* Mobile lesson switcher */}
      <div className="flex items-center justify-between border-b border-border-subtle py-3 lg:hidden">
        <button
          type="button"
          onClick={() => setMobileNavOpen((o) => !o)}
          className="inline-flex items-center gap-2 rounded-lg border border-border-subtle bg-surface-elevated px-3 py-1.5 text-xs font-medium text-text-primary"
        >
          <span>{mobileNavOpen ? "Close lessons" : "Tour lessons"}</span>
        </button>
        {lesson ? (
          <span className="truncate pl-3 font-mono text-xs text-text-muted">
            Lesson {lessonNumber} of {totalLessons} · {lesson.readingMinutes} min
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

        {/* Main Lesson Content */}
        <main className="min-w-0">
          {loading ? (
            <div className="space-y-4 py-8">
              <div className="h-8 w-2/3 animate-pulse rounded-lg bg-surface-elevated" />
              <div className="h-4 w-full animate-pulse rounded bg-surface-elevated" />
              <div className="h-4 w-5/6 animate-pulse rounded bg-surface-elevated" />
              <div className="h-40 w-full animate-pulse rounded-xl bg-surface-elevated" />
            </div>
          ) : !lesson ? (
            <div className="rounded-2xl border border-border-subtle bg-surface-elevated p-10 text-center">
              <h1 className="font-display text-2xl font-bold text-text-primary">
                Lesson not found
              </h1>
              <p className="mt-2 text-sm text-text-secondary">
                No tour lesson matches <code>{activeSlug}</code>.
              </p>
              <Link
                to={`/tour/${defaultSlug}`}
                className="agni-btn-chamfer mt-6 px-5 py-2.5 text-sm"
              >
                Start Lesson 01
              </Link>
            </div>
          ) : (
            <>
              <div className="mb-4 flex flex-wrap items-center gap-2 text-xs font-mono text-text-muted">
                <span className="rounded-md border border-agni-orange/35 bg-agni-orange/10 px-2 py-0.5 font-semibold text-agni-orange">
                  Lesson {lessonNumber} of {totalLessons}
                </span>
                <span>·</span>
                <span>{lesson.readingMinutes} min read</span>
                <span>·</span>
                <Link to="/tour" className="hover:text-agni-orange transition">
                  Language Tour
                </Link>
              </div>

              <DocMarkdown content={lesson.content} toc={lesson.toc} basePath="/tour" />

              {/* Prev / Next Navigation */}
              <div className="mt-12 grid gap-4 border-t border-border-subtle pt-6 sm:grid-cols-2">
                {prevLesson ? (
                  <Link
                    to={`/tour/${prevLesson.slug}`}
                    className="group rounded-xl border border-border-subtle bg-surface-elevated p-4 transition hover:border-agni-orange/60"
                  >
                    <div className="font-mono text-[11px] uppercase tracking-wider text-text-muted">
                      ← Previous Lesson
                    </div>
                    <div className="mt-1 font-display text-sm font-semibold text-text-primary group-hover:text-agni-orange transition">
                      {prevLesson.num}. {prevLesson.title}
                    </div>
                  </Link>
                ) : (
                  <div />
                )}

                {nextLesson ? (
                  <Link
                    to={`/tour/${nextLesson.slug}`}
                    className="group rounded-xl border border-border-subtle bg-surface-elevated p-4 text-right transition hover:border-agni-orange/60"
                  >
                    <div className="font-mono text-[11px] uppercase tracking-wider text-text-muted">
                      Next Lesson →
                    </div>
                    <div className="mt-1 font-display text-sm font-semibold text-text-primary group-hover:text-agni-orange transition">
                      {nextLesson.num}. {nextLesson.title}
                    </div>
                  </Link>
                ) : (
                  <Link
                    to="/docs"
                    className="group rounded-xl border border-agni-orange/50 bg-agni-orange/10 p-4 text-right transition hover:border-agni-orange"
                  >
                    <div className="font-mono text-[11px] uppercase tracking-wider text-agni-orange">
                      Tour Complete →
                    </div>
                    <div className="mt-1 font-display text-sm font-semibold text-text-primary group-hover:text-agni-orange transition">
                      Open Technical Manual
                    </div>
                  </Link>
                )}
              </div>

              {/* Next-step Reference Manual Callout */}
              <div
                className={`mt-6 rounded-2xl border p-5 sm:p-6 ${
                  isFinalLesson
                    ? "border-agni-orange/50 bg-agni-orange/10"
                    : "border-border-subtle bg-surface-elevated"
                }`}
              >
                <div className="flex flex-col gap-4 sm:flex-row sm:items-center sm:justify-between">
                  <div className="space-y-1">
                    <div className="font-mono text-[11px] font-semibold uppercase tracking-wider text-agni-orange">
                      {isFinalLesson ? "Finished the Language Tour?" : "Want the full rules?"}
                    </div>
                    <h2 className="font-display text-base sm:text-lg font-bold text-text-primary">
                      Continue to the Technical Reference Manual
                    </h2>
                    <p className="text-xs sm:text-sm text-text-secondary">
                      Explore exact semantics, edge cases, targets, unsafe memory, SIMD, C interop,
                      and standard library APIs.
                    </p>
                  </div>
                  <div className="flex shrink-0 flex-wrap gap-2">
                    <Link
                      to="/docs"
                      className="agni-btn-chamfer px-4 py-2 text-xs sm:text-sm"
                    >
                      Technical Manual →
                    </Link>
                    <Link
                      to="/examples"
                      className="inline-flex items-center rounded-xl border border-border-subtle bg-surface px-4 py-2 text-xs sm:text-sm font-semibold text-text-primary hover:border-agni-orange/60 transition"
                    >
                      Examples
                    </Link>
                  </div>
                </div>
              </div>
            </>
          )}
        </main>

        {/* Right On-This-Page TOC */}
        <aside className="hidden xl:block">
          {lesson && lesson.toc.length > 0 ? (
            <div className="sticky top-24 max-h-[calc(100vh-7rem)] overflow-y-auto pl-4 border-l border-border-subtle">
              <div className="mb-2.5 font-mono text-[11px] font-semibold uppercase tracking-wider text-text-muted">
                On this page
              </div>
              <ul className="space-y-1.5 text-xs">
                {lesson.toc.map((item) => (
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
