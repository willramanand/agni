import { useEffect } from "react";
import { Link, useParams } from "react-router-dom";
import { SnapshotBanner } from "../components/SnapshotBanner.tsx";
import { sanitizeInternalSubPath } from "../../worker/routes.ts";
import {
  CURRENT_RELEASE_VERSION,
  ROUTE_INTRODUCED_IN,
  compareVersions,
  getReleaseEntry,
} from "../data/releases.ts";
import {
  checkVersionedPath,
  getReleaseSnapshot,
} from "../generated/release-snapshots.ts";

export function VersionedPage() {
  const params = useParams();
  const version = params.version ?? CURRENT_RELEASE_VERSION;
  const subPath = sanitizeInternalSubPath(params["*"]);
  const release = getReleaseEntry(version);
  const snapshot = getReleaseSnapshot(version);
  const pathCheck = checkVersionedPath(version, subPath);
  const isCurrent = version === CURRENT_RELEASE_VERSION;

  const introduced = ROUTE_INTRODUCED_IN.find(
    (entry) => subPath === entry.prefix || subPath.startsWith(`${entry.prefix}/`),
  );
  const predatesPage =
    Boolean(introduced) && compareVersions(version, introduced!.version) < 0;
  const absentInTag = pathCheck.status === "absent";
  const presentInTag = pathCheck.status === "present";

  useEffect(() => {
    document.title = `v${version} Snapshot — Agni`;
    window.scrollTo({ top: 0 });
  }, [version]);

  const nearestIndex = pathCheck.nearestIndex ?? "/docs";
  const githubTreeUrl = snapshot
    ? `https://github.com/willramanand/agni/tree/${snapshot.tag}`
    : null;

  return (
    <div>
      <SnapshotBanner version={version} targetPath={subPath} />
      <main className="mx-auto max-w-4xl px-4 py-12 sm:px-6 space-y-6">
        <div className="space-y-3">
          <div className="flex flex-wrap items-center gap-2">
            <span className="inline-flex items-center gap-2 rounded-full border border-border-subtle bg-surface-elevated px-3 py-1 font-mono text-xs text-text-secondary">
              Requested: /v/{version}{subPath === "/" ? "" : subPath}
            </span>
            {snapshot ? (
              <span
                className="inline-flex items-center gap-2 rounded-full border border-border-subtle bg-surface px-3 py-1 font-mono text-xs text-text-muted"
                title={snapshot.commit}
              >
                {snapshot.tag} · {snapshot.commit.slice(0, 8)} · {snapshot.date}
              </span>
            ) : null}
          </div>
          <h1 className="font-display text-3xl sm:text-4xl font-bold tracking-tight text-text-primary">
            {absentInTag || predatesPage
              ? `Not present in Agni v${version}`
              : isCurrent
                ? `Agni v${version} Documentation Snapshot`
                : `Historical Version v${version}`}
          </h1>
          <p className="text-sm sm:text-base leading-relaxed text-text-secondary">
            {absentInTag ? (
              <>
                The requested {pathCheck.kind === "std" ? "stdlib module" : pathCheck.kind === "errors" ? "diagnostic code" : "manual chapter"}{" "}
                <code className="font-mono text-xs">{pathCheck.slug}</code> did not exist in tagged
                release <strong>v{version}</strong> ({snapshot?.commit.slice(0, 8)}).{" "}
                {pathCheck.introducedIn ? (
                  <>
                    It first appears in tagged snapshot <strong>v{pathCheck.introducedIn}</strong>.
                  </>
                ) : (
                  <>It does not appear in any of the indexed release snapshots.</>
                )}{" "}
                We do not silently serve mismatched current content under an older version URL.
              </>
            ) : predatesPage ? (
              <>
                The page <code className="font-mono text-xs">{subPath}</code> ({introduced!.label})
                became available in <strong>v{introduced!.version}</strong>, so it did not exist
                in <strong>v{version}</strong>. We do not silently serve mismatched content under
                an older version URL.
              </>
            ) : presentInTag && !isCurrent ? (
              <>
                <code className="font-mono text-xs">{pathCheck.slug}</code> existed in tagged
                release <strong>v{version}</strong> (commit{" "}
                <code className="font-mono text-xs">{snapshot?.commit.slice(0, 12)}</code>,{" "}
                {snapshot?.date}). Separate archived HTML builds are not hosted on this site; you
                can inspect the exact tag on GitHub or explicitly open the current v
                {CURRENT_RELEASE_VERSION} page below.
              </>
            ) : isCurrent ? (
              <>
                You are looking at the versioned route for the current documentation snapshot (
                <strong>v{version}</strong>). Open the live page directly below.
              </>
            ) : (
              <>
                Separate archived HTML snapshots for <strong>v{version}</strong> are not hosted on
                this site. You can review the pinned release notes for{" "}
                {release ? release.label : `v${version}`} or jump to the current v
                {CURRENT_RELEASE_VERSION} page.
              </>
            )}
          </p>
        </div>

        {snapshot ? (
          <section className="rounded-2xl border border-border-subtle bg-surface-elevated p-5 space-y-3">
            <h2 className="font-display text-sm font-bold text-text-primary">
              Indexed contents in {snapshot.tag}
            </h2>
            <dl className="grid grid-cols-3 gap-3 text-xs font-mono">
              <div className="rounded-lg border border-border-subtle bg-surface p-3">
                <dt className="text-[10px] uppercase tracking-wider text-text-muted">Chapters</dt>
                <dd className="mt-1 text-base font-semibold text-text-primary">
                  {snapshot.manualSlugs.length}
                </dd>
              </div>
              <div className="rounded-lg border border-border-subtle bg-surface p-3">
                <dt className="text-[10px] uppercase tracking-wider text-text-muted">Std modules</dt>
                <dd className="mt-1 text-base font-semibold text-text-primary">
                  {snapshot.stdModules.length}
                </dd>
              </div>
              <div className="rounded-lg border border-border-subtle bg-surface p-3">
                <dt className="text-[10px] uppercase tracking-wider text-text-muted">Diagnostics</dt>
                <dd className="mt-1 text-base font-semibold text-text-primary">
                  {snapshot.errorCodes.length}
                </dd>
              </div>
            </dl>
          </section>
        ) : null}

        <div className="flex flex-wrap gap-3">
          {absentInTag ? (
            <>
              <Link to={nearestIndex} className="agni-btn-chamfer px-5 py-2.5 text-sm">
                Open {nearestIndex} index
              </Link>
              {pathCheck.introducedIn ? (
                <Link
                  to={`/v/${pathCheck.introducedIn}${subPath}`}
                  className="inline-flex items-center rounded-xl border border-border-subtle bg-surface-elevated px-4 py-2.5 text-sm font-semibold text-text-primary hover:border-agni-orange/60 transition"
                >
                  View in v{pathCheck.introducedIn} →
                </Link>
              ) : null}
            </>
          ) : (
            <Link to={subPath} className="agni-btn-chamfer px-5 py-2.5 text-sm">
              Open current {subPath === "/" ? "homepage" : subPath}
            </Link>
          )}
          {githubTreeUrl ? (
            <a
              href={githubTreeUrl}
              target="_blank"
              rel="noreferrer"
              className="inline-flex items-center rounded-xl border border-border-subtle bg-surface-elevated px-4 py-2.5 text-sm font-semibold text-text-primary hover:border-agni-orange/60 transition"
            >
              Browse {snapshot?.tag} on GitHub ↗
            </a>
          ) : null}
          {release ? (
            <Link
              to={`/releases/${release.version}`}
              className="inline-flex items-center rounded-xl border border-border-subtle bg-surface px-4 py-2.5 text-sm font-medium text-text-secondary hover:border-agni-orange/60 hover:text-text-primary transition"
            >
              {release.label} notes
            </Link>
          ) : null}
          <Link
            to="/releases"
            className="inline-flex items-center rounded-xl border border-border-subtle bg-surface px-4 py-2.5 text-sm font-medium text-text-secondary hover:border-agni-orange/60 hover:text-text-primary transition"
          >
            All releases
          </Link>
        </div>
      </main>
    </div>
  );
}
