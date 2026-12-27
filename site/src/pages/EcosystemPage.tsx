import { useEffect, useState } from "react";
import { Link, useParams } from "react-router-dom";
import { Breadcrumbs } from "../components/Breadcrumbs.tsx";
import { PINNED_CATALOG } from "../data/catalog.ts";
import {
  ECOSYSTEM_GUIDES,
  ECOSYSTEM_GUIDE_BY_SLUG,
  GOAL_CARDS,
  PACKAGE_CATEGORIES,
} from "../data/ecosystem.ts";
import { highlightCode } from "../lib/highlight.tsx";

export function EcosystemPage() {
  const { slug } = useParams();
  const [selectedCategory, setSelectedCategory] = useState<string>("all");

  const guide = slug ? ECOSYSTEM_GUIDE_BY_SLUG[slug] : undefined;

  useEffect(() => {
    window.scrollTo({ top: 0 });
  }, [guide]);

  if (slug && !guide) {
    return (
      <main id="main-content" className="mx-auto max-w-4xl px-4 py-16 sm:px-6 space-y-4">
        <Breadcrumbs
          items={[
            { label: "Agni", to: "/" },
            { label: "Ecosystem", to: "/ecosystem" },
            { label: slug },
          ]}
        />
        <h1 className="font-display text-3xl font-bold text-text-primary">
          Ecosystem guide not found
        </h1>
        <p className="text-sm text-text-secondary">
          No dedicated guide exists for <code className="font-mono">{slug}</code>. You can still
          browse all official packages below or look it up directly on pkg.agnilang.org.
        </p>
        <div className="flex flex-wrap gap-3 pt-2">
          <Link to="/ecosystem" className="agni-btn-chamfer px-4 py-2 text-sm">
            Back to Ecosystem
          </Link>
          <a
            href={`https://pkg.agnilang.org/packages/${encodeURIComponent(slug)}`}
            target="_blank"
            rel="noreferrer"
            className="inline-flex items-center rounded-xl border border-border-subtle bg-surface-elevated px-4 py-2 text-sm font-medium text-text-primary hover:border-agni-orange/60 transition"
          >
            Check pkg.agnilang.org/{slug} ↗
          </a>
        </div>
      </main>
    );
  }

  if (guide) {
    return (
      <main id="main-content" className="mx-auto max-w-5xl px-4 py-10 sm:px-6 sm:py-14 space-y-10">
        <div className="space-y-4">
          <Breadcrumbs
            items={[
              { label: "Agni", to: "/" },
              { label: "Ecosystem", to: "/ecosystem" },
              { label: guide.name },
            ]}
          />
          <div className="flex flex-wrap items-center gap-2.5">
            <span className="rounded bg-agni-orange/15 px-2.5 py-0.5 font-mono text-xs font-semibold text-agni-orange">
              {guide.category}
            </span>
            <span className="rounded border border-border-subtle bg-surface-elevated px-2.5 py-0.5 font-mono text-xs text-text-secondary">
              v{guide.packageVersion} pinned fixture
            </span>
          </div>
          <h1 className="font-display text-3xl sm:text-4xl font-bold tracking-tight text-text-primary">
            {guide.name} — <span className="agni-gradient-text">{guide.tagline}</span>
          </h1>
          <p className="max-w-3xl text-base leading-relaxed text-text-secondary">
            {guide.description}
          </p>
          <div className="flex flex-wrap items-center gap-3 pt-1">
            <a
              href={guide.registryUrl}
              target="_blank"
              rel="noreferrer"
              className="agni-btn-chamfer px-5 py-2.5 text-sm"
            >
              Open {guide.name} on pkg.agnilang.org ↗
            </a>
            {guide.relatedExampleSlug ? (
              <Link
                to={`/examples/${guide.relatedExampleSlug}`}
                className="inline-flex items-center rounded-xl border border-border-subtle bg-surface-elevated px-4 py-2.5 text-sm font-semibold text-text-primary hover:border-agni-orange/60 transition"
              >
                View starter example →
              </Link>
            ) : null}
          </div>
        </div>

        {guide.externalNote ? (
          <div className="rounded-xl border border-agni-orange/40 bg-agni-orange/10 p-4 text-sm text-text-primary">
            {guide.externalNote}
          </div>
        ) : null}

        <div className="grid gap-6 md:grid-cols-2">
          <section className="rounded-2xl border border-border-subtle bg-surface-elevated p-6 space-y-3">
            <h2 className="font-display text-lg font-bold text-text-primary">When to use {guide.name}</h2>
            <ul className="list-disc space-y-2 pl-5 text-sm text-text-secondary">
              {guide.whenToUse.map((item) => (
                <li key={item}>{item}</li>
              ))}
            </ul>
          </section>

          <section className="rounded-2xl border border-border-subtle bg-surface-elevated p-6 space-y-3">
            <h2 className="font-display text-lg font-bold text-text-primary">Key capabilities</h2>
            <ul className="list-disc space-y-2 pl-5 text-sm text-text-secondary">
              {guide.keyCapabilities.map((item) => (
                <li key={item}>{item}</li>
              ))}
            </ul>
          </section>
        </div>

        {/* How Seam, Veyl, and Rhift relate */}
        {guide.slug === "seam" || guide.slug === "veyl" || guide.slug === "rhift" ? (
          <section className="rounded-2xl border border-border-subtle bg-surface-elevated p-6 space-y-4">
            <h2 className="font-display text-lg font-bold text-text-primary">
              How Seam, Veyl, and Rhift fit together
            </h2>
            <div className="grid gap-4 sm:grid-cols-3 text-sm">
              <Link
                to="/ecosystem/seam"
                className={`rounded-xl border p-4 transition ${
                  guide.slug === "seam"
                    ? "border-agni-orange bg-agni-orange/10"
                    : "border-border-subtle bg-surface hover:border-agni-orange/60"
                }`}
              >
                <div className="font-display font-bold text-text-primary">Seam</div>
                <p className="mt-1 text-xs text-text-secondary">
                  Window creation, OS event loop, input handling, and native surface handles.
                </p>
              </Link>
              <Link
                to="/ecosystem/rhift"
                className={`rounded-xl border p-4 transition ${
                  guide.slug === "rhift"
                    ? "border-agni-orange bg-agni-orange/10"
                    : "border-border-subtle bg-surface hover:border-agni-orange/60"
                }`}
              >
                <div className="font-display font-bold text-text-primary">Rhift</div>
                <p className="mt-1 text-xs text-text-secondary">
                  Direct 2D/3D GPU rendering, shaders, pipelines, and frame presentation.
                </p>
              </Link>
              <Link
                to="/ecosystem/veyl"
                className={`rounded-xl border p-4 transition ${
                  guide.slug === "veyl"
                    ? "border-agni-orange bg-agni-orange/10"
                    : "border-border-subtle bg-surface hover:border-agni-orange/60"
                }`}
              >
                <div className="font-display font-bold text-text-primary">Veyl (external)</div>
                <p className="mt-1 text-xs text-text-secondary">
                  Optional typed UIX interface package requiring a separately installed native SDK.
                </p>
              </Link>
            </div>
          </section>
        ) : null}

        <section className="overflow-hidden rounded-2xl border border-neutral-700 bg-neutral-900">
          <div className="flex items-center justify-between border-b border-neutral-800 bg-neutral-800/80 px-4 py-2 text-xs font-mono">
            <span className="text-agni-orange">{guide.snippet.filename}</span>
            <span className="text-neutral-400">manifest example</span>
          </div>
          <pre className="overflow-x-auto p-4 font-mono text-xs sm:text-[13px] leading-relaxed text-neutral-100">
            <code>{highlightCode(guide.snippet.code, "toml")}</code>
          </pre>
          <div className="border-t border-neutral-800 bg-neutral-950/90 px-4 py-2.5 text-xs text-neutral-400">
            {guide.snippet.note}
          </div>
        </section>

        <div className="grid gap-6 md:grid-cols-2">
          <section className="rounded-2xl border border-border-subtle bg-surface-elevated p-6 space-y-3">
            <h2 className="font-display text-lg font-bold text-text-primary">Related packages</h2>
            <div className="flex flex-wrap gap-2">
              {guide.relatedPackages.map((name) => {
                const hasGuide = Boolean(ECOSYSTEM_GUIDE_BY_SLUG[name]);
                return hasGuide ? (
                  <Link
                    key={name}
                    to={`/ecosystem/${name}`}
                    className="rounded-lg border border-border-subtle bg-surface px-3 py-1.5 font-mono text-xs text-text-primary hover:border-agni-orange transition"
                  >
                    {name} →
                  </Link>
                ) : (
                  <a
                    key={name}
                    href={`https://pkg.agnilang.org/packages/${name}`}
                    target="_blank"
                    rel="noreferrer"
                    className="rounded-lg border border-border-subtle bg-surface px-3 py-1.5 font-mono text-xs text-text-primary hover:border-agni-orange transition"
                  >
                    {name} ↗
                  </a>
                );
              })}
            </div>
          </section>

          <section className="rounded-2xl border border-border-subtle bg-surface-elevated p-6 space-y-3">
            <h2 className="font-display text-lg font-bold text-text-primary">Related manual chapters</h2>
            <ul className="space-y-2 text-sm">
              {guide.relatedDocs.map((doc) => (
                <li key={doc.to}>
                  <Link to={doc.to} className="text-agni-orange hover:underline">
                    {doc.label} →
                  </Link>
                </li>
              ))}
            </ul>
          </section>
        </div>
      </main>
    );
  }

  const filteredPackages =
    selectedCategory === "all"
      ? PINNED_CATALOG.packages
      : PINNED_CATALOG.packages.filter((p) => p.category === selectedCategory);

  return (
    <main id="main-content" className="mx-auto max-w-7xl px-4 py-10 sm:px-6 sm:py-14 space-y-12">
      <section className="space-y-4">
        <div className="inline-flex items-center gap-2 rounded-full border border-agni-orange/35 bg-agni-orange/10 px-3 py-1 font-mono text-xs font-semibold text-agni-orange">
          Agni Ecosystem · {PINNED_CATALOG.packages.length} Official Packages
        </div>
        <h1 className="font-display text-3xl sm:text-4xl lg:text-5xl font-bold tracking-tight text-text-primary">
          Build with the <span className="agni-gradient-text">official ecosystem</span>
        </h1>
        <p className="max-w-3xl text-base text-text-secondary leading-relaxed">
          Explore goal-based guides and the official package directory mirrored from{" "}
          <a
            href="https://pkg.agnilang.org"
            target="_blank"
            rel="noreferrer"
            className="font-medium text-agni-orange hover:underline"
          >
            pkg.agnilang.org
          </a>
          . Package versions and APIs live authoritatively on the registry.
        </p>
      </section>

      {/* Goal-based cards */}
      <section aria-label="Choose by goal" className="space-y-5">
        <h2 className="font-display text-2xl font-bold text-text-primary">Choose by goal</h2>
        <div className="grid gap-4 sm:grid-cols-2 lg:grid-cols-3 xl:grid-cols-4">
          {GOAL_CARDS.map((card) => (
            <div
              key={card.id}
              className="flex flex-col justify-between rounded-2xl border border-border-subtle bg-surface-elevated p-5 transition hover:border-agni-orange/60"
            >
              <div>
                <h3 className="font-display text-base font-bold text-text-primary">{card.title}</h3>
                <p className="mt-1.5 text-xs leading-relaxed text-text-secondary">{card.summary}</p>
                <div className="mt-3 flex flex-wrap gap-1.5">
                  {card.primaryPackages.map((pkg) => (
                    <span
                      key={pkg}
                      className="rounded bg-surface-muted px-1.5 py-0.5 font-mono text-[11px] text-text-primary"
                    >
                      {pkg}
                    </span>
                  ))}
                </div>
              </div>
              <div className="mt-4 flex flex-wrap items-center justify-between gap-2 border-t border-border-subtle pt-3 text-xs">
                {card.guideSlug ? (
                  <Link
                    to={`/ecosystem/${card.guideSlug}`}
                    className="font-semibold text-agni-orange hover:underline"
                  >
                    Open guide →
                  </Link>
                ) : (
                  <button
                    type="button"
                    onClick={() => setSelectedCategory(card.category)}
                    className="font-semibold text-agni-orange hover:underline"
                  >
                    Filter packages ↓
                  </button>
                )}
                <Link to={card.docPath} className="text-text-muted hover:text-text-primary">
                  Manual
                </Link>
              </div>
            </div>
          ))}
        </div>
      </section>

      {/* Desktop UI & Graphics architecture relationship */}
      <section className="rounded-2xl border border-border-subtle bg-surface-elevated p-6 space-y-4">
        <div className="flex flex-col gap-2 sm:flex-row sm:items-center sm:justify-between">
          <h2 className="font-display text-xl font-bold text-text-primary">
            How Seam, Veyl, and Rhift relate
          </h2>
          <Link
            to="/docs/02-toolchain#optional-veyl-uix-projects"
            className="text-xs font-semibold text-agni-orange hover:underline"
          >
            Veyl UIX SDK setup →
          </Link>
        </div>
        <div className="grid gap-4 md:grid-cols-3 text-sm">
          <div className="rounded-xl border border-border-subtle bg-surface p-4 space-y-1.5">
            <div className="font-display font-bold text-text-primary">Seam — Windowing Shell</div>
            <p className="text-xs leading-relaxed text-text-secondary">
              Creates native OS windows, drives the event loop, dispatches input, and provides the
              surface handle.
            </p>
            <Link to="/ecosystem/seam" className="inline-block pt-1 text-xs font-semibold text-agni-orange hover:underline">
              Seam guide →
            </Link>
          </div>
          <div className="rounded-xl border border-border-subtle bg-surface p-4 space-y-1.5">
            <div className="font-display font-bold text-text-primary">Rhift — Direct Rendering</div>
            <p className="text-xs leading-relaxed text-text-secondary">
              Direct 2D/3D GPU rendering, shaders, and pipelines when you want full frame control
              inside a Seam window.
            </p>
            <Link to="/ecosystem/rhift" className="inline-block pt-1 text-xs font-semibold text-agni-orange hover:underline">
              Rhift guide →
            </Link>
          </div>
          <div className="rounded-xl border border-border-subtle bg-surface p-4 space-y-1.5">
            <div className="font-display font-bold text-text-primary">Veyl — External UIX Package</div>
            <p className="text-xs leading-relaxed text-text-secondary">
              External package distributed via pkg.agnilang.org for typed UIX interfaces. Requires
              a separately installed matched native SDK.
            </p>
            <Link to="/ecosystem/veyl" className="inline-block pt-1 text-xs font-semibold text-agni-orange hover:underline">
              Veyl guide →
            </Link>
          </div>
        </div>
      </section>

      {/* Featured guides quick links */}
      <section className="space-y-4">
        <h2 className="font-display text-2xl font-bold text-text-primary">Framework guides</h2>
        <div className="flex flex-wrap gap-2.5">
          {ECOSYSTEM_GUIDES.map((g) => (
            <Link
              key={g.slug}
              to={`/ecosystem/${g.slug}`}
              className="rounded-xl border border-border-subtle bg-surface-elevated px-4 py-2 text-sm font-semibold text-text-primary hover:border-agni-orange/60 hover:text-agni-orange transition"
            >
              {g.name} <span className="font-normal text-text-muted">· {g.tagline}</span>
            </Link>
          ))}
        </div>
      </section>

      {/* Full Official Package Directory */}
      <section id="directory" className="space-y-5">
        <div className="flex flex-col gap-3 sm:flex-row sm:items-end sm:justify-between">
          <div>
            <h2 className="font-display text-2xl font-bold text-text-primary">
              Official package directory
            </h2>
            <p className="text-xs text-text-muted">
              Showing {filteredPackages.length} of {PINNED_CATALOG.packages.length} official packages
              (pinned catalog fixture; check pkg.agnilang.org for latest releases).
            </p>
          </div>
          <a
            href="https://pkg.agnilang.org/packages"
            target="_blank"
            rel="noreferrer"
            className="text-xs font-semibold text-agni-orange hover:underline"
          >
            Browse live registry ↗
          </a>
        </div>

        <div className="flex flex-wrap gap-1.5">
          {PACKAGE_CATEGORIES.map((cat) => {
            const active = selectedCategory === cat.id;
            return (
              <button
                key={cat.id}
                type="button"
                aria-pressed={active}
                onClick={() => setSelectedCategory(cat.id)}
                className={`rounded-lg px-3 py-1.5 font-mono text-xs transition ${
                  active
                    ? "bg-agni-orange/15 font-semibold text-agni-orange ring-1 ring-agni-orange/40"
                    : "border border-border-subtle bg-surface-elevated text-text-secondary hover:text-text-primary"
                }`}
              >
                {cat.label}
              </button>
            );
          })}
        </div>

        <div className="grid gap-4 sm:grid-cols-2 lg:grid-cols-3">
          {filteredPackages.map((pkg) => {
            const hasGuide = Boolean(ECOSYSTEM_GUIDE_BY_SLUG[pkg.name]);
            return (
              <article
                key={pkg.name}
                className="flex flex-col justify-between rounded-2xl border border-border-subtle bg-surface-elevated p-5"
              >
                <div>
                  <div className="flex items-center justify-between gap-2">
                    <h3 className="font-mono text-base font-bold text-text-primary">{pkg.name}</h3>
                    <span className="rounded bg-surface-muted px-2 py-0.5 font-mono text-[10px] text-text-secondary">
                      {pkg.category}
                    </span>
                  </div>
                  <p className="mt-2 text-xs leading-relaxed text-text-secondary">
                    {pkg.description}
                  </p>
                </div>
                <div className="mt-4 flex items-center justify-between gap-2 border-t border-border-subtle pt-3 text-xs">
                  <div className="flex items-center gap-3">
                    <a
                      href={pkg.url}
                      target="_blank"
                      rel="noreferrer"
                      className="font-semibold text-agni-orange hover:underline"
                    >
                      Registry ↗
                    </a>
                    {hasGuide ? (
                      <Link
                        to={`/ecosystem/${pkg.name}`}
                        className="font-medium text-text-secondary hover:text-text-primary"
                      >
                        Guide →
                      </Link>
                    ) : null}
                  </div>
                  <span className="font-mono text-[11px] text-text-muted">v{pkg.version}</span>
                </div>
              </article>
            );
          })}
        </div>
      </section>
    </main>
  );
}
