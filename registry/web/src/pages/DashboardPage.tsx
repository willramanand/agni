import { useState } from "react";
import type { FormEvent } from "react";
import { Link } from "react-router-dom";
import {
  useClearPackageDeprecation,
  useCreateOrg,
  useCreateToken,
  useMe,
  useMyOrgs,
  useMyPackages,
  usePackageAuditLog,
  usePackageDetail,
  useRevokeToken,
  useSetPackageDeprecation,
  useTokens,
  useYankVersion,
} from "../api/hooks.ts";
import type { ApiTokenSummary, PackageSummary, PackageVersion, TokenScope } from "../api/types.ts";
import { OwnersPanel } from "../components/packages/OwnersPanel.tsx";
import { YankModal } from "../components/packages/YankModal.tsx";
import { Badge } from "../components/ui/Badge.tsx";
import { Button } from "../components/ui/Button.tsx";
import { Card } from "../components/ui/Card.tsx";
import { CodeCopyBar } from "../components/ui/CodeCopyBar.tsx";
import { GitHubIcon, KeyIcon, PackageIcon, PlusIcon, TerminalIcon, TrashIcon } from "../components/ui/Icons.tsx";
import { Input } from "../components/ui/Input.tsx";
import { Modal } from "../components/ui/Modal.tsx";
import { useToast } from "../context/ToastContext.tsx";
import { compareSemverDesc, formatDate, isSafeHttpsUrl } from "../lib/format.ts";

type DashboardTab = "packages" | "tokens" | "setup";

const ALL_SCOPES: { id: TokenScope; label: string; desc: string }[] = [
  { id: "publish", label: "publish", desc: "Upload new package versions" },
  { id: "yank", label: "yank", desc: "Yank or unyank published versions" },
  { id: "owner", label: "owner", desc: "Add or remove package owners" },
];

function QuickPackageManageModal({
  packageName,
  onClose,
}: {
  packageName: string | null;
  onClose: () => void;
}) {
  const { data, isLoading } = usePackageDetail(packageName ?? "");
  const yankMutation = useYankVersion(packageName ?? "");
  const { pushToast } = useToast();
  const [yankTarget, setYankTarget] = useState<PackageVersion | null>(null);

  if (!packageName) {
    return null;
  }

  const sortedVersions = data
    ? [...data.versions].sort((a, b) => compareSemverDesc(a.version, b.version))
    : [];

  return (
    <>
      <Modal
        open={Boolean(packageName)}
        onClose={onClose}
        title={`Manage ${packageName}`}
        description="Quickly yank/unyank versions or update package owners."
      >
        {isLoading || !data ? (
          <div className="py-8 text-center text-sm text-text-secondary">Loading package state...</div>
        ) : (
          <div className="space-y-5 max-h-[70vh] overflow-y-auto pr-1">
            <div>
              <h3 className="text-xs font-semibold uppercase tracking-wider text-text-muted mb-2">
                Owners
              </h3>
              <OwnersPanel packageName={data.package.name} owners={data.owners} canManage />
            </div>

            <div>
              <h3 className="text-xs font-semibold uppercase tracking-wider text-text-muted mb-2">
                Versions
              </h3>
              <div className="divide-y divide-border-subtle rounded-xl border border-border-subtle bg-surface">
                {sortedVersions.map((ver) => (
                  <div key={ver.version} className="flex items-center justify-between gap-3 px-3.5 py-2.5">
                    <div className="flex items-center gap-2">
                      <span className="font-mono text-sm font-semibold text-text-primary">
                        {ver.version}
                      </span>
                      {ver.yanked ? (
                        <Badge tone="yanked">Yanked</Badge>
                      ) : (
                        <Badge tone="stable">Stable</Badge>
                      )}
                    </div>
                    <Button
                      size="sm"
                      variant={ver.yanked ? "secondary" : "danger"}
                      onClick={() => setYankTarget(ver)}
                    >
                      {ver.yanked ? "Unyank" : "Yank"}
                    </Button>
                  </div>
                ))}
              </div>
            </div>
          </div>
        )}
      </Modal>

      <YankModal
        open={yankTarget !== null}
        packageName={packageName}
        version={yankTarget?.version ?? ""}
        currentlyYanked={yankTarget?.yanked ?? false}
        isSubmitting={yankMutation.isPending}
        onClose={() => setYankTarget(null)}
        onConfirm={(reason) => {
          if (!yankTarget) return;
          yankMutation.mutate(
            { version: yankTarget.version, yanked: !yankTarget.yanked, reason },
            {
              onSuccess: (res) => {
                pushToast(res.yanked ? `Yanked ${res.version}` : `Unyanked ${res.version}`, "success");
                setYankTarget(null);
              },
              onError: (err) => {
                pushToast("Version update failed", "error", err.message);
              },
            },
          );
        }}
      />
    </>
  );
}

function DeprecationModal({
  pkg,
  onClose,
}: {
  pkg: PackageSummary | null;
  onClose: () => void;
}) {
  const pkgName = pkg?.name ?? "";
  const setDeprecation = useSetPackageDeprecation(pkgName);
  const clearDeprecation = useClearPackageDeprecation(pkgName);
  const { pushToast } = useToast();

  const [reason, setReason] = useState(pkg?.deprecation?.reason ?? "");
  const [replacement, setReplacement] = useState(
    pkg?.deprecation?.replacement_package ?? pkg?.deprecation?.replacement ?? "",
  );
  const [migrationUrl, setMigrationUrl] = useState(pkg?.deprecation?.migration_url ?? "");
  const [urlError, setUrlError] = useState<string | null>(null);

  if (!pkg) {
    return null;
  }

  function handleSave(event: FormEvent) {
    event.preventDefault();
    const trimmedUrl = migrationUrl.trim();
    if (trimmedUrl && !isSafeHttpsUrl(trimmedUrl)) {
      setUrlError("Migration URL must be a valid https:// URL.");
      return;
    }
    setUrlError(null);
    setDeprecation.mutate(
      {
        reason: reason.trim(),
        replacement_package: replacement.trim() || null,
        migration_url: trimmedUrl || null,
      },
      {
        onSuccess: () => {
          pushToast(`Updated deprecation for ${pkgName}`, "success");
          onClose();
        },
        onError: (err) => {
          pushToast("Deprecation update failed", "error", err.message);
        },
      },
    );
  }

  function handleClear() {
    clearDeprecation.mutate(undefined, {
      onSuccess: () => {
        pushToast(`Cleared deprecation for ${pkgName}`, "info");
        onClose();
      },
      onError: (err) => {
        pushToast("Failed to clear deprecation", "error", err.message);
      },
    });
  }

  return (
    <Modal
      open={Boolean(pkg)}
      onClose={onClose}
      title={pkg.deprecation ? `Update deprecation for ${pkg.name}` : `Deprecate ${pkg.name}`}
      description="Warn downstream users about package deprecation and suggest a replacement or migration guide."
    >
      <form onSubmit={handleSave} className="space-y-4">
        <Input
          id="deprecation-reason"
          label="Reason"
          value={reason}
          onChange={(event) => setReason(event.target.value)}
          placeholder="e.g. Unmaintained; migrate to v2 replacement"
          maxLength={512}
          required
        />
        <Input
          id="deprecation-replacement"
          label="Replacement Package (Optional)"
          value={replacement}
          onChange={(event) => setReplacement(event.target.value)}
          placeholder="e.g. agni_next"
        />
        <Input
          id="deprecation-migration-url"
          label="Migration Guide URL (Optional, https:// only)"
          type="url"
          value={migrationUrl}
          onChange={(event) => {
            setMigrationUrl(event.target.value);
            if (urlError) setUrlError(null);
          }}
          placeholder="https://example.org/migration"
          error={urlError ?? undefined}
        />

        <div className="flex flex-wrap items-center justify-between gap-2 pt-2">
          <div>
            {pkg.deprecation ? (
              <Button
                type="button"
                variant="secondary"
                disabled={clearDeprecation.isPending || setDeprecation.isPending}
                onClick={handleClear}
              >
                {clearDeprecation.isPending ? "Clearing..." : "Clear Deprecation"}
              </Button>
            ) : null}
          </div>
          <div className="flex items-center gap-2">
            <Button variant="ghost" onClick={onClose}>
              Cancel
            </Button>
            <Button
              type="submit"
              variant="danger"
              disabled={setDeprecation.isPending || clearDeprecation.isPending}
            >
              {setDeprecation.isPending ? "Saving..." : "Save Deprecation"}
            </Button>
          </div>
        </div>
      </form>
    </Modal>
  );
}

function PackageAuditPanel({ packageName }: { packageName: string }) {
  const auditQuery = usePackageAuditLog(packageName, true);
  const events = auditQuery.data?.events ?? [];

  return (
    <div className="border-t border-border-subtle pt-3 space-y-2">
      <h3 className="text-xs font-semibold uppercase tracking-wider text-text-muted">
        Audit History (redacted)
      </h3>
      {auditQuery.isLoading ? (
        <p className="text-xs text-text-muted">Loading audit history...</p>
      ) : auditQuery.isError ? (
        <p className="text-xs text-text-muted">
          Could not load audit history: {auditQuery.error.message}
        </p>
      ) : events.length === 0 ? (
        <p className="text-xs text-text-muted">No audit events recorded yet.</p>
      ) : (
        <ul className="divide-y divide-border-subtle rounded-lg border border-border-subtle bg-surface text-xs">
          {events.map((entry, idx) => (
            <li key={String(entry.id ?? `${entry.action}-${entry.created_at}-${idx}`)} className="px-3 py-2 space-y-0.5">
              <div className="flex flex-wrap items-center justify-between gap-2">
                <div className="flex flex-wrap items-center gap-2">
                  <code className="font-mono font-semibold text-text-primary">{entry.action}</code>
                  <span className="font-mono text-text-secondary">@{entry.actor_login}</span>
                </div>
                <span className="text-[11px] text-text-muted">{formatDate(entry.created_at)}</span>
              </div>
              {entry.summary ? <p className="text-text-secondary">{entry.summary}</p> : null}
            </li>
          ))}
        </ul>
      )}
    </div>
  );
}

function OrganizationsSection({ enabled }: { enabled: boolean }) {
  const orgsQuery = useMyOrgs(enabled);
  const createOrg = useCreateOrg();
  const { pushToast } = useToast();
  const [slug, setSlug] = useState("");
  const [displayName, setDisplayName] = useState("");

  function handleCreateOrg(event: FormEvent) {
    event.preventDefault();
    const cleanedSlug = slug.trim().toLowerCase();
    const cleanedName = displayName.trim();
    if (!cleanedSlug || !cleanedName) {
      return;
    }
    createOrg.mutate(
      { slug: cleanedSlug, displayName: cleanedName },
      {
        onSuccess: (created) => {
          setSlug("");
          setDisplayName("");
          pushToast("Organization created", "success", created.slug);
        },
        onError: (err) => {
          pushToast("Failed to create organization", "error", err.message);
        },
      },
    );
  }

  const orgs = orgsQuery.data?.orgs ?? [];

  return (
    <section aria-labelledby="orgs-heading" className="space-y-4 border-t border-border-subtle pt-6">
      <div>
        <h2 id="orgs-heading" className="font-display text-xl font-bold text-text-primary">
          Organizations
        </h2>
        <p className="text-sm text-text-secondary">
          Manage shared package ownership across teams.
        </p>
      </div>

      <div className="grid gap-4 lg:grid-cols-12 min-w-0">
        <Card className="lg:col-span-7 p-5 min-w-0">
          {orgsQuery.isLoading ? (
            <p className="text-sm text-text-secondary">Loading organizations...</p>
          ) : orgsQuery.isError ? (
            <p className="text-sm text-text-muted">
              Organizations unavailable: {orgsQuery.error.message}
            </p>
          ) : orgs.length === 0 ? (
            <p className="text-sm text-text-secondary">
              You do not belong to any organizations yet.
            </p>
          ) : (
            <ul className="divide-y divide-border-subtle">
              {orgs.map((org) => (
                <li
                  key={org.slug}
                  className="flex flex-wrap items-center justify-between gap-2 py-2.5 first:pt-0 last:pb-0"
                >
                  <div className="min-w-0">
                    <div className="font-medium text-text-primary">{org.display_name}</div>
                    <div className="font-mono text-xs text-text-muted">{org.slug}</div>
                  </div>
                  <Badge tone={org.role === "owner" ? "brand" : "neutral"}>{org.role}</Badge>
                </li>
              ))}
            </ul>
          )}
        </Card>

        <Card className="lg:col-span-5 p-5 min-w-0">
          <form onSubmit={handleCreateOrg} className="space-y-3">
            <h3 className="font-display text-sm font-bold text-text-primary">
              Create Organization
            </h3>
            <Input
              id="org-slug"
              label="Slug"
              value={slug}
              onChange={(event) => setSlug(event.target.value)}
              placeholder="e.g. acme-labs"
              required
            />
            <Input
              id="org-display-name"
              label="Display Name"
              value={displayName}
              onChange={(event) => setDisplayName(event.target.value)}
              placeholder="e.g. Acme Labs"
              required
            />
            <Button type="submit" size="sm" disabled={createOrg.isPending || !slug.trim() || !displayName.trim()}>
              <PlusIcon className="h-3.5 w-3.5" />
              <span>{createOrg.isPending ? "Creating..." : "Create Org"}</span>
            </Button>
          </form>
        </Card>
      </div>
    </section>
  );
}

export function DashboardPage() {
  const { data: me, isLoading: meLoading } = useMe();
  const [tab, setTab] = useState<DashboardTab>("packages");

  const myPackages = useMyPackages(Boolean(me));
  const tokensQuery = useTokens(Boolean(me));
  const createToken = useCreateToken();
  const revokeToken = useRevokeToken();
  const { pushToast } = useToast();

  const [managedPkg, setManagedPkg] = useState<string | null>(null);
  const [deprecateTarget, setDeprecateTarget] = useState<PackageSummary | null>(null);
  const [expandedAuditPkg, setExpandedAuditPkg] = useState<string | null>(null);
  const [mintOpen, setMintOpen] = useState(false);
  const [tokenName, setTokenName] = useState("");
  const [tokenScopes, setTokenScopes] = useState<TokenScope[]>(["publish", "yank"]);
  const [ttlDays, setTtlDays] = useState<string>("90");
  const [mintedSecret, setMintedSecret] = useState<string | null>(null);
  const [revokeTarget, setRevokeTarget] = useState<ApiTokenSummary | null>(null);

  if (meLoading) {
    return (
      <div className="mx-auto max-w-6xl px-4 py-12 sm:px-6">
        <div className="h-48 animate-pulse rounded-2xl bg-surface-elevated border border-border-subtle" />
      </div>
    );
  }

  if (!me) {
    return (
      <div className="mx-auto max-w-2xl px-4 py-16 sm:px-6">
        <Card accent className="p-8 text-center space-y-5">
          <KeyIcon className="mx-auto h-10 w-10 text-agni-crimson" />
          <div className="space-y-2">
            <h1 className="font-display text-2xl font-bold text-text-primary">
              Publisher Portal
            </h1>
            <p className="text-sm text-text-secondary">
              Sign in with your GitHub account to manage published Agni packages, mint scoped API
              tokens, and control release ownership.
            </p>
          </div>
          <div className="pt-1">
            <a href="/auth/github/start?return_to=%2Fdashboard" className="agni-btn-chamfer px-6 py-2.5 text-sm">
              <GitHubIcon className="h-4 w-4" />
              <span>Sign in with GitHub</span>
            </a>
          </div>
        </Card>
      </div>
    );
  }

  function toggleScope(scope: TokenScope) {
    setTokenScopes((prev) =>
      prev.includes(scope) ? prev.filter((item) => item !== scope) : [...prev, scope],
    );
  }

  function handleMintSubmit(event: FormEvent) {
    event.preventDefault();
    const cleanedName = tokenName.trim();
    if (!cleanedName || tokenScopes.length === 0) {
      pushToast("Token name and at least one scope required", "error");
      return;
    }
    const parsedTtl = ttlDays === "none" ? null : Number.parseInt(ttlDays, 10);
    createToken.mutate(
      { name: cleanedName, scopes: tokenScopes, ttl_days: parsedTtl },
      {
        onSuccess: (created) => {
          setMintOpen(false);
          setTokenName("");
          setMintedSecret(created.token);
          pushToast("API token created", "success", created.token_prefix);
        },
        onError: (err) => {
          pushToast("Failed to create token", "error", err.message);
        },
      },
    );
  }

  function handleConfirmRevoke() {
    if (!revokeTarget) {
      return;
    }
    revokeToken.mutate(revokeTarget.id, {
      onSuccess: () => {
        pushToast("Token revoked", "info", revokeTarget.name);
        setRevokeTarget(null);
      },
      onError: (err) => {
        pushToast("Revoke failed", "error", err.message);
      },
    });
  }

  return (
    <div className="mx-auto max-w-6xl px-4 py-10 sm:px-6 space-y-8">
      {/* Header */}
      <div className="flex flex-col gap-4 sm:flex-row sm:items-center sm:justify-between">
        <div>
          <div className="flex items-center gap-2.5">
            <Badge tone="brand">PUBLISHER PORTAL</Badge>
            <span className="font-mono text-xs text-text-secondary">@{me.github_login}</span>
          </div>
          <h1 className="mt-2 font-display text-3xl font-bold text-text-primary">
            Welcome back, {me.display_name || me.github_login}
          </h1>
        </div>

        <div className="flex flex-wrap items-center gap-2">
          <Link to="/docs/publishing">
            <Button variant="secondary">Publishing &amp; API Docs</Button>
          </Link>
          <Button onClick={() => setMintOpen(true)}>
            <PlusIcon className="h-4 w-4" />
            <span>Mint API Token</span>
          </Button>
        </div>
      </div>

      {/* Tabs */}
      <div className="flex flex-wrap gap-2 border-b border-border-subtle pb-3" role="tablist">
        <button
          type="button"
          role="tab"
          aria-selected={tab === "packages"}
          onClick={() => setTab("packages")}
          className={`inline-flex items-center gap-2 rounded-lg px-4 py-2 text-sm font-medium transition ${
            tab === "packages"
              ? "agni-gradient-border text-text-primary"
              : "text-text-secondary hover:text-text-primary hover:bg-surface-muted"
          }`}
        >
          <PackageIcon className="h-4 w-4" />
          <span>My Packages</span>
        </button>

        <button
          type="button"
          role="tab"
          aria-selected={tab === "tokens"}
          onClick={() => setTab("tokens")}
          className={`inline-flex items-center gap-2 rounded-lg px-4 py-2 text-sm font-medium transition ${
            tab === "tokens"
              ? "agni-gradient-border text-text-primary"
              : "text-text-secondary hover:text-text-primary hover:bg-surface-muted"
          }`}
        >
          <KeyIcon className="h-4 w-4" />
          <span>API Tokens</span>
        </button>

        <button
          type="button"
          role="tab"
          aria-selected={tab === "setup"}
          onClick={() => setTab("setup")}
          className={`inline-flex items-center gap-2 rounded-lg px-4 py-2 text-sm font-medium transition ${
            tab === "setup"
              ? "agni-gradient-border text-text-primary"
              : "text-text-secondary hover:text-text-primary hover:bg-surface-muted"
          }`}
        >
          <TerminalIcon className="h-4 w-4" />
          <span>Publish Setup</span>
        </button>
      </div>

      {/* Tab 1: My Packages */}
      {tab === "packages" ? (
        <section className="space-y-4">
          {myPackages.isLoading ? (
            <div className="h-40 animate-pulse rounded-xl bg-surface-elevated border border-border-subtle" />
          ) : myPackages.isError ? (
            <Card className="p-6 text-sm text-red-600 dark:text-red-400">
              Could not load your packages: {myPackages.error.message}
            </Card>
          ) : !myPackages.data || myPackages.data.packages.length === 0 ? (
            <Card className="p-10 text-center space-y-3">
              <h2 className="font-display text-lg font-bold text-text-primary">
                No published packages yet
              </h2>
              <p className="text-sm text-text-secondary">
                Run <code className="font-mono">agni publish</code> in a package directory to ship
                your first release.
              </p>
              <div>
                <Button variant="secondary" onClick={() => setTab("setup")}>
                  View CLI Publish Setup
                </Button>
              </div>
            </Card>
          ) : (
            <div className="grid gap-4 md:grid-cols-2 min-w-0">
              {myPackages.data.packages.map((pkg: PackageSummary) => (
                <Card key={pkg.name} className="p-5 min-w-0 flex flex-col justify-between gap-4">
                  <div>
                    <div className="flex items-start justify-between gap-3">
                      <Link
                        to={`/packages/${encodeURIComponent(pkg.name)}`}
                        className="font-display text-lg font-bold text-text-primary hover:text-agni-orange transition"
                      >
                        {pkg.name}
                      </Link>
                      <div className="flex flex-wrap items-center gap-1.5">
                        {pkg.latest_version ? <Badge tone="semver">v{pkg.latest_version}</Badge> : null}
                        {pkg.deprecation ? <Badge tone="yanked">Deprecated</Badge> : null}
                        {pkg.yanked_count && pkg.yanked_count > 0 ? (
                          <Badge tone="yanked">{pkg.yanked_count} yanked</Badge>
                        ) : null}
                      </div>
                    </div>
                    <p className="mt-1.5 text-sm text-text-secondary">
                      {pkg.description || "No description"}
                    </p>
                  </div>

                  <div className="flex flex-wrap items-center justify-between gap-2 border-t border-border-subtle pt-3">
                    <span className="text-xs text-text-muted">
                      Updated {formatDate(pkg.updated_at)}
                    </span>
                    <div className="flex flex-wrap items-center gap-1.5">
                      <Link to={`/packages/${encodeURIComponent(pkg.name)}`}>
                        <Button variant="ghost" size="sm">
                          View
                        </Button>
                      </Link>
                      <Button
                        variant="ghost"
                        size="sm"
                        aria-expanded={expandedAuditPkg === pkg.name}
                        onClick={() =>
                          setExpandedAuditPkg((prev) => (prev === pkg.name ? null : pkg.name))
                        }
                      >
                        {expandedAuditPkg === pkg.name ? "Hide Audit" : "View Audit History"}
                      </Button>
                      <Button
                        variant={pkg.deprecation ? "danger" : "secondary"}
                        size="sm"
                        onClick={() => setDeprecateTarget(pkg)}
                      >
                        {pkg.deprecation ? "Deprecation" : "Deprecate"}
                      </Button>
                      <Button variant="secondary" size="sm" onClick={() => setManagedPkg(pkg.name)}>
                        Manage
                      </Button>
                    </div>
                  </div>
                  {expandedAuditPkg === pkg.name ? (
                    <PackageAuditPanel packageName={pkg.name} />
                  ) : null}
                </Card>
              ))}
            </div>
          )}

          <OrganizationsSection enabled={Boolean(me)} />
        </section>
      ) : null}

      {/* Tab 2: API Tokens */}
      {tab === "tokens" ? (
        <section className="space-y-4">
          <div className="flex items-center justify-between">
            <div>
              <h2 className="font-display text-xl font-bold text-text-primary">API Tokens</h2>
              <p className="text-sm text-text-secondary">
                Tokens are stored as SHA-256 hashes. Raw secrets are shown only once at creation.
              </p>
            </div>
            <Button variant="secondary" size="sm" onClick={() => setMintOpen(true)}>
              <PlusIcon className="h-3.5 w-3.5" />
              <span>New Token</span>
            </Button>
          </div>

          <Card className="overflow-hidden">
            {tokensQuery.isLoading ? (
              <div className="p-8 text-sm text-text-secondary">Loading tokens...</div>
            ) : tokensQuery.isError ? (
              <div className="p-6 text-sm text-red-600 dark:text-red-400">
                Could not load tokens: {tokensQuery.error.message}
              </div>
            ) : !tokensQuery.data || tokensQuery.data.tokens.length === 0 ? (
              <div className="p-10 text-center text-sm text-text-secondary">
                No API tokens minted yet. Click &ldquo;Mint API Token&rdquo; to create one for CI or
                local publishing.
              </div>
            ) : (
              <div className="overflow-x-auto">
                <table className="w-full text-left text-sm">
                  <thead className="border-b border-border-subtle bg-surface-muted/60 text-xs font-mono uppercase tracking-wider text-text-muted">
                    <tr>
                      <th className="px-4 py-3">Name</th>
                      <th className="px-4 py-3">Prefix</th>
                      <th className="px-4 py-3">Scopes</th>
                      <th className="px-4 py-3">Last Used</th>
                      <th className="px-4 py-3">Expires</th>
                      <th className="px-4 py-3">Status</th>
                      <th className="px-4 py-3 text-right">Action</th>
                    </tr>
                  </thead>
                  <tbody className="divide-y divide-border-subtle">
                    {tokensQuery.data.tokens.map((tok) => {
                      const isRevoked = tok.revoked_at !== null;
                      return (
                        <tr key={tok.id} className="hover:bg-surface-muted/30 transition">
                          <td className="px-4 py-3 font-medium text-text-primary">{tok.name}</td>
                          <td className="px-4 py-3 font-mono text-xs text-text-secondary">
                            {tok.token_prefix}…
                          </td>
                          <td className="px-4 py-3">
                            <div className="flex flex-wrap gap-1">
                              {tok.scopes.split(",").map((scope) => (
                                <Badge key={scope} tone="neutral">
                                  {scope}
                                </Badge>
                              ))}
                            </div>
                          </td>
                          <td className="px-4 py-3 text-xs text-text-secondary">
                            {formatDate(tok.last_used_at)}
                          </td>
                          <td className="px-4 py-3 text-xs text-text-secondary">
                            {tok.expires_at ? formatDate(tok.expires_at) : "Never"}
                          </td>
                          <td className="px-4 py-3">
                            {isRevoked ? (
                              <Badge tone="yanked">Revoked</Badge>
                            ) : (
                              <Badge tone="stable">Active</Badge>
                            )}
                          </td>
                          <td className="px-4 py-3 text-right">
                            {!isRevoked ? (
                              <Button
                                size="sm"
                                variant="danger"
                                onClick={() => setRevokeTarget(tok)}
                              >
                                <TrashIcon className="h-3.5 w-3.5" />
                                <span>Revoke</span>
                              </Button>
                            ) : null}
                          </td>
                        </tr>
                      );
                    })}
                  </tbody>
                </table>
              </div>
            )}
          </Card>
        </section>
      ) : null}

      {/* Tab 3: Publish Setup */}
      {tab === "setup" ? (
        <section className="grid gap-5 md:grid-cols-2 min-w-0">
          <Card className="p-5 sm:p-6 min-w-0 space-y-4">
            <h2 className="font-display text-lg font-bold text-text-primary">
              1. Authenticate local CLI
            </h2>
            <p className="text-sm text-text-secondary">
              Use your browser or sign in from a second device. In CI, supply a scoped
              <code className="font-mono"> AGNI_REGISTRY_TOKEN</code> from your secret store.
            </p>
            <CodeCopyBar label="Sign in with a browser" command="agni login" />
            <CodeCopyBar label="Sign in from another device" command="agni login --device" />
          </Card>

          <Card className="p-5 sm:p-6 min-w-0 space-y-4">
            <h2 className="font-display text-lg font-bold text-text-primary">
              2. Publish &amp; manage releases
            </h2>
            <p className="text-sm text-text-secondary">
              From the directory containing <code className="font-mono">agni.toml</code>,
              check the package contents and version before uploading.
            </p>
            <CodeCopyBar label="Preview package contents" command="agni publish --dry-run" />
            <CodeCopyBar label="Publish package" command="agni publish" />
            <CodeCopyBar label="Review withdrawal and restore options" command="agni yank --help" />
          </Card>
        </section>
      ) : null}

      {/* Mint Token Modal */}
      <Modal
        open={mintOpen}
        onClose={() => setMintOpen(false)}
        title="Mint Scoped API Token"
        description="Choose minimal scopes and an expiration window for this credential."
      >
        <form onSubmit={handleMintSubmit} className="space-y-4">
          <Input
            id="token-name"
            label="Token Name"
            value={tokenName}
            onChange={(event) => setTokenName(event.target.value)}
            placeholder="e.g. GitHub Actions Release"
            required
          />

          <div className="space-y-2">
            <span className="block text-xs font-semibold uppercase tracking-wider text-text-secondary">
              Scopes
            </span>
            <div className="space-y-2">
              {ALL_SCOPES.map((item) => {
                const checked = tokenScopes.includes(item.id);
                return (
                  <label
                    key={item.id}
                    className="flex items-start gap-2.5 rounded-lg border border-border-subtle bg-surface p-2.5 cursor-pointer hover:border-agni-orange/50"
                  >
                    <input
                      type="checkbox"
                      checked={checked}
                      onChange={() => toggleScope(item.id)}
                      className="mt-0.5 accent-agni-orange"
                    />
                    <div>
                      <div className="font-mono text-xs font-semibold text-text-primary">
                        {item.label}
                      </div>
                      <div className="text-xs text-text-secondary">{item.desc}</div>
                    </div>
                  </label>
                );
              })}
            </div>
          </div>

          <div className="space-y-1.5">
            <label
              htmlFor="token-expiry"
              className="block text-xs font-semibold uppercase tracking-wider text-text-secondary"
            >
              Expiration
            </label>
            <select
              id="token-expiry"
              value={ttlDays}
              onChange={(event) => setTtlDays(event.target.value)}
              className="w-full rounded-lg border border-border-subtle bg-surface px-3 py-2 text-sm text-text-primary focus:border-agni-orange focus:outline-none"
            >
              <option value="30">30 days</option>
              <option value="90">90 days (Recommended)</option>
              <option value="365">365 days</option>
              <option value="none">No expiration</option>
            </select>
          </div>

          <div className="flex justify-end gap-2 pt-2">
            <Button variant="ghost" onClick={() => setMintOpen(false)}>
              Cancel
            </Button>
            <Button type="submit" disabled={createToken.isPending}>
              {createToken.isPending ? "Creating..." : "Create Token"}
            </Button>
          </div>
        </form>
      </Modal>

      {/* One-time Token Copy Modal */}
      <Modal
        open={mintedSecret !== null}
        onClose={() => setMintedSecret(null)}
        title="Copy Your New Token"
        description="Store this secret safely now. It cannot be displayed again after you close this modal."
      >
        <div className="space-y-4">
          {mintedSecret ? <CodeCopyBar command={mintedSecret} promptPrefix="" /> : null}
          <div className="flex justify-end">
            <Button onClick={() => setMintedSecret(null)}>Done</Button>
          </div>
        </div>
      </Modal>

      {/* Revoke Confirmation Modal */}
      <Modal
        open={revokeTarget !== null}
        onClose={() => setRevokeTarget(null)}
        title={`Revoke token "${revokeTarget?.name ?? ""}"?`}
        description="Any CLI session or CI pipeline using this token will immediately stop working."
      >
        <div className="flex justify-end gap-2 pt-2">
          <Button variant="ghost" onClick={() => setRevokeTarget(null)}>
            Cancel
          </Button>
          <Button
            variant="danger"
            disabled={revokeToken.isPending}
            onClick={handleConfirmRevoke}
          >
            {revokeToken.isPending ? "Revoking..." : "Confirm Revoke"}
          </Button>
        </div>
      </Modal>

      {/* Quick Package Management Modal */}
      <QuickPackageManageModal packageName={managedPkg} onClose={() => setManagedPkg(null)} />

      {/* Deprecation Modal */}
      <DeprecationModal
        key={deprecateTarget?.name ?? "none"}
        pkg={deprecateTarget}
        onClose={() => setDeprecateTarget(null)}
      />
    </div>
  );
}
