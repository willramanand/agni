import { useEffect, useState } from "react";
import { useCopyFeedback } from "../lib/useCopyFeedback";
import { Link, useParams } from "react-router-dom";
import { useMe, usePackageDetail, useYankVersion } from "../api/hooks.ts";
import type { PackageVersion } from "../api/types.ts";
import { OwnersPanel } from "../components/packages/OwnersPanel.tsx";
import { ReadmeView } from "../components/packages/ReadmeView.tsx";
import { YankModal } from "../components/packages/YankModal.tsx";
import { Badge } from "../components/ui/Badge.tsx";
import { Button } from "../components/ui/Button.tsx";
import { Card } from "../components/ui/Card.tsx";
import { CodeCopyBar } from "../components/ui/CodeCopyBar.tsx";
import { CheckIcon, CopyIcon, ExternalLinkIcon, PackageIcon } from "../components/ui/Icons.tsx";
import { useToast } from "../context/ToastContext.tsx";
import { compareSemverDesc, formatBytes, formatDate, isSafeHttpUrl } from "../lib/format.ts";

export function PackageDetailPage() {
  const { name = "" } = useParams<{ name: string }>();
  const { data: me } = useMe();
  const { data, isLoading, isError, error } = usePackageDetail(name);
  const yankMutation = useYankVersion(name);
  const { pushToast } = useToast();

  const [yankTarget, setYankTarget] = useState<PackageVersion | null>(null);
  const [copiedSha, setCopiedSha] = useCopyFeedback<string | null>(null, 1600);
  const [selectedTab, setSelectedTab] = useState<"readme" | "versions" | "dependencies" | "dependents" | null>(null);

  useEffect(() => {
    setSelectedTab(null);
  }, [name]);

  async function copyDigest(sha: string) {
    try {
      if (navigator.clipboard && typeof navigator.clipboard.writeText === "function") {
        await navigator.clipboard.writeText(sha);
      }
      setCopiedSha(sha);
      pushToast("SHA-256 copied", "success", sha);
    } catch {
      pushToast("Copy failed", "error");
    }
  }

  if (isLoading) {
    return (
      <div className="mx-auto max-w-6xl px-4 py-12 sm:px-6 space-y-6">
        <div className="h-28 animate-pulse rounded-xl bg-surface-elevated border border-border-subtle" />
        <div className="h-64 animate-pulse rounded-xl bg-surface-elevated border border-border-subtle" />
      </div>
    );
  }

  if (isError) {
    if (error.status === 404) {
      return (
        <div className="mx-auto max-w-3xl px-4 py-16 text-center sm:px-6">
          <Card className="p-10 space-y-4">
            <h1 className="font-display text-2xl font-bold text-text-primary">Package not found</h1>
            <p className="text-sm text-text-secondary">
              No package named <code className="font-mono text-text-primary">{name}</code> exists in
              this registry.
            </p>
            <div className="pt-2">
              <Link to="/packages">
                <Button variant="secondary">Back to Directory</Button>
              </Link>
            </div>
          </Card>
        </div>
      );
    }
    return (
      <div className="mx-auto max-w-6xl px-4 py-12 sm:px-6">
        <Card className="p-6 text-sm text-red-600 dark:text-red-400">
          Failed to load package details: {error.message}
        </Card>
      </div>
    );
  }

  if (!data) {
    return null;
  }

  const sortedVersions = [...data.versions].sort((a, b) => compareSemverDesc(a.version, b.version));
  const latestActive = sortedVersions.find((item) => !item.yanked);
  // The registry updates the package README on publish, even for a backport or later withdrawal.
  const readmeRelease = data.versions.reduce<PackageVersion | undefined>(
    (last, item) => !last || item.published_at > last.published_at ? item : last, undefined,
  );
  const allYanked = sortedVersions.length > 0 && sortedVersions.every((item) => item.yanked);
  const isOwner = Boolean(me && data.owners.includes(me.github_login));
  const hasReadme = Boolean(data.package.readme_md && data.package.readme_md.trim().length > 0);
  const dependencies = data.dependencies ?? [];
  const dependents = data.dependents ?? [];
  const activeTab: "readme" | "versions" | "dependencies" | "dependents" =
    selectedTab ?? (hasReadme ? "readme" : "versions");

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

  return (
    <div className="mx-auto max-w-6xl px-4 py-10 sm:px-6 space-y-8">
      {/* Breadcrumb */}
      <nav aria-label="Breadcrumb" className="text-xs font-mono text-text-muted flex items-center gap-2">
        <Link to="/packages" className="hover:text-text-primary transition">
          packages
        </Link>
        <span>/</span>
        <span className="text-text-primary">{data.package.name}</span>
      </nav>

      {/* Header */}
      <div className="flex flex-col gap-6 lg:flex-row lg:items-start lg:justify-between min-w-0">
        <div className="space-y-3 max-w-2xl min-w-0">
          <div className="flex flex-wrap items-center gap-3 min-w-0">
            <PackageIcon className="h-7 w-7 shrink-0 text-agni-orange" />
            <h1 className="font-display text-2xl sm:text-3xl font-bold tracking-tight text-text-primary break-words min-w-0">
              {data.package.name}
            </h1>
            {latestActive ? <Badge tone="semver">v{latestActive.version}</Badge> : null}
            {data.package.official ? <Badge tone="brand">Official</Badge> : null}
            {sortedVersions.length > 0 ? (
              allYanked ? (
                <Badge tone="yanked">All Versions Yanked</Badge>
              ) : latestActive?.version.includes("-") ? (
                <Badge tone="neutral">Prerelease</Badge>
              ) : (
                <Badge tone="stable">Stable</Badge>
              )
            ) : null}
            {isOwner ? <Badge tone="brand">Owner</Badge> : null}
          </div>

          <p className="text-base text-text-secondary">
            {data.package.description || "No description provided by the package author."}
          </p>
        </div>

        <div className="w-full min-w-0 lg:w-96 lg:shrink-0">
          {latestActive ? (
            <CodeCopyBar
              label="Run in your project directory"
              command={`agni add ${data.package.name}@${latestActive.version}`}
            />
          ) : (
            <p className="text-sm text-text-secondary">No release is available for new projects.</p>
          )}
        </div>
      </div>

      {/* Body Grid */}
      <div className="grid gap-8 lg:grid-cols-12 min-w-0">
        {/* Main Column: README / Versions */}
        <div className="lg:col-span-8 min-w-0 space-y-4">
          <div className="flex flex-wrap items-center justify-between gap-3">
            <div className="flex flex-wrap rounded-lg border border-border-subtle bg-surface-elevated p-1 gap-1">
              {hasReadme ? (
                <button
                  type="button"
                  onClick={() => setSelectedTab("readme")}
                  className={`rounded-md px-3 py-1.5 text-xs font-semibold transition ${
                    activeTab === "readme"
                      ? "bg-surface-muted text-text-primary"
                      : "text-text-secondary hover:text-text-primary"
                  }`}
                >
                  README
                </button>
              ) : null}
              <button
                type="button"
                onClick={() => setSelectedTab("versions")}
                className={`rounded-md px-3 py-1.5 text-xs font-semibold transition ${
                  activeTab === "versions"
                    ? "bg-surface-muted text-text-primary"
                    : "text-text-secondary hover:text-text-primary"
                }`}
              >
                Versions ({sortedVersions.length})
              </button>
              <button
                type="button"
                onClick={() => setSelectedTab("dependencies")}
                className={`rounded-md px-3 py-1.5 text-xs font-semibold transition ${
                  activeTab === "dependencies"
                    ? "bg-surface-muted text-text-primary"
                    : "text-text-secondary hover:text-text-primary"
                }`}
              >
                Dependencies ({dependencies.length})
              </button>
              <button
                type="button"
                onClick={() => setSelectedTab("dependents")}
                className={`rounded-md px-3 py-1.5 text-xs font-semibold transition ${
                  activeTab === "dependents"
                    ? "bg-surface-muted text-text-primary"
                    : "text-text-secondary hover:text-text-primary"
                }`}
              >
                Dependents ({dependents.length})
              </button>
            </div>
            {isOwner ? (
              <span className="text-xs text-text-secondary">
                Owner controls enabled for @{me?.github_login}
              </span>
            ) : null}
          </div>

          {activeTab === "readme" && hasReadme ? (
            <Card className="p-5 sm:p-7 min-w-0 overflow-hidden">
              {readmeRelease && readmeRelease.version !== latestActive?.version ? (
                <p className="mb-5 text-sm text-text-secondary">
                  README from v{readmeRelease.version}{readmeRelease.yanked ? " (yanked)" : ""}.
                </p>
              ) : null}
              <ReadmeView
                markdown={data.package.readme_md ?? ""}
                pkg={data.package}
                version={readmeRelease?.version}
              />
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
                            <Badge tone="neutral">as {dep.name}</Badge>
                          ) : null}
                          <Badge tone="semver">{dep.req}</Badge>
                          {!dep.default_features ? (
                            <Badge tone="neutral">no-default-features</Badge>
                          ) : null}
                        </div>
                        {dep.features.length > 0 ? (
                          <div className="flex flex-wrap items-center gap-1.5 text-xs text-text-muted">
                            <span>features:</span>
                            {dep.features.map((feat) => (
                              <code
                                key={feat}
                                className="rounded bg-surface-muted px-1.5 py-0.5 font-mono text-[11px] text-text-secondary"
                              >
                                {feat}
                              </code>
                            ))}
                          </div>
                        ) : null}
                      </div>
                      {dep.in_registry ? (
                        <Link
                          to={`/packages/${encodeURIComponent(dep.package_name)}`}
                          className="text-xs font-medium text-text-secondary hover:text-text-primary transition shrink-0"
                        >
                          View package →
                        </Link>
                      ) : dep.registry ? (
                        <span className="font-mono text-xs text-text-muted truncate max-w-[200px]">
                          {dep.registry}
                        </span>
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
                  No other packages in this registry depend on <code className="font-mono">{data.package.name}</code> yet.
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
                    {sortedVersions.map((ver) => (
                      <tr key={ver.version} className="hover:bg-surface-muted/30 transition">
                        <td className="px-4 py-3 font-mono font-semibold text-text-primary whitespace-nowrap">
                          {ver.version}
                        </td>
                        <td className="px-4 py-3">
                          <div className="space-y-1">
                            {ver.yanked ? (
                              <Badge tone="yanked">Yanked</Badge>
                            ) : ver.version.includes("-") ? (
                              <Badge tone="neutral">Prerelease</Badge>
                            ) : (
                              <Badge tone="stable">Stable</Badge>
                            )}
                            {ver.yanked && ver.yanked_reason ? (
                              <div className="text-xs text-text-muted max-w-[200px] truncate" title={ver.yanked_reason}>
                                {ver.yanked_reason}
                              </div>
                            ) : null}
                          </div>
                        </td>
                        <td className="px-4 py-3 whitespace-nowrap">
                          <button
                            type="button"
                            onClick={() => void copyDigest(ver.archive_sha256)}
                            title={ver.archive_sha256}
                            className="inline-flex items-center gap-1.5 rounded border border-border-subtle bg-surface px-2 py-0.5 font-mono text-xs text-text-secondary hover:text-text-primary transition"
                          >
                            <span>{ver.archive_sha256.slice(0, 12)}…</span>
                            {copiedSha === ver.archive_sha256 ? (
                              <CheckIcon className="h-3 w-3 text-emerald-500" />
                            ) : (
                              <CopyIcon className="h-3 w-3" />
                            )}
                          </button>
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
                    ))}
                  </tbody>
                </table>
              </div>
            )}
            </Card>
          )}
        </div>

        {/* Sidebar */}
        <aside className="lg:col-span-4 min-w-0 space-y-5">
          <Card className="p-5 space-y-4">
            <h2 className="font-display text-base font-bold text-text-primary">Package Metadata</h2>
            <dl className="space-y-3 text-sm">
              <div className="flex items-center justify-between gap-2">
                <dt className="text-text-muted">Canonical Name</dt>
                <dd className="font-mono text-xs text-text-primary">
                  {data.package.canonical_name}
                </dd>
              </div>
              <div className="flex items-center justify-between gap-2">
                <dt className="text-text-muted">License</dt>
                <dd className="font-mono text-xs text-text-primary">
                  {data.package.license || "Unspecified"}
                </dd>
              </div>
              {typeof data.package.downloads === "number" ? (
                <div className="flex items-center justify-between gap-2">
                  <dt className="text-text-muted">Downloads</dt>
                  <dd className="font-mono text-xs text-text-primary">
                    {data.package.downloads.toLocaleString()}
                  </dd>
                </div>
              ) : null}
              <div className="flex items-center justify-between gap-2">
                <dt className="text-text-muted">Created</dt>
                <dd className="text-xs text-text-secondary">{formatDate(data.package.created_at)}</dd>
              </div>
              <div className="flex items-center justify-between gap-2">
                <dt className="text-text-muted">Last Updated</dt>
                <dd className="text-xs text-text-secondary">{formatDate(data.package.updated_at)}</dd>
              </div>
            </dl>

            {(isSafeHttpUrl(data.package.repository) || isSafeHttpUrl(data.package.homepage)) ? (
              <div className="border-t border-border-subtle pt-4 flex flex-col gap-2">
                {isSafeHttpUrl(data.package.repository) ? (
                  <a
                    href={data.package.repository}
                    target="_blank"
                    rel="noreferrer"
                    className="inline-flex items-center justify-between rounded-lg border border-border-subtle bg-surface px-3 py-2 text-xs font-medium text-text-primary hover:border-agni-orange/60 transition"
                  >
                    <span>Source Repository</span>
                    <ExternalLinkIcon className="h-3.5 w-3.5 text-text-muted" />
                  </a>
                ) : null}
                {isSafeHttpUrl(data.package.homepage) ? (
                  <a
                    href={data.package.homepage}
                    target="_blank"
                    rel="noreferrer"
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
            <OwnersPanel packageName={data.package.name} owners={data.owners} canManage={isOwner} />
          </Card>
        </aside>
      </div>

      <YankModal
        open={yankTarget !== null}
        packageName={data.package.name}
        version={yankTarget?.version ?? ""}
        currentlyYanked={yankTarget?.yanked ?? false}
        isSubmitting={yankMutation.isPending}
        onClose={() => setYankTarget(null)}
        onConfirm={handleConfirmYank}
      />
    </div>
  );
}
