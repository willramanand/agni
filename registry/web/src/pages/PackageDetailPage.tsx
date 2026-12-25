import { useEffect, useRef, useState } from "react";
import type { KeyboardEvent } from "react";
import { Link, useNavigate, useParams } from "react-router-dom";
import { useCopyFeedback } from "../lib/useCopyFeedback";
import { useMe, usePackageDetail, usePackageVersion, useYankVersion } from "../api/hooks.ts";
import type {
  PackageAdvisory,
  PackageDependency,
  PackageDeprecation,
  PackageDocsState,
  PackageMetadata,
  PackageVersion,
} from "../api/types.ts";
import { OwnersPanel } from "../components/packages/OwnersPanel.tsx";
import { ReadmeView } from "../components/packages/ReadmeView.tsx";
import { SourceBrowser } from "../components/packages/SourceBrowser.tsx";
import { YankModal } from "../components/packages/YankModal.tsx";
import { Badge } from "../components/ui/Badge.tsx";
import { Button } from "../components/ui/Button.tsx";
import { Card } from "../components/ui/Card.tsx";
import { CodeCopyBar } from "../components/ui/CodeCopyBar.tsx";
import {
  AlertTriangleIcon,
  CheckIcon,
  CopyIcon,
  ExternalLinkIcon,
  PackageIcon,
} from "../components/ui/Icons.tsx";
import { useToast } from "../context/ToastContext.tsx";
import {
  compareSemverDesc,
  formatBytes,
  formatDate,
  isPrerelease,
  isSafeHttpsUrl,
  isZeroMajor,
} from "../lib/format.ts";

const PACKAGE_TABS = [
  "overview",
  "docs",
  "features",
  "dependencies",
  "dependents",
  "versions",
  "source",
] as const;

type PackageTab = (typeof PACKAGE_TABS)[number];

const TAB_LABELS: Record<PackageTab, string> = {
  overview: "Overview",
  docs: "Docs",
  features: "Features",
  dependencies: "Dependencies",
  dependents: "Dependents",
  versions: "Versions",
  source: "Source",
};

function isPackageTab(value: string | undefined): value is PackageTab {
  return Boolean(value && (PACKAGE_TABS as readonly string[]).includes(value));
}

function advisorySeverityClasses(severity: string): string {
  const norm = severity.toLowerCase();
  if (norm === "critical" || norm === "high") {
    return "border-red-500/40 bg-red-500/15 text-red-700 dark:text-red-300";
  }
  if (norm === "medium" || norm === "moderate") {
    return "border-amber-500/40 bg-amber-500/15 text-amber-800 dark:text-amber-300";
  }
  return "border-border-subtle bg-surface-muted text-text-secondary";
}

function DigestCopyRow({
  label,
  digest,
  copiedDigest,
  onCopy,
}: {
  label: string;
  digest: string;
  copiedDigest: string | null;
  onCopy: (value: string, label: string) => Promise<void>;
}) {
  return (
    <div className="flex flex-wrap items-center justify-between gap-2">
      <dt className="text-text-muted">{label}</dt>
      <dd className="min-w-0">
        <button
          type="button"
          onClick={() => void onCopy(digest, label)}
          title={digest}
          className="inline-flex max-w-full items-center gap-1.5 rounded border border-border-subtle bg-surface px-2 py-0.5 font-mono text-xs text-text-secondary hover:text-text-primary transition"
        >
          <span className="truncate">{digest.length > 20 ? `${digest.slice(0, 16)}…` : digest}</span>
          {copiedDigest === digest ? (
            <CheckIcon className="h-3 w-3 shrink-0 text-emerald-500" />
          ) : (
            <CopyIcon className="h-3 w-3 shrink-0" />
          )}
        </button>
      </dd>
    </div>
  );
}

function DocsPanel({
  docs,
  hasReadme,
  readme,
  pkg,
  readmeVersion,
  readmeYanked,
}: {
  docs?: PackageDocsState;
  hasReadme: boolean;
  readme: string;
  pkg: PackageMetadata;
  readmeVersion?: string;
  readmeYanked?: boolean;
}) {
  const state = docs?.state ?? "not_built";
  const safeDocsUrl = isSafeHttpsUrl(docs?.url) ? docs.url : null;

  return (
    <div className="space-y-4">
      <Card className="p-5 sm:p-6 space-y-3">
        <div className="flex flex-wrap items-center justify-between gap-3">
          <h2 className="font-display text-lg font-bold text-text-primary">API Documentation</h2>
          <Badge
            tone={
              state === "ready"
                ? "stable"
                : state === "failed"
                  ? "yanked"
                  : "neutral"
            }
          >
            {state.replace("_", " ")}
          </Badge>
        </div>

        {state === "ready" ? (
          <div className="space-y-3 text-sm text-text-secondary">
            <p>
              {docs?.message || "Generated API documentation is available for this release."}
            </p>
            {docs?.built_at ? (
              <p className="text-xs text-text-muted">Built {formatDate(docs.built_at)}</p>
            ) : null}
            {safeDocsUrl ? (
              <a
                href={safeDocsUrl}
                target="_blank"
                rel="noreferrer noopener"
                className="inline-flex items-center gap-2 rounded-lg border border-agni-orange/50 bg-agni-orange/10 px-4 py-2 text-xs font-semibold text-text-primary hover:bg-agni-orange/20 transition"
              >
                <span>Open API Documentation</span>
                <ExternalLinkIcon className="h-3.5 w-3.5" />
              </a>
            ) : (
              <p className="text-xs text-text-muted">
                Documentation is marked ready, but no validated HTTPS URL was provided.
              </p>
            )}
          </div>
        ) : state === "pending" || state === "building" ? (
          <p className="text-sm text-text-secondary">
            {docs?.message ||
              (state === "building"
                ? "Documentation is currently being built for this release. Check back shortly."
                : "Documentation build is queued for this release.")}
          </p>
        ) : state === "failed" ? (
          <div className="space-y-2 text-sm text-text-secondary">
            <p className="text-red-600 dark:text-red-400">
              Documentation build failed for this release.
            </p>
            {docs?.error || docs?.message ? (
              <pre className="overflow-x-auto rounded-lg border border-border-subtle bg-surface p-3 font-mono text-xs text-text-secondary">
                {docs.error || docs.message}
              </pre>
            ) : null}
          </div>
        ) : (
          <p className="text-sm text-text-secondary">
            {docs?.message ||
              (state === "unsupported"
                ? "Automated documentation generation is not supported for this package target."
                : "Generated documentation has not been built for this release.")}
          </p>
        )}
      </Card>

      {hasReadme ? (
        <Card className="p-5 sm:p-7 min-w-0 overflow-hidden space-y-4">
          <div className="text-xs font-mono uppercase tracking-wider text-text-muted">
            README fallback{readmeVersion ? ` (v${readmeVersion}${readmeYanked ? ", yanked" : ""})` : ""}
          </div>
          <ReadmeView markdown={readme} pkg={pkg} version={readmeVersion} />
        </Card>
      ) : null}
    </div>
  );
}

export function PackageDetailPage() {
  const { name = "", version: urlVersion, tab: urlTab } = useParams<{
    name: string;
    version?: string;
    tab?: string;
  }>();
  const navigate = useNavigate();
  const { data: me } = useMe();
  const isPinnedRoute = Boolean(urlVersion);

  const versionQuery = usePackageVersion(name, urlVersion ?? "");
  const detailQuery = usePackageDetail(name, Boolean(name));
  const yankMutation = useYankVersion(name);
  const { pushToast } = useToast();

  const [yankTarget, setYankTarget] = useState<PackageVersion | null>(null);
  const [copiedDigest, setCopiedDigest] = useCopyFeedback<string | null>(null, 1600);
  const [prereleaseConfirmed, setPrereleaseConfirmed] = useState(false);
  const tabRefs = useRef<Array<HTMLButtonElement | null>>([]);

  useEffect(() => {
    setPrereleaseConfirmed(false);
  }, [name, urlVersion]);

  async function copyDigest(value: string, label = "SHA-256") {
    try {
      if (navigator.clipboard && typeof navigator.clipboard.writeText === "function") {
        await navigator.clipboard.writeText(value);
      }
      setCopiedDigest(value);
      pushToast(`${label} copied`, "success", value);
    } catch {
      pushToast("Copy failed", "error");
    }
  }

  const primaryLoading = isPinnedRoute ? versionQuery.isLoading : detailQuery.isLoading;
  const primaryError = isPinnedRoute ? versionQuery.error : detailQuery.error;
  const primaryIsError = isPinnedRoute ? versionQuery.isError : detailQuery.isError;

  if (primaryLoading) {
    return (
      <div className="mx-auto max-w-6xl px-4 py-12 sm:px-6 space-y-6">
        <div className="h-28 animate-pulse rounded-xl bg-surface-elevated border border-border-subtle" />
        <div className="h-64 animate-pulse rounded-xl bg-surface-elevated border border-border-subtle" />
      </div>
    );
  }

  if (primaryIsError) {
    if (primaryError?.status === 404) {
      return (
        <div className="mx-auto max-w-3xl px-4 py-16 text-center sm:px-6">
          <Card className="p-10 space-y-4">
            <h1 className="font-display text-2xl font-bold text-text-primary">
              {isPinnedRoute ? "Package version not found" : "Package not found"}
            </h1>
            <p className="text-sm text-text-secondary">
              {isPinnedRoute ? (
                <>
                  Version <code className="font-mono text-text-primary">{urlVersion}</code> of{" "}
                  <code className="font-mono text-text-primary">{name}</code> does not exist in this
                  registry.
                </>
              ) : (
                <>
                  No package named <code className="font-mono text-text-primary">{name}</code>{" "}
                  exists in this registry.
                </>
              )}
            </p>
            <div className="flex flex-wrap justify-center gap-3 pt-2">
              {isPinnedRoute ? (
                <Link to={`/packages/${encodeURIComponent(name)}`}>
                  <Button>View Latest Release</Button>
                </Link>
              ) : null}
              <Link to={`/packages?q=${encodeURIComponent(name)}`}>
                <Button variant="secondary">Search Registry</Button>
              </Link>
              <Link to="/packages">
                <Button variant="secondary">Browse Directory</Button>
              </Link>
              <Link to="/">
                <Button variant="ghost">Home</Button>
              </Link>
            </div>
          </Card>
        </div>
      );
    }
    return (
      <div className="mx-auto max-w-6xl px-4 py-12 sm:px-6">
        <Card className="p-6 text-sm text-red-600 dark:text-red-400">
          Failed to load package details: {primaryError?.message ?? "Unknown error"}
        </Card>
      </div>
    );
  }

  const versionData = isPinnedRoute ? versionQuery.data : undefined;
  const detailData = detailQuery.data;
  const pkg: PackageMetadata | undefined = isPinnedRoute ? versionData?.package : detailData?.package;

  if (!pkg) {
    return null;
  }

  // Merge version list without ever replacing the pinned version object.
  const hasFullVersionList = Boolean(
    !isPinnedRoute ||
      (versionData?.versions && versionData.versions.length > 0) ||
      (detailData?.versions && detailData.versions.length > 0),
  );
  const rawVersions: PackageVersion[] = isPinnedRoute
    ? versionData?.versions && versionData.versions.length > 0
      ? versionData.versions
      : detailData?.versions && detailData.versions.length > 0
        ? detailData.versions
        : versionData?.version
          ? [versionData.version]
          : []
    : detailData?.versions ?? [];

  const sortedVersions = [...rawVersions].sort((a, b) => compareSemverDesc(a.version, b.version));
  const owners = (isPinnedRoute ? versionData?.owners : detailData?.owners) ?? detailData?.owners ?? [];
  const recommendedStable =
    (isPinnedRoute ? versionData?.recommended_stable : detailData?.recommended_stable) ??
    detailData?.recommended_stable ??
    sortedVersions.find((item) => !item.yanked && !isPrerelease(item.version))?.version ??
    null;
  const latestPreview =
    (isPinnedRoute ? versionData?.latest_preview : detailData?.latest_preview) ??
    detailData?.latest_preview ??
    sortedVersions.find((item) => !item.yanked && isPrerelease(item.version))?.version ??
    null;
  const allYanked =
    (isPinnedRoute ? versionData?.all_yanked : detailData?.all_yanked) ??
    detailData?.all_yanked ??
    (hasFullVersionList && sortedVersions.length > 0 && sortedVersions.every((item) => item.yanked));

  // Determine the displayed release. Pinned route strictly uses versionQuery.data.version.
  const selectedRelease: PackageVersion | undefined = isPinnedRoute
    ? versionData?.version
    : (detailData?.selected_version
        ? sortedVersions.find((item) => item.version === detailData.selected_version)
        : undefined) ??
      (recommendedStable
        ? sortedVersions.find((item) => item.version === recommendedStable)
        : undefined) ??
      (latestPreview
        ? sortedVersions.find((item) => item.version === latestPreview)
        : undefined) ??
      sortedVersions.find((item) => !item.yanked) ??
      sortedVersions[0];

  const isPrereleaseOnly = !allYanked && !recommendedStable && Boolean(latestPreview || (selectedRelease && !selectedRelease.yanked && isPrerelease(selectedRelease.version)));
  const selectedIsPrerelease = Boolean(selectedRelease && isPrerelease(selectedRelease.version));
  const needsPrereleaseConfirm = Boolean(
    selectedRelease && !selectedRelease.yanked && !allYanked && (isPrereleaseOnly || selectedIsPrerelease),
  );
  const downloadsAvailable =
    ((isPinnedRoute ? versionData?.downloads_status : detailData?.downloads_status) ??
      pkg.downloads_status) === "available";

  // Readme provenance: pinned mode prefers version readme; unpinned keeps registry latest-published provenance.
  const readmeRelease = isPinnedRoute
    ? selectedRelease
    : rawVersions.reduce<PackageVersion | undefined>(
        (last, item) => (!last || item.published_at > last.published_at ? item : last),
        undefined,
      );
  const readmeMd = isPinnedRoute
    ? versionData?.readme_md ?? versionData?.version.readme_md ?? pkg.readme_md ?? ""
    : pkg.readme_md ?? "";
  const hasReadme = readmeMd.trim().length > 0;

  const dependencies: PackageDependency[] =
    (isPinnedRoute
      ? versionData?.dependencies ?? versionData?.version.dependencies
      : detailData?.dependencies) ?? [];
  const dependents = (isPinnedRoute ? versionData?.dependents : detailData?.dependents) ?? [];
  const features: Record<string, string[]> =
    (isPinnedRoute
      ? versionData?.features ?? versionData?.version.features
      : detailData?.features) ?? {};
  const featureEntries = Object.entries(features);
  const defaultFeatureSet = new Set(Array.isArray(features.default) ? features.default : []);

  const deprecation: PackageDeprecation | null =
    (isPinnedRoute
      ? versionData?.deprecation ?? versionData?.version.deprecation
      : detailData?.deprecation) ??
    pkg.deprecation ??
    null;
  const advisories: PackageAdvisory[] =
    (isPinnedRoute
      ? versionData?.advisories ?? versionData?.version.advisories
      : detailData?.advisories) ?? [];
  const docsState: PackageDocsState | undefined = isPinnedRoute
    ? versionData?.docs ?? versionData?.version.docs
    : detailData?.docs;

  const sourceTag = isPinnedRoute
    ? versionData?.source_tag ?? versionData?.version.source_tag
    : detailData?.source_tag;
  const sourceUrl = isPinnedRoute
    ? versionData?.source_url ?? versionData?.version.source_url
    : detailData?.source_url;
  const effectiveRepo = (isPinnedRoute ? versionData?.version.repository : undefined) || pkg.repository;
  const effectiveHomepage = (isPinnedRoute ? versionData?.version.homepage : undefined) || pkg.homepage;
  const effectiveLicense = (isPinnedRoute ? versionData?.version.license : undefined) || pkg.license;
  const effectiveDescription = (isPinnedRoute ? versionData?.version.description : undefined) || pkg.description;

  const isOwner = Boolean(me && owners.includes(me.github_login));
  const invalidTab = Boolean(urlTab && !isPackageTab(urlTab));
  const activeTab: PackageTab = isPackageTab(urlTab)
    ? urlTab
    : hasReadme
      ? "overview"
      : "versions";

  const pinnedVersionForUrl = isPinnedRoute ? urlVersion : selectedRelease?.version;

  function goToTab(nextTab: PackageTab) {
    if (pinnedVersionForUrl) {
      navigate(
        `/packages/${encodeURIComponent(pkg!.name)}/${encodeURIComponent(pinnedVersionForUrl)}/${nextTab}`,
      );
    } else {
      navigate(`/packages/${encodeURIComponent(pkg!.name)}`);
    }
  }

  function handleTabKeyDown(event: KeyboardEvent<HTMLButtonElement>, idx: number) {
    const count = PACKAGE_TABS.length;
    let nextIdx: number | null = null;
    if (event.key === "ArrowRight") {
      nextIdx = (idx + 1) % count;
    } else if (event.key === "ArrowLeft") {
      nextIdx = (idx - 1 + count) % count;
    } else if (event.key === "Home") {
      nextIdx = 0;
    } else if (event.key === "End") {
      nextIdx = count - 1;
    } else if (event.key === "Enter" || event.key === " ") {
      event.preventDefault();
      goToTab(PACKAGE_TABS[idx]!);
      return;
    }

    if (nextIdx !== null) {
      event.preventDefault();
      const targetTab = PACKAGE_TABS[nextIdx]!;
      tabRefs.current[nextIdx]?.focus();
      goToTab(targetTab);
    }
  }

  function handleVersionSelect(nextVersion: string) {
    if (!nextVersion) return;
    navigate(
      `/packages/${encodeURIComponent(pkg!.name)}/${encodeURIComponent(nextVersion)}/${activeTab}`,
    );
  }

  function handleConfirmYank(reason: string) {
    if (!yankTarget) {
      return;
    }
    const nextYanked = !yankTarget.yanked;
    yankMutation.mutate(
      { version: yankTarget.version, yanked: nextYanked, reason },
      {
        onSuccess: (res) => {
          pushToast(
            res.yanked ? `Yanked ${res.version}` : `Unyanked ${res.version}`,
            "success",
          );
          setYankTarget(null);
        },
        onError: (err) => {
          pushToast("Version update failed", "error", err.message);
        },
      },
    );
  }

  if (invalidTab) {
    return (
      <div className="mx-auto max-w-3xl px-4 py-16 text-center sm:px-6">
        <Card className="p-10 space-y-4">
          <h1 className="font-display text-2xl font-bold text-text-primary">Unknown package tab</h1>
          <p className="text-sm text-text-secondary">
            Tab <code className="font-mono text-text-primary">{urlTab}</code> is not valid for{" "}
            <code className="font-mono text-text-primary">{pkg.name}</code>.
          </p>
          <div className="flex flex-wrap justify-center gap-3 pt-2">
            {pinnedVersionForUrl ? (
              <Link
                to={`/packages/${encodeURIComponent(pkg.name)}/${encodeURIComponent(pinnedVersionForUrl)}/overview`}
              >
                <Button>Open Overview</Button>
              </Link>
            ) : (
              <Link to={`/packages/${encodeURIComponent(pkg.name)}`}>
                <Button>Open Package</Button>
              </Link>
            )}
            <Link to="/packages">
              <Button variant="secondary">Browse Directory</Button>
            </Link>
          </div>
        </Card>
      </div>
    );
  }

  const canShowCopyAction = Boolean(
    selectedRelease && !allYanked && !selectedRelease.yanked && (!needsPrereleaseConfirm || prereleaseConfirmed),
  );

  const safeRepoUrl = isSafeHttpsUrl(effectiveRepo) ? effectiveRepo : null;
  const safeHomepageUrl = isSafeHttpsUrl(effectiveHomepage) ? effectiveHomepage : null;
  const safeSourceUrl = isSafeHttpsUrl(sourceUrl) ? sourceUrl : safeRepoUrl;
  const safeMigrationUrl = isSafeHttpsUrl(deprecation?.migration_url) ? deprecation.migration_url : null;

  return (
    <div className="mx-auto max-w-6xl px-4 py-10 sm:px-6 space-y-8">
      {/* Breadcrumb */}
      <nav aria-label="Breadcrumb" className="text-xs font-mono text-text-muted flex flex-wrap items-center gap-2">
        <Link to="/packages" className="hover:text-text-primary transition">
          packages
        </Link>
        <span>/</span>
        {isPinnedRoute ? (
          <>
            <Link to={`/packages/${encodeURIComponent(pkg.name)}`} className="hover:text-text-primary transition">
              {pkg.name}
            </Link>
            <span>/</span>
            <span className="text-text-primary">{urlVersion}</span>
          </>
        ) : (
          <span className="text-text-primary">{pkg.name}</span>
        )}
      </nav>

      {/* Notices above header copy action */}
      <div className="space-y-3">
        {allYanked ? (
          <div
            role="alert"
            className="flex items-start gap-3 rounded-xl border border-red-500/40 bg-red-500/10 p-4 text-sm text-red-800 dark:text-red-200"
          >
            <AlertTriangleIcon className="h-5 w-5 shrink-0 text-red-600 dark:text-red-400 mt-0.5" />
            <div className="space-y-1">
              <p className="font-semibold">All versions of this package are yanked.</p>
              <p className="text-xs opacity-90">No release is available for new projects.</p>
            </div>
          </div>
        ) : selectedRelease?.yanked ? (
          <div
            role="alert"
            className="flex items-start gap-3 rounded-xl border border-amber-500/45 bg-amber-500/12 p-4 text-sm text-amber-900 dark:text-amber-200"
          >
            <AlertTriangleIcon className="h-5 w-5 shrink-0 text-amber-600 dark:text-amber-400 mt-0.5" />
            <div className="space-y-1">
              <p className="font-semibold">Version v{selectedRelease.version} has been yanked.</p>
              {selectedRelease.yanked_reason ? (
                <p className="text-xs">Reason: {selectedRelease.yanked_reason}</p>
              ) : null}
              {recommendedStable && recommendedStable !== selectedRelease.version ? (
                <p className="text-xs">
                  Recommended stable release:{" "}
                  <Link
                    to={`/packages/${encodeURIComponent(pkg.name)}/${encodeURIComponent(recommendedStable)}/${activeTab}`}
                    className="font-mono font-semibold underline underline-offset-2"
                  >
                    v{recommendedStable}
                  </Link>
                </p>
              ) : null}
            </div>
          </div>
        ) : null}

        {deprecation ? (
          <div
            role="alert"
            className="flex items-start gap-3 rounded-xl border border-amber-500/45 bg-amber-500/12 p-4 text-sm text-amber-900 dark:text-amber-200"
          >
            <AlertTriangleIcon className="h-5 w-5 shrink-0 text-amber-600 dark:text-amber-400 mt-0.5" />
            <div className="space-y-1">
              <p className="font-semibold">This package is deprecated.</p>
              {deprecation.reason || deprecation.message ? (
                <p className="text-xs">{deprecation.reason || deprecation.message}</p>
              ) : null}
              <div className="flex flex-wrap items-center gap-3 text-xs">
                {(() => {
                  const replacementPkg = deprecation.replacement_package ?? deprecation.replacement;
                  return replacementPkg ? (
                    <span>
                      Replacement:{" "}
                      <Link
                        to={`/packages/${encodeURIComponent(replacementPkg)}`}
                        className="font-mono font-semibold underline underline-offset-2"
                      >
                        {replacementPkg}
                      </Link>
                    </span>
                  ) : null;
                })()}
                {safeMigrationUrl ? (
                  <a
                    href={safeMigrationUrl}
                    target="_blank"
                    rel="noreferrer noopener"
                    className="inline-flex items-center gap-1 font-semibold underline underline-offset-2"
                  >
                    <span>Migration guide</span>
                    <ExternalLinkIcon className="h-3 w-3" />
                  </a>
                ) : null}
              </div>
            </div>
          </div>
        ) : null}

        {advisories.map((adv) => {
          const affected = adv.affected_range ?? adv.affected;
          const safeAdvUrl = isSafeHttpsUrl(adv.url) ? adv.url : null;
          return (
            <div
              key={adv.id}
              role="alert"
              className="flex items-start gap-3 rounded-xl border border-red-500/40 bg-red-500/10 p-4 text-sm text-red-800 dark:text-red-200"
            >
              <AlertTriangleIcon className="h-5 w-5 shrink-0 text-red-600 dark:text-red-400 mt-0.5" />
              <div className="space-y-1 min-w-0">
                <div className="flex flex-wrap items-center gap-2">
                  <span className="font-mono font-semibold">{adv.id}</span>
                  <span
                    className={`inline-flex items-center rounded-full border px-2 py-0.5 text-[11px] font-semibold uppercase ${advisorySeverityClasses(adv.severity)}`}
                  >
                    {adv.severity}
                  </span>
                </div>
                <p className="text-xs">{adv.summary}</p>
                <div className="flex flex-wrap items-center gap-3 text-xs opacity-90">
                  {affected ? <span>Affected: <code className="font-mono">{affected}</code></span> : null}
                  {adv.fixed_version ? (
                    <span>Fixed in: <code className="font-mono">v{adv.fixed_version}</code></span>
                  ) : null}
                  {safeAdvUrl ? (
                    <a
                      href={safeAdvUrl}
                      target="_blank"
                      rel="noreferrer noopener"
                      className="inline-flex items-center gap-1 font-semibold underline underline-offset-2"
                    >
                      <span>Advisory details</span>
                      <ExternalLinkIcon className="h-3 w-3" />
                    </a>
                  ) : null}
                </div>
              </div>
            </div>
          );
        })}

        {needsPrereleaseConfirm && selectedRelease ? (
          <div
            role="status"
            className="flex items-start gap-3 rounded-xl border border-border-subtle bg-surface-elevated p-4 text-sm text-text-secondary"
          >
            <AlertTriangleIcon className="h-5 w-5 shrink-0 text-agni-orange mt-0.5" />
            <div className="space-y-1">
              <p className="font-semibold text-text-primary">
                {isPrereleaseOnly && !isPinnedRoute
                  ? "Prerelease-only package preview"
                  : `Prerelease version v${selectedRelease.version}`}
              </p>
              <p className="text-xs">
                {isPrereleaseOnly
                  ? "No stable release is published yet. Confirm prerelease selection before copying the install command."
                  : "This is a prerelease version and may contain unstable APIs."}
              </p>
            </div>
          </div>
        ) : null}
      </div>

      {/* Header */}
      <div className="flex flex-col gap-6 lg:flex-row lg:items-start lg:justify-between min-w-0">
        <div className="space-y-3 max-w-2xl min-w-0">
          <div className="flex flex-wrap items-center gap-3 min-w-0">
            <PackageIcon className="h-7 w-7 shrink-0 text-agni-orange" />
            <h1 className="font-display text-2xl sm:text-3xl font-bold tracking-tight text-text-primary break-words min-w-0">
              {pkg.name}
            </h1>
            {selectedRelease ? <Badge tone="semver">v{selectedRelease.version}</Badge> : null}
            {pkg.official ? <Badge tone="brand">Official</Badge> : null}
            {sortedVersions.length > 0 || selectedRelease ? (
              allYanked ? (
                <Badge tone="yanked">All Versions Yanked</Badge>
              ) : selectedRelease?.yanked ? (
                <Badge tone="yanked">Yanked</Badge>
              ) : selectedIsPrerelease ? (
                <Badge tone="neutral">Prerelease</Badge>
              ) : (
                <Badge tone="stable">Stable</Badge>
              )
            ) : null}
            {isOwner ? <Badge tone="brand">Owner</Badge> : null}
          </div>

          <p className="text-base text-text-secondary">
            {effectiveDescription || "No description provided by the package author."}
          </p>

          <div className="flex flex-wrap items-center gap-3 text-xs text-text-secondary">
            {sortedVersions.length > 0 ? (
              <label className="inline-flex items-center gap-2">
                <span className="font-mono text-text-muted">Version:</span>
                <select
                  aria-label="Select version"
                  value={selectedRelease?.version ?? ""}
                  onChange={(event) => handleVersionSelect(event.target.value)}
                  className="rounded-lg border border-border-subtle bg-surface-elevated px-2.5 py-1 font-mono text-xs text-text-primary focus:border-agni-orange focus:outline-none focus:ring-2 focus:ring-agni-crimson/40"
                >
                  {sortedVersions.map((ver) => {
                    const tags: string[] = [];
                    if (ver.version === recommendedStable) tags.push("recommended");
                    else if (ver.version === latestPreview) tags.push("preview");
                    if (ver.yanked) tags.push("yanked");
                    const suffix = tags.length > 0 ? ` (${tags.join(", ")})` : "";
                    return (
                      <option key={ver.version} value={ver.version}>
                        v{ver.version}
                        {suffix}
                      </option>
                    );
                  })}
                </select>
              </label>
            ) : null}

            {!isPinnedRoute && selectedRelease ? (
              <Link
                to={`/packages/${encodeURIComponent(pkg.name)}/${encodeURIComponent(selectedRelease.version)}`}
                className="font-mono text-agni-orange hover:text-agni-crimson underline underline-offset-2 transition"
              >
                Permanent link to v{selectedRelease.version}
              </Link>
            ) : null}
          </div>

          {selectedRelease && isZeroMajor(selectedRelease.version) ? (
            <p className="text-xs text-text-muted">
              0.x release: minor versions may introduce breaking API changes.
            </p>
          ) : null}
        </div>

        <div className="w-full min-w-0 lg:w-96 lg:shrink-0 space-y-2.5">
          {allYanked ? (
            <Card className="p-4 text-sm text-text-secondary">
              No release is available for new projects.
            </Card>
          ) : !selectedRelease ? (
            <Card className="p-4 text-sm text-text-secondary">
              No release is available for new projects.
            </Card>
          ) : selectedRelease.yanked ? (
            <Card className="p-4 text-sm text-text-secondary space-y-1.5">
              <p>Install command disabled for yanked version v{selectedRelease.version}.</p>
              {recommendedStable && recommendedStable !== selectedRelease.version ? (
                <Link
                  to={`/packages/${encodeURIComponent(pkg.name)}/${encodeURIComponent(recommendedStable)}/${activeTab}`}
                  className="inline-block text-xs font-semibold text-agni-orange underline underline-offset-2"
                >
                  Switch to recommended v{recommendedStable}
                </Link>
              ) : null}
            </Card>
          ) : needsPrereleaseConfirm ? (
            <Card className="p-4 space-y-3">
              <label className="flex items-start gap-2.5 text-xs text-text-secondary cursor-pointer select-none">
                <input
                  type="checkbox"
                  checked={prereleaseConfirmed}
                  onChange={(event) => setPrereleaseConfirmed(event.target.checked)}
                  className="mt-0.5 accent-agni-orange"
                />
                <span>
                  I understand <code className="font-mono text-text-primary">v{selectedRelease.version}</code>{" "}
                  is a prerelease version and want to install it.
                </span>
              </label>
              {canShowCopyAction ? (
                <CodeCopyBar
                  label="Run in your project directory (prerelease)"
                  command={`agni add ${pkg.name}@${selectedRelease.version}`}
                />
              ) : (
                <p className="text-xs text-text-muted">
                  Confirm prerelease selection above to enable the install command.
                </p>
              )}
            </Card>
          ) : (
            <CodeCopyBar
              label="Run in your project directory"
              command={`agni add ${pkg.name}@${selectedRelease.version}`}
            />
          )}
        </div>
      </div>

      {/* Body Grid */}
      <div className="grid gap-8 lg:grid-cols-12 min-w-0">
        {/* Main Column */}
        <div className="lg:col-span-8 min-w-0 space-y-4">
          <div className="flex flex-wrap items-center justify-between gap-3">
            <div
              role="tablist"
              aria-label="Package sections"
              className="flex flex-wrap rounded-lg border border-border-subtle bg-surface-elevated p-1 gap-1"
            >
              {PACKAGE_TABS.map((tabId, idx) => {
                const isSelected = activeTab === tabId;
                const countSuffix =
                  tabId === "versions"
                    ? ` (${sortedVersions.length})`
                    : tabId === "dependencies"
                      ? ` (${dependencies.length})`
                      : tabId === "dependents"
                        ? ` (${dependents.length})`
                        : tabId === "features" && featureEntries.length > 0
                          ? ` (${featureEntries.length})`
                          : "";
                return (
                  <button
                    key={tabId}
                    ref={(el) => {
                      tabRefs.current[idx] = el;
                    }}
                    type="button"
                    role="tab"
                    id={`tab-${tabId}`}
                    aria-selected={isSelected}
                    aria-controls={`panel-${tabId}`}
                    tabIndex={isSelected ? 0 : -1}
                    onClick={() => goToTab(tabId)}
                    onKeyDown={(event) => handleTabKeyDown(event, idx)}
                    className={`rounded-md px-3 py-1.5 text-xs font-semibold transition focus:outline-none focus:ring-2 focus:ring-agni-crimson/40 ${
                      isSelected
                        ? "bg-surface-muted text-text-primary"
                        : "text-text-secondary hover:text-text-primary"
                    }`}
                  >
                    {TAB_LABELS[tabId]}
                    {countSuffix}
                  </button>
                );
              })}
            </div>
            {isOwner ? (
              <span className="text-xs text-text-secondary">
                Owner controls enabled for @{me?.github_login}
              </span>
            ) : null}
          </div>

          <div
            role="tabpanel"
            id={`panel-${activeTab}`}
            aria-labelledby={`tab-${activeTab}`}
            className="min-w-0"
          >
            {activeTab === "overview" ? (
              <div className="space-y-4">
                {hasReadme ? (
                  <Card className="p-5 sm:p-7 min-w-0 overflow-hidden">
                    {!isPinnedRoute && readmeRelease && readmeRelease.version !== selectedRelease?.version ? (
                      <p className="mb-5 text-sm text-text-secondary">
                        README from v{readmeRelease.version}
                        {readmeRelease.yanked ? " (yanked)" : ""}.
                      </p>
                    ) : null}
                    <ReadmeView
                      markdown={readmeMd}
                      pkg={pkg}
                      version={readmeRelease?.version}
                    />
                  </Card>
                ) : (
                  <Card className="p-6 text-sm text-text-secondary">
                    No README was published for this release.
                  </Card>
                )}

                <Card className="p-5 sm:p-6 space-y-4">
                  <h2 className="font-display text-base font-bold text-text-primary">
                    Release Overview{selectedRelease ? ` (v${selectedRelease.version})` : ""}
                  </h2>
                  <dl className="space-y-2.5 text-sm">
                    <div className="flex items-center justify-between gap-2">
                      <dt className="text-text-muted">License</dt>
                      <dd className="font-mono text-xs text-text-primary">
                        {effectiveLicense || "Unspecified"}
                      </dd>
                    </div>
                    {selectedRelease ? (
                      <>
                        <div className="flex items-center justify-between gap-2">
                          <dt className="text-text-muted">Release Date</dt>
                          <dd className="text-xs text-text-secondary">
                            {formatDate(selectedRelease.published_at)}
                          </dd>
                        </div>
                        <div className="flex items-center justify-between gap-2">
                          <dt className="text-text-muted">Archive Size</dt>
                          <dd className="font-mono text-xs text-text-secondary">
                            {formatBytes(selectedRelease.size_bytes)}
                          </dd>
                        </div>
                        {selectedRelease.archive_sha256 ? (
                          <DigestCopyRow
                            label="SHA-256"
                            digest={selectedRelease.archive_sha256}
                            copiedDigest={copiedDigest}
                            onCopy={copyDigest}
                          />
                        ) : null}
                        {selectedRelease.tree_blake3 ? (
                          <DigestCopyRow
                            label="BLAKE3"
                            digest={selectedRelease.tree_blake3}
                            copiedDigest={copiedDigest}
                            onCopy={copyDigest}
                          />
                        ) : null}
                      </>
                    ) : null}
                  </dl>

                  {safeRepoUrl || safeHomepageUrl ? (
                    <div className="border-t border-border-subtle pt-4 flex flex-wrap gap-2">
                      {safeRepoUrl ? (
                        <a
                          href={safeRepoUrl}
                          target="_blank"
                          rel="noreferrer noopener"
                          className="inline-flex items-center gap-1.5 rounded-lg border border-border-subtle bg-surface px-3 py-1.5 text-xs font-medium text-text-primary hover:border-agni-orange/60 transition"
                        >
                          <span>Repository</span>
                          <ExternalLinkIcon className="h-3.5 w-3.5 text-text-muted" />
                        </a>
                      ) : null}
                      {safeHomepageUrl ? (
                        <a
                          href={safeHomepageUrl}
                          target="_blank"
                          rel="noreferrer noopener"
                          className="inline-flex items-center gap-1.5 rounded-lg border border-border-subtle bg-surface px-3 py-1.5 text-xs font-medium text-text-primary hover:border-agni-orange/60 transition"
                        >
                          <span>Homepage</span>
                          <ExternalLinkIcon className="h-3.5 w-3.5 text-text-muted" />
                        </a>
                      ) : null}
                    </div>
                  ) : null}

                  {(pkg.categories && pkg.categories.length > 0) ||
                  (pkg.keywords && pkg.keywords.length > 0) ? (
                    <div className="border-t border-border-subtle pt-4 flex flex-wrap gap-1.5">
                      {pkg.categories?.map((cat) => (
                        <Link key={`cat:${cat}`} to={`/packages?category=${encodeURIComponent(cat)}`}>
                          <Badge tone="brand">{cat}</Badge>
                        </Link>
                      ))}
                      {pkg.keywords?.map((kw) => (
                        <Link key={`kw:${kw}`} to={`/packages?q=${encodeURIComponent(kw)}`}>
                          <Badge tone="neutral">#{kw}</Badge>
                        </Link>
                      ))}
                    </div>
                  ) : null}
                </Card>
              </div>
            ) : activeTab === "docs" ? (
              <DocsPanel
                docs={docsState}
                hasReadme={hasReadme}
                readme={readmeMd}
                pkg={pkg}
                readmeVersion={readmeRelease?.version}
                readmeYanked={readmeRelease?.yanked}
              />
            ) : activeTab === "features" ? (
              <Card className="overflow-hidden min-w-0">
                {featureEntries.length === 0 ? (
                  <div className="p-8 text-center text-sm text-text-secondary">
                    No optional features declared for this release.
                  </div>
                ) : (
                  <div className="divide-y divide-border-subtle">
                    {featureEntries.map(([featureName, deps]) => {
                      const depList = Array.isArray(deps) ? deps : [];
                      return (
                      <div
                        key={featureName}
                        className="flex flex-wrap items-center justify-between gap-3 px-4 sm:px-5 py-3.5"
                      >
                        <div className="flex flex-wrap items-center gap-2 min-w-0">
                          <code className="font-mono text-sm font-semibold text-text-primary">
                            {featureName}
                          </code>
                          {featureName === "default" ? (
                            <Badge tone="brand">Default set</Badge>
                          ) : defaultFeatureSet.has(featureName) ? (
                            <Badge tone="stable">default</Badge>
                          ) : null}
                        </div>
                        <div className="flex flex-wrap items-center gap-1.5 text-xs text-text-muted">
                          {depList.length === 0 ? (
                            <span>No sub-dependencies</span>
                          ) : (
                            <>
                              <span>enables:</span>
                              {depList.map((depName) => (
                                <code
                                  key={depName}
                                  className="rounded bg-surface-muted px-1.5 py-0.5 font-mono text-[11px] text-text-secondary"
                                >
                                  {depName}
                                </code>
                              ))}
                            </>
                          )}
                        </div>
                      </div>
                      );
                    })}
                  </div>
                )}
              </Card>
            ) : activeTab === "dependencies" ? (
              <Card className="overflow-hidden min-w-0">
                {dependencies.length === 0 ? (
                  <div className="p-8 text-center text-sm text-text-secondary">
                    This package has no registry dependencies.
                  </div>
                ) : (
                  <div className="divide-y divide-border-subtle">
                    {dependencies.map((dep) => (
                      <div
                        key={`${dep.name}:${dep.package_name}`}
                        className="flex flex-wrap items-center justify-between gap-3 px-4 sm:px-5 py-3.5 hover:bg-surface-muted/30 transition"
                      >
                        <div className="min-w-0 space-y-1">
                          <div className="flex flex-wrap items-center gap-2">
                            {dep.in_registry ? (
                              <Link
                                to={`/packages/${encodeURIComponent(dep.package_name)}`}
                                className="font-mono text-sm font-semibold text-agni-orange hover:text-agni-crimson transition break-all"
                              >
                                {dep.package_name}
                              </Link>
                            ) : (
                              <span className="font-mono text-sm font-semibold text-text-primary break-all">
                                {dep.package_name}
                              </span>
                            )}
                            {dep.name !== dep.package_name ? (
                              <Badge tone="neutral">alias: {dep.name}</Badge>
                            ) : null}
                            <Badge tone="semver">{dep.req}</Badge>
                            <Badge tone={dep.default_features ? "stable" : "neutral"}>
                              {dep.default_features ? "default features" : "no-default-features"}
                            </Badge>
                          </div>
                          <div className="flex flex-wrap items-center gap-2 text-xs text-text-muted">
                            <span>registry: {dep.registry || "default"}</span>
                            {(dep.features ?? []).length > 0 ? (
                              <span className="inline-flex flex-wrap items-center gap-1.5">
                                <span>features:</span>
                                {(dep.features ?? []).map((feat) => (
                                  <code
                                    key={feat}
                                    className="rounded bg-surface-muted px-1.5 py-0.5 font-mono text-[11px] text-text-secondary"
                                  >
                                    {feat}
                                  </code>
                                ))}
                              </span>
                            ) : null}
                          </div>
                        </div>
                        {dep.in_registry ? (
                          <Link
                            to={`/packages/${encodeURIComponent(dep.package_name)}`}
                            className="text-xs font-medium text-text-secondary hover:text-text-primary transition shrink-0"
                          >
                            View package →
                          </Link>
                        ) : null}
                      </div>
                    ))}
                  </div>
                )}
              </Card>
            ) : activeTab === "dependents" ? (
              <Card className="overflow-hidden min-w-0">
                {dependents.length === 0 ? (
                  <div className="p-8 text-center text-sm text-text-secondary">
                    No other packages in this registry depend on{" "}
                    <code className="font-mono">{pkg.name}</code> yet.
                  </div>
                ) : (
                  <div className="divide-y divide-border-subtle">
                    {dependents.map((item) => (
                      <div
                        key={item.name}
                        className="flex flex-col sm:flex-row sm:items-center justify-between gap-2 px-4 sm:px-5 py-3.5 hover:bg-surface-muted/30 transition"
                      >
                        <div className="min-w-0 space-y-1">
                          <div className="flex flex-wrap items-center gap-2">
                            <Link
                              to={`/packages/${encodeURIComponent(item.name)}`}
                              className="font-mono text-sm font-semibold text-agni-orange hover:text-agni-crimson transition break-all"
                            >
                              {item.name}
                            </Link>
                            <Badge tone="semver">v{item.latest_version}</Badge>
                            <span className="font-mono text-xs text-text-muted">
                              requires {item.req}
                            </span>
                          </div>
                          {item.description ? (
                            <p className="text-xs text-text-secondary line-clamp-2">
                              {item.description}
                            </p>
                          ) : null}
                        </div>
                        <Link
                          to={`/packages/${encodeURIComponent(item.name)}`}
                          className="text-xs font-medium text-text-secondary hover:text-text-primary transition shrink-0"
                        >
                          View package →
                        </Link>
                      </div>
                    ))}
                  </div>
                )}
              </Card>
            ) : activeTab === "source" ? (
              <SourceBrowser
                packageName={pkg.name}
                version={selectedRelease}
                sourceTag={sourceTag}
                safeSourceUrl={safeSourceUrl}
                copiedDigest={copiedDigest}
                onCopyDigest={copyDigest}
              />
            ) : (
              <Card className="overflow-hidden min-w-0">
                {sortedVersions.length === 0 ? (
                  <div className="p-8 text-center text-sm text-text-secondary">
                    No versions published yet.
                  </div>
                ) : (
                  <div className="overflow-x-auto">
                    <table className="w-full text-left text-sm">
                      <thead className="border-b border-border-subtle bg-surface-muted/60 text-xs font-mono uppercase tracking-wider text-text-muted">
                        <tr>
                          <th className="px-4 py-3">Version</th>
                          <th className="px-4 py-3">Status</th>
                          <th className="px-4 py-3">SHA-256</th>
                          <th className="px-4 py-3">Size</th>
                          <th className="px-4 py-3">Published</th>
                          {isOwner ? <th className="px-4 py-3 text-right">Actions</th> : null}
                        </tr>
                      </thead>
                      <tbody className="divide-y divide-border-subtle">
                        {sortedVersions.map((ver) => {
                          const isRec = ver.version === recommendedStable && !ver.yanked;
                          const isPrev =
                            ver.version === latestPreview ||
                            (!ver.yanked && isPrerelease(ver.version));
                          return (
                            <tr
                              key={ver.version}
                              className="hover:bg-surface-muted/30 transition"
                            >
                              <td className="px-4 py-3 font-mono font-semibold text-text-primary whitespace-nowrap">
                                <Link
                                  to={`/packages/${encodeURIComponent(pkg.name)}/${encodeURIComponent(ver.version)}`}
                                  className="text-agni-orange hover:text-agni-crimson underline-offset-2 hover:underline transition"
                                >
                                  {ver.version}
                                </Link>
                              </td>
                              <td className="px-4 py-3">
                                <div className="space-y-1">
                                  <div className="flex flex-wrap items-center gap-1.5">
                                    {ver.yanked ? (
                                      <Badge tone="yanked">Yanked</Badge>
                                    ) : isPrev ? (
                                      <Badge tone="neutral">Preview</Badge>
                                    ) : (
                                      <Badge tone="stable">Stable</Badge>
                                    )}
                                    {isRec ? <Badge tone="brand">Recommended</Badge> : null}
                                  </div>
                                  {ver.yanked && ver.yanked_reason ? (
                                    <div
                                      className="text-xs text-text-muted max-w-[220px] truncate"
                                      title={ver.yanked_reason}
                                    >
                                      {ver.yanked_reason}
                                    </div>
                                  ) : null}
                                </div>
                              </td>
                              <td className="px-4 py-3 whitespace-nowrap">
                                {ver.archive_sha256 ? (
                                  <button
                                    type="button"
                                    onClick={() => void copyDigest(ver.archive_sha256, "SHA-256")}
                                    title={ver.archive_sha256}
                                    className="inline-flex items-center gap-1.5 rounded border border-border-subtle bg-surface px-2 py-0.5 font-mono text-xs text-text-secondary hover:text-text-primary transition"
                                  >
                                    <span>{ver.archive_sha256.slice(0, 12)}…</span>
                                    {copiedDigest === ver.archive_sha256 ? (
                                      <CheckIcon className="h-3 w-3 text-emerald-500" />
                                    ) : (
                                      <CopyIcon className="h-3 w-3" />
                                    )}
                                  </button>
                                ) : (
                                  <span className="font-mono text-xs text-text-muted">—</span>
                                )}
                              </td>
                              <td className="px-4 py-3 font-mono text-xs text-text-secondary whitespace-nowrap">
                                {formatBytes(ver.size_bytes)}
                              </td>
                              <td className="px-4 py-3 text-xs text-text-secondary whitespace-nowrap">
                                {formatDate(ver.published_at)}
                              </td>
                              {isOwner ? (
                                <td className="px-4 py-3 text-right whitespace-nowrap">
                                  <Button
                                    size="sm"
                                    variant={ver.yanked ? "secondary" : "danger"}
                                    onClick={() => setYankTarget(ver)}
                                  >
                                    {ver.yanked ? "Unyank" : "Yank"}
                                  </Button>
                                </td>
                              ) : null}
                            </tr>
                          );
                        })}
                      </tbody>
                    </table>
                  </div>
                )}
              </Card>
            )}
          </div>
        </div>

        {/* Sidebar */}
        <aside className="lg:col-span-4 min-w-0 space-y-5">
          <Card className="p-5 space-y-4">
            <h2 className="font-display text-base font-bold text-text-primary">Package Metadata</h2>
            <dl className="space-y-3 text-sm">
              <div className="flex items-center justify-between gap-2">
                <dt className="text-text-muted">Canonical Name</dt>
                <dd className="font-mono text-xs text-text-primary">{pkg.canonical_name}</dd>
              </div>
              <div className="flex items-center justify-between gap-2">
                <dt className="text-text-muted">License</dt>
                <dd className="font-mono text-xs text-text-primary">
                  {effectiveLicense || "Unspecified"}
                </dd>
              </div>
              {downloadsAvailable && typeof pkg.downloads === "number" ? (
                <div className="flex items-center justify-between gap-2">
                  <dt className="text-text-muted">Downloads</dt>
                  <dd className="font-mono text-xs text-text-primary">
                    {pkg.downloads.toLocaleString()}
                  </dd>
                </div>
              ) : null}
              <div className="flex items-center justify-between gap-2">
                <dt className="text-text-muted">Created</dt>
                <dd className="text-xs text-text-secondary">
                  {formatDate((isPinnedRoute ? detailData?.package.created_at : undefined) || pkg.created_at)}
                </dd>
              </div>
              <div className="flex items-center justify-between gap-2">
                <dt className="text-text-muted">Last Updated</dt>
                <dd className="text-xs text-text-secondary">
                  {formatDate((isPinnedRoute ? detailData?.package.updated_at : undefined) || pkg.updated_at)}
                </dd>
              </div>
            </dl>

            {safeRepoUrl || safeHomepageUrl ? (
              <div className="border-t border-border-subtle pt-4 flex flex-col gap-2">
                {safeRepoUrl ? (
                  <a
                    href={safeRepoUrl}
                    target="_blank"
                    rel="noreferrer noopener"
                    className="inline-flex items-center justify-between rounded-lg border border-border-subtle bg-surface px-3 py-2 text-xs font-medium text-text-primary hover:border-agni-orange/60 transition"
                  >
                    <span>Source Repository</span>
                    <ExternalLinkIcon className="h-3.5 w-3.5 text-text-muted" />
                  </a>
                ) : null}
                {safeHomepageUrl ? (
                  <a
                    href={safeHomepageUrl}
                    target="_blank"
                    rel="noreferrer noopener"
                    className="inline-flex items-center justify-between rounded-lg border border-border-subtle bg-surface px-3 py-2 text-xs font-medium text-text-primary hover:border-agni-orange/60 transition"
                  >
                    <span>Homepage</span>
                    <ExternalLinkIcon className="h-3.5 w-3.5 text-text-muted" />
                  </a>
                ) : null}
              </div>
            ) : null}
          </Card>

          <Card className="p-5 space-y-4">
            <h2 className="font-display text-base font-bold text-text-primary">Owners</h2>
            <OwnersPanel packageName={pkg.name} owners={owners} canManage={isOwner} />
          </Card>
        </aside>
      </div>

      <YankModal
        open={yankTarget !== null}
        packageName={pkg.name}
        version={yankTarget?.version ?? ""}
        currentlyYanked={yankTarget?.yanked ?? false}
        isSubmitting={yankMutation.isPending}
        onClose={() => setYankTarget(null)}
        onConfirm={handleConfirmYank}
      />
    </div>
  );
}
