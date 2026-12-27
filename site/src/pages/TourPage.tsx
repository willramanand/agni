import { useEffect, useState } from "react";
import { Link, useLocation, useNavigate, useParams } from "react-router-dom";
import { Breadcrumbs } from "../components/Breadcrumbs.tsx";
import { DocMarkdown } from "../components/DocMarkdown.tsx";
import {
  TOUR_MANIFEST,
  loadTourLesson,
  type TourLesson,
} from "../generated/tour-manifest.ts";
import { useInitialRouteData } from "../lib/initial-data.tsx";

const LAST_LESSON_KEY = "agni-tour-last-lesson";

export function TourPage() {
  const { slug } = useParams<{ slug?: string }>();
  const location = useLocation();
  const navigate = useNavigate();
  const initialData = useInitialRouteData();
  const defaultSlug = TOUR_MANIFEST[0]?.slug ?? "01-getting-started";
  const activeSlug = slug ?? "";

  const ssrLesson =
    slug && initialData?.pathname === `/tour/${slug}` && initialData.lesson
      ? initialData.lesson
      : null;

  const [lesson, setLesson] = useState<TourLesson | null>(ssrLesson);
  const [loading, setLoading] = useState(Boolean(slug && !ssrLesson));
  const [mobileNavOpen, setMobileNavOpen] = useState(false);
  const [resumeSlug, setResumeSlug] = useState<string | null>(null);

  const totalLessons = TOUR_MANIFEST.length;
  const currentIndex = activeSlug ? TOUR_MANIFEST.findIndex((l) => l.slug === activeSlug) : -1;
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

  // Redirect historic /tour#<heading> fragments only if they match Lesson 01 TOC.
  useEffect(() => {
    if (slug || !location.hash) return;
    const hashId = location.hash.slice(1);
    const firstLesson = TOUR_MANIFEST[0];
    if (firstLesson && firstLesson.toc.some((item) => item.id === hashId)) {
      navigate(`/tour/${firstLesson.slug}${location.hash}`, { replace: true });
    }
  }, [slug, location.hash, navigate]);

  // Client-only resume banner hydration (never read localStorage during render).
  useEffect(() => {
    if (slug) return;
    try {
      const saved = window.localStorage.getItem(LAST_LESSON_KEY);
      if (saved && TOUR_MANIFEST.some((l) => l.slug === saved)) {
        setResumeSlug(saved);
      }
    } catch {
      // ignore storage errors
    }
  }, [slug]);

  useEffect(() => {
    if (!slug) {
      setLesson(null);
      setLoading(false);
      setMobileNavOpen(false);
      return;
    }

    if (ssrLesson && ssrLesson.slug === slug) {
      setLesson(ssrLesson);
      setLoading(false);
      return;
    }

    let cancelled = false;
    setLoading(true);
    setMobileNavOpen(false);
    void loadTourLesson(slug).then((loaded) => {
      if (cancelled) return;
      setLesson(loaded);
      setLoading(false);
    });
    return () => {
      cancelled = true;
    };
  }, [slug, ssrLesson]);

  // Persist last visited lesson on the client.
  useEffect(() => {
    if (!lesson) return;
    try {
      window.localStorage.setItem(LAST_LESSON_KEY, lesson.slug);
    } catch {
      // ignore storage errors
    }
  }, [lesson]);

  useEffect(() => {
    if (!slug) {
      if (!location.hash) window.scrollTo({ top: 0 });
      return;
    }
    if (loading || (lesson && lesson.slug !== slug)) return;
    if (location.hash) {
      const id = location.hash.slice(1);
      const el = document.getElementById(id);
      if (el) {
        el.scrollIntoView({ behavior: "smooth", block: "start" });
        return;
      }
    }
    window.scrollTo({ top: 0 });
  }, [slug, loading, lesson, location.hash]);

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

  // Dedicated lesson guide index for /tour
  if (!slug) {
    const resumeMeta = resumeSlug ? TOUR_MANIFEST.find((l) => l.slug === resumeSlug) : null;
    return (
      <main id="main-content" className="mx-auto max-w-5xl px-4 py-10 sm:px-6 sm:py-14 space-y-10">
        <section className="space-y-5 border-b border-border-subtle pb-8">
          <div className="inline-flex items-center gap-2 rounded-full border border-agni-orange/35 bg-agni-orange/10 px-3 py-1 font-mono text-xs font-semibold text-agni-orange">
            Beginner Guide · {totalLessons} Lessons
          </div>
          <h1 className="font-display text-3xl sm:text-4xl lg:text-5xl font-bold tracking-tight text-text-primary">
            Agni Language Tour
          </h1>
          <p className="max-w-3xl text-base leading-relaxed text-text-secondary">
            An ordered, beginner-first guide that introduces Agni step by step with runnable
            programs—from Hello World and types through errors, ownership, borrowing, generics,
            and concurrency.
          </p>
          <p className="text-sm text-text-secondary">
            <strong className="text-text-primary">Prerequisites:</strong> You can read every lesson
            online. To run the programs locally,{" "}
            <Link to="/install" className="font-medium text-agni-orange hover:underline">
              install the Agni toolchain
            </Link>
            .
          </p>

          <div className="flex flex-wrap items-center gap-3 pt-1">
            <Link to={`/tour/${defaultSlug}`} className="agni-btn-chamfer px-5 py-2.5 text-sm">
              Start Lesson 01 — Getting Started
            </Link>
            <Link
              to="/examples"
              className="inline-flex items-center rounded-xl border border-border-subtle bg-surface-elevated px-4 py-2.5 text-sm font-semibold text-text-primary hover:border-agni-orange/60 transition"
            >
              Browse Examples →
            </Link>
            <Link
              to="/docs"
              className="inline-flex items-center rounded-xl border border-border-subtle bg-surface px-4 py-2.5 text-sm font-medium text-text-secondary hover:border-agni-orange/60 hover:text-text-primary transition"
            >
              Technical Manual →
            </Link>
          </div>
        </section>

        {resumeMeta ? (
          <div className="flex flex-wrap items-center justify-between gap-3 rounded-xl border border-agni-orange/40 bg-agni-orange/10 px-4 py-3 text-sm">
            <span className="text-text-primary">
              Continue where you left off:{" "}
              <strong className="font-semibold">
                Lesson {resumeMeta.num} — {resumeMeta.title}
              </strong>
            </span>
            <Link
              to={`/tour/${resumeMeta.slug}`}
              className="font-mono text-xs font-semibold text-agni-orange hover:underline"
            >
              Resume Lesson {resumeMeta.num} →
            </Link>
          </div>
        ) : null}

        <section className="space-y-4">
          <h2 className="font-display text-xl font-bold text-text-primary">All Lessons</h2>
          <ol className="space-y-3">
            {TOUR_MANIFEST.map((item) => (
              <li key={item.slug}>
                <Link
                  to={`/tour/${item.slug}`}
                  className="group flex flex-col gap-2 rounded-2xl border border-border-subtle bg-surface-elevated p-5 sm:flex-row sm:items-start sm:justify-between transition hover:-translate-y-0.5 hover:border-agni-orange/60"
                >
                  <div className="flex items-start gap-4 min-w-0">
                    <span className="shrink-0 rounded-lg border border-agni-orange/35 bg-agni-orange/10 px-2.5 py-1 font-mono text-xs font-bold text-agni-orange">
                      {item.num}
                    </span>
                    <div className="space-y-1 min-w-0">
                      <h3 className="font-display text-base sm:text-lg font-bold text-text-primary group-hover:text-agni-orange transition">
                        {item.title}
                      </h3>
                      <p className="text-xs sm:text-sm leading-relaxed text-text-secondary">
                        {item.summary}
                      </p>
                    </div>
                  </div>
                  <span className="shrink-0 font-mono text-xs text-text-muted sm:pt-1">
                    {item.readingMinutes} min
                  </span>
                </Link>
              </li>
            ))}
          </ol>
        </section>
      </main>
    );
  }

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
        <main id="main-content" className="min-w-0">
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
              <div className="mt-6 flex flex-wrap items-center justify-center gap-3">
                <Link to="/tour" className="agni-btn-chamfer px-5 py-2.5 text-sm">
                  Tour index
                </Link>
                <Link
                  to={`/tour/${defaultSlug}`}
                  className="inline-flex items-center rounded-xl border border-border-subtle bg-surface px-4 py-2.5 text-sm font-medium text-text-primary hover:border-agni-orange/60 transition"
                >
                  Start Lesson 01
                </Link>
              </div>
            </div>
          ) : (
            <>
              <Breadcrumbs
                items={[
                  { label: "Agni", to: "/" },
                  { label: "Language Tour", to: "/tour" },
                  { label: lesson.title },
                ]}
              />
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
