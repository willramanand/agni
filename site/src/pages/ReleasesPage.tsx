import { useEffect } from "react";
import { Link, useNavigate, useParams } from "react-router-dom";
import { Breadcrumbs } from "../components/Breadcrumbs.tsx";
import {
  CURRENT_RELEASE_VERSION,
  RELEASES,
  getReleaseEntry,
} from "../data/releases.ts";
import { getReleaseSnapshot } from "../generated/release-snapshots.ts";

export function ReleasesPage() {
  const { version } = useParams();
  const navigate = useNavigate();
  const release = version ? getReleaseEntry(version) : undefined;

  useEffect(() => {
    window.scrollTo({ top: 0 });
  }, [release]);

  if (version && !release) {
    return (
      <main id="main-content" className="mx-auto max-w-4xl px-4 py-16 sm:px-6 space-y-4">
        <Breadcrumbs
          items={[
            { label: "Agni", to: "/" },
            { label: "Releases", to: "/releases" },
            { label: `v${version}` },
          ]}
        />
        <h1 className="font-display text-3xl font-bold text-text-primary">
          Release v{version} not found in this snapshot
        </h1>
        <p className="text-sm text-text-secondary">
          This documentation snapshot tracks pinned metadata for v
          {RELEASES.map((r) => r.version).join(", v")}. Check GitHub Releases for older or newer tags.
        </p>
        <div className="flex flex-wrap gap-3 pt-2">
          <Link to="/releases" className="agni-btn-chamfer px-4 py-2 text-sm">
            All Releases
          </Link>
          <a
            href="https://github.com/willramanand/agni/releases"
            target="_blank"
            rel="noreferrer"
            className="inline-flex items-center rounded-xl border border-border-subtle bg-surface-elevated px-4 py-2 text-sm font-medium text-text-primary hover:border-agni-orange/60 transition"
          >
            GitHub Releases ↗
          </a>
        </div>
      </main>
    );
  }

  if (release) {
    const isCurrent = release.status === "current-snapshot";
    const snapshot = getReleaseSnapshot(release.version);
    return (
      <main id="main-content" className="mx-auto max-w-5xl px-4 py-10 sm:px-6 sm:py-14 space-y-8">
        <div className="space-y-4">
          <div className="flex flex-wrap items-center justify-between gap-3">
            <Breadcrumbs
              items={[
                { label: "Agni", to: "/" },
                { label: "Releases", to: "/releases" },
                { label: `v${release.version}` },
              ]}
            />
            <label className="flex items-center gap-2 text-xs text-text-muted">
              <span>Version:</span>
              <select
                value={release.version}
                onChange={(e) => navigate(`/releases/${e.target.value}`)}
                className="rounded-lg border border-border-subtle bg-surface-elevated px-2.5 py-1 font-mono text-xs text-text-primary focus:border-agni-orange focus:outline-none"
              >
                {RELEASES.map((r) => (
                  <option key={r.version} value={r.version}>
                    v{r.version} {r.status === "current-snapshot" ? "(current snapshot)" : "(historical)"}
                  </option>
                ))}
              </select>
            </label>
          </div>

          <div className="flex flex-wrap items-center gap-2.5">
            <span
              className={`rounded-full border px-2.5 py-0.5 font-mono text-xs font-semibold ${
                isCurrent
                  ? "border-emerald-500/40 bg-emerald-500/10 text-emerald-700 dark:text-emerald-300"
                  : "border-border-subtle bg-surface-muted text-text-secondary"
              }`}
            >
              {isCurrent ? "current snapshot" : "historical snapshot"}
            </span>
          </div>

          <h1 className="font-display text-3xl sm:text-4xl font-bold tracking-tight text-text-primary">
            {release.label}
          </h1>
          <p className="max-w-3xl text-base leading-relaxed text-text-secondary">
            {release.summary}
          </p>

          <div className="flex flex-wrap gap-3 pt-1">
            <a
              href={release.releaseUrl}
              target="_blank"
              rel="noreferrer"
              className="agni-btn-chamfer px-5 py-2.5 text-sm"
            >
              View tag v{release.version} on GitHub ↗
            </a>
            <a
              href={release.changelogUrl}
              target="_blank"
              rel="noreferrer"
              className="inline-flex items-center rounded-xl border border-border-subtle bg-surface-elevated px-4 py-2.5 text-sm font-medium text-text-primary hover:border-agni-orange/60 transition"
            >
              Full CHANGELOG entry ↗
            </a>
            <Link
              to={snapshot ? `/v/${release.version}/docs` : `/v/${release.version}`}
              className="inline-flex items-center rounded-xl border border-border-subtle bg-surface px-4 py-2.5 text-sm font-medium text-text-secondary hover:border-agni-orange/60 hover:text-text-primary transition"
            >
              {snapshot
                ? `Browse v${release.version} snapshot index →`
                : `View v${release.version} overview →`}
            </Link>
          </div>
        </div>

        {snapshot ? (
          <section className="rounded-2xl border border-border-subtle bg-surface-elevated p-6 space-y-3">
            <h2 className="font-display text-lg font-bold text-text-primary">
              Git tag snapshot metadata ({snapshot.tag})
            </h2>
            <dl className="grid gap-3 sm:grid-cols-2 lg:grid-cols-5 text-xs">
              <div className="rounded-lg border border-border-subtle bg-surface p-3">
                <dt className="font-mono text-[10px] uppercase tracking-wider text-text-muted">
                  Commit SHA
                </dt>
                <dd className="mt-1 font-mono font-semibold text-text-primary" title={snapshot.commit}>
                  {snapshot.commit.slice(0, 12)}
                </dd>
              </div>
              <div className="rounded-lg border border-border-subtle bg-surface p-3">
                <dt className="font-mono text-[10px] uppercase tracking-wider text-text-muted">
                  Release date
                </dt>
                <dd className="mt-1 font-mono font-semibold text-text-primary">{snapshot.date}</dd>
              </div>
              <div className="rounded-lg border border-border-subtle bg-surface p-3">
                <dt className="font-mono text-[10px] uppercase tracking-wider text-text-muted">
                  Manual chapters
                </dt>
                <dd className="mt-1 font-mono font-semibold text-text-primary">
                  <Link to={`/v/${release.version}/docs`} className="text-agni-orange hover:underline">
                    {snapshot.manualSlugs.length}
                  </Link>
                </dd>
              </div>
              <div className="rounded-lg border border-border-subtle bg-surface p-3">
                <dt className="font-mono text-[10px] uppercase tracking-wider text-text-muted">
                  Stdlib modules
                </dt>
                <dd className="mt-1 font-mono font-semibold text-text-primary">
                  <Link to={`/v/${release.version}/std`} className="text-agni-orange hover:underline">
                    {snapshot.stdModules.length}
                  </Link>
                </dd>
              </div>
              <div className="rounded-lg border border-border-subtle bg-surface p-3">
                <dt className="font-mono text-[10px] uppercase tracking-wider text-text-muted">
                  Diagnostics
                </dt>
                <dd className="mt-1 font-mono font-semibold text-text-primary">
                  <Link to={`/v/${release.version}/errors`} className="text-agni-orange hover:underline">
                    {snapshot.errorCodes.length}
                  </Link>
                </dd>
              </div>
            </dl>
          </section>
        ) : null}

        <section className="rounded-2xl border border-border-subtle bg-surface-elevated p-6 space-y-3">
          <h2 className="font-display text-lg font-bold text-text-primary">Changelog highlights</h2>
          <ul className="list-disc space-y-2 pl-5 text-sm text-text-secondary">
            {release.highlights.map((item) => (
              <li key={item}>{item}</li>
            ))}
          </ul>
        </section>

        <section className="rounded-2xl border border-border-subtle bg-surface-elevated overflow-hidden">
          <div className="border-b border-border-subtle px-6 py-4">
            <h2 className="font-display text-lg font-bold text-text-primary">Release assets</h2>
          </div>
          <div className="overflow-x-auto">
            <table className="w-full text-left text-sm">
              <thead className="border-b border-border-subtle bg-surface-muted/60 font-mono text-[11px] uppercase tracking-wider text-text-muted">
                <tr>
                  <th className="px-6 py-3">Platform</th>
                  <th className="px-6 py-3">Asset</th>
                  <th className="px-6 py-3">Download</th>
                </tr>
              </thead>
              <tbody className="divide-y divide-border-subtle/70">
                {release.assets.map((asset) => (
                  <tr key={`${asset.platform}-${asset.filename}`}>
                    <td className="px-6 py-3 font-medium text-text-primary whitespace-nowrap">
                      {asset.platform}
                    </td>
                    <td className="px-6 py-3 font-mono text-xs text-text-secondary whitespace-nowrap">
                      {asset.filename}
                    </td>
                    <td className="px-6 py-3">
                      <a
                        href={asset.url}
                        target="_blank"
                        rel="noreferrer"
                        className="text-xs font-semibold text-agni-orange hover:underline"
                      >
                        GitHub Release ↗
                      </a>
                    </td>
                  </tr>
                ))}
              </tbody>
            </table>
          </div>
        </section>
      </main>
    );
  }

  return (
    <main id="main-content" className="mx-auto max-w-6xl px-4 py-10 sm:px-6 sm:py-14 space-y-10">
      <section className="space-y-4">
        <div className="flex flex-wrap items-center justify-between gap-3">
          <div className="inline-flex items-center gap-2 rounded-full border border-agni-orange/35 bg-agni-orange/10 px-3 py-1 font-mono text-xs font-semibold text-agni-orange">
            Project · Releases
          </div>
          <Link
            to="/support"
            className="text-xs font-semibold text-agni-orange hover:underline"
          >
            View platform support matrix →
          </Link>
        </div>
        <h1 className="font-display text-3xl sm:text-4xl lg:text-5xl font-bold tracking-tight text-text-primary">
          Agni <span className="agni-gradient-text">Releases</span>
        </h1>
        <p className="max-w-3xl text-base text-text-secondary leading-relaxed">
          Pinned release notes and asset metadata from <code className="font-mono text-xs">CHANGELOG.md</code>.
          This site currently reflects snapshot <strong>v{CURRENT_RELEASE_VERSION}</strong>;
          historical rows summarize prior tags without hosting separate archived HTML builds.
        </p>
        <div className="flex flex-wrap gap-3">
          <Link to="/install" className="agni-btn-chamfer px-5 py-2.5 text-sm">
            Install Agni
          </Link>
          <a
            href="https://github.com/willramanand/agni/releases"
            target="_blank"
            rel="noreferrer"
            className="inline-flex items-center rounded-xl border border-border-subtle bg-surface-elevated px-4 py-2.5 text-sm font-medium text-text-primary hover:border-agni-orange/60 transition"
          >
            All GitHub Releases ↗
          </a>
          <Link
            to="/why"
            className="inline-flex items-center rounded-xl border border-border-subtle bg-surface px-4 py-2.5 text-sm font-medium text-text-secondary hover:border-agni-orange/60 hover:text-text-primary transition"
          >
            Why Agni?
          </Link>
        </div>
      </section>

      <div className="space-y-4">
        {RELEASES.map((rel) => {
          const isCurrent = rel.status === "current-snapshot";
          const snap = getReleaseSnapshot(rel.version);
          return (
            <article
              key={rel.version}
              className="rounded-2xl border border-border-subtle bg-surface-elevated p-6 transition hover:border-agni-orange/60"
            >
              <div className="flex flex-col gap-4 sm:flex-row sm:items-start sm:justify-between">
                <div className="space-y-2 max-w-3xl">
                  <div className="flex flex-wrap items-center gap-2.5">
                    <h2 className="font-display text-xl font-bold text-text-primary">
                      <Link to={`/releases/${rel.version}`} className="hover:text-agni-orange transition">
                        {rel.label}
                      </Link>
                    </h2>
                    <span
                      className={`rounded-full border px-2.5 py-0.5 font-mono text-[10px] font-semibold ${
                        isCurrent
                          ? "border-emerald-500/40 bg-emerald-500/10 text-emerald-700 dark:text-emerald-300"
                          : "border-border-subtle bg-surface-muted text-text-secondary"
                      }`}
                    >
                      {isCurrent ? "current snapshot" : "historical"}
                    </span>
                  </div>
                  <p className="text-sm leading-relaxed text-text-secondary">{rel.summary}</p>
                  {snap ? (
                    <div className="flex flex-wrap items-center gap-x-4 gap-y-1 pt-1 font-mono text-[11px] text-text-muted">
                      <span title={snap.commit}>commit {snap.commit.slice(0, 8)}</span>
                      <span>date {snap.date}</span>
                      <span>{snap.manualSlugs.length} chapters</span>
                      <span>{snap.stdModules.length} std modules</span>
                      <span>{snap.errorCodes.length} diagnostics</span>
                    </div>
                  ) : null}
                  <ul className="list-disc space-y-1 pl-5 text-xs text-text-secondary pt-1">
                    {rel.highlights.map((h) => (
                      <li key={h}>{h}</li>
                    ))}
                  </ul>
                </div>
                <div className="flex shrink-0 flex-wrap gap-2 sm:flex-col sm:items-end">
                  <Link
                    to={`/releases/${rel.version}`}
                    className="rounded-lg border border-border-subtle bg-surface px-3 py-1.5 text-xs font-semibold text-agni-orange hover:border-agni-orange transition"
                  >
                    Release details →
                  </Link>
                  <Link
                    to={snap ? `/v/${rel.version}/docs` : `/v/${rel.version}`}
                    className="text-xs font-mono text-text-secondary hover:text-agni-orange transition"
                  >
                    {snap ? `/v/${rel.version}/docs →` : `/v/${rel.version} →`}
                  </Link>
                  <a
                    href={rel.releaseUrl}
                    target="_blank"
                    rel="noreferrer"
                    className="text-xs font-mono text-text-muted hover:text-text-primary transition"
                  >
                    GitHub tag ↗
                  </a>
                </div>
              </div>
            </article>
          );
        })}
      </div>
    </main>
  );
}
