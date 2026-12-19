import { Link } from "react-router-dom";
import { Badge } from "../components/ui/Badge.tsx";
import { Button } from "../components/ui/Button.tsx";
import { Card } from "../components/ui/Card.tsx";
import { CodeCopyBar } from "../components/ui/CodeCopyBar.tsx";

interface EndpointSpec {
  method: "GET" | "POST" | "PUT" | "DELETE";
  path: string;
  auth: string;
  caching: string;
  notes: string;
}

const API_ENDPOINTS: EndpointSpec[] = [
  {
    method: "GET",
    path: "/api/v1/packages",
    auth: "Public",
    caching: "Short public cache",
    notes: "Search & directory. Query: q, sort (recent|name|downloads), category, official, limit, offset.",
  },
  {
    method: "GET",
    path: "/api/v1/packages/:name",
    auth: "Public",
    caching: "Short public cache",
    notes: "Package metadata, owners, versions, recommended stable, deprecation, advisories, docs state.",
  },
  {
    method: "GET",
    path: "/api/v1/packages/:name/versions/:version",
    auth: "Public",
    caching: "Short public cache",
    notes: "Pinned version details, checksums, features, dependencies, dependents, README.",
  },
  {
    method: "GET",
    path: "/api/v1/packages/:name/versions/:version/source",
    auth: "Public",
    caching: "Public / ETag",
    notes: "Lists archive source files ({ path, size_bytes, is_binary }) with archive_sha256.",
  },
  {
    method: "GET",
    path: "/api/v1/packages/:name/versions/:version/source/*",
    auth: "Public",
    caching: "Public / ETag",
    notes: "Reads a single UTF-8 archive file. Binary files return is_binary: true; oversized files truncate.",
  },
  {
    method: "GET",
    path: "/api/v1/packages/:name/:version/download",
    auth: "Public",
    caching: "no-store (302)",
    notes: "Redirects to immutable content-addressed archive storage.",
  },
  {
    method: "PUT",
    path: "/api/v1/packages/:name/:version",
    auth: "Bearer (publish)",
    caching: "no-store",
    notes: "Publishes a validated, immutable release tarball.",
  },
  {
    method: "POST",
    path: "/api/v1/packages/:name/:version/yank",
    auth: "Session / Bearer (yank)",
    caching: "no-store",
    notes: "Yanks a published version with optional reason. Paired with /unyank.",
  },
  {
    method: "PUT",
    path: "/api/v1/packages/:name/deprecation",
    auth: "Session / Bearer (owner)",
    caching: "no-store",
    notes: "Marks package deprecated ({ reason, replacement_package, migration_url }). DELETE clears it.",
  },
  {
    method: "GET",
    path: "/api/v1/packages/:name/audit",
    auth: "Session / Owner",
    caching: "no-store",
    notes: "Returns redacted package lifecycle audit history (action, actor_login, summary, created_at).",
  },
  {
    method: "GET",
    path: "/api/v1/packages/:name/owners",
    auth: "Public",
    caching: "no-store",
    notes: "Lists package owners. POST/DELETE require owner auth; last owner cannot be removed.",
  },
  {
    method: "POST",
    path: "/api/v1/packages/:name/invitations",
    auth: "Session / Bearer (owner)",
    caching: "no-store",
    notes: "Creates an owner invitation for a GitHub login. GET lists pending invitations.",
  },
  {
    method: "POST",
    path: "/api/v1/packages/:name/transfer",
    auth: "Session / Bearer (owner)",
    caching: "no-store",
    notes: "Transfers ownership to another GitHub login while enforcing last-owner protection.",
  },
  {
    method: "GET",
    path: "/api/v1/orgs",
    auth: "Session",
    caching: "no-store",
    notes: "Lists caller's organizations and roles. POST creates a new organization.",
  },
  {
    method: "GET",
    path: "/api/v1/tokens",
    auth: "Session",
    caching: "no-store",
    notes: "Lists API token metadata (SHA-256 hashed). POST mints a one-time secret; DELETE revokes.",
  },
];

const DOC_STATES: { state: string; meaning: string }[] = [
  { state: "ready", meaning: "Generated API documentation built successfully and served over validated HTTPS." },
  { state: "pending", meaning: "Build job is queued after publish and has not started yet." },
  { state: "building", meaning: "Automated documentation pipeline is currently running." },
  { state: "failed", meaning: "Doc build failed; inspect the error output on the Docs tab. README remains visible." },
  { state: "unsupported", meaning: "Package target does not support automated doc generation." },
  { state: "not_built", meaning: "No automated documentation artifact has been generated for this release." },
];

const METHOD_CLASSES: Record<EndpointSpec["method"], string> = {
  GET: "border-emerald-500/35 bg-emerald-500/10 text-emerald-700 dark:text-emerald-300",
  POST: "border-sky-500/35 bg-sky-500/10 text-sky-700 dark:text-sky-300",
  PUT: "border-amber-500/35 bg-amber-500/10 text-amber-800 dark:text-amber-300",
  DELETE: "border-red-500/35 bg-red-500/10 text-red-700 dark:text-red-300",
};

export function PublishingDocsPage() {
  return (
    <div className="mx-auto max-w-6xl px-4 py-10 sm:px-6 space-y-10">
      <div className="flex flex-col gap-4 sm:flex-row sm:items-end sm:justify-between">
        <div className="space-y-2 max-w-3xl">
          <Badge tone="brand">DOCUMENTATION</Badge>
          <h1 className="font-display text-3xl sm:text-4xl font-bold tracking-tight text-text-primary">
            Publishing &amp; Registry API Docs
          </h1>
          <p className="text-sm sm:text-base text-text-secondary">
            Reference for publishing packages to the Agni Registry, managing package lifecycle, and
            integrating with the HTTP API.
          </p>
        </div>
        <div className="flex flex-wrap gap-2">
          <Link to="/dashboard">
            <Button variant="secondary" size="sm">
              Publisher Portal
            </Button>
          </Link>
          <Link to="/packages">
            <Button variant="ghost" size="sm">
              Browse Packages
            </Button>
          </Link>
        </div>
      </div>

      {/* API Contract */}
      <section aria-labelledby="api-endpoints-heading" className="space-y-4">
        <div className="space-y-1">
          <h2 id="api-endpoints-heading" className="font-display text-2xl font-bold text-text-primary">
            HTTP API Endpoints
          </h2>
          <p className="text-sm text-text-secondary">
            All mutating cookie-authenticated requests require the{" "}
            <code className="font-mono text-text-primary">x-csrf-token</code> header matching the{" "}
            <code className="font-mono text-text-primary">agni_csrf</code> cookie. Token-authenticated
            clients pass <code className="font-mono text-text-primary">Authorization: Bearer &lt;token&gt;</code>.
          </p>
        </div>

        <Card className="overflow-hidden">
          <div className="overflow-x-auto">
            <table className="w-full text-left text-sm">
              <thead className="border-b border-border-subtle bg-surface-muted/60 text-xs font-mono uppercase tracking-wider text-text-muted">
                <tr>
                  <th className="px-4 py-3">Method</th>
                  <th className="px-4 py-3">Path</th>
                  <th className="px-4 py-3">Auth</th>
                  <th className="px-4 py-3">Caching</th>
                  <th className="px-4 py-3">Notes</th>
                </tr>
              </thead>
              <tbody className="divide-y divide-border-subtle">
                {API_ENDPOINTS.map((ep) => (
                  <tr key={`${ep.method}:${ep.path}`} className="align-top hover:bg-surface-muted/30 transition">
                    <td className="px-4 py-3 whitespace-nowrap">
                      <span
                        className={`inline-flex items-center rounded border px-2 py-0.5 font-mono text-[11px] font-semibold ${METHOD_CLASSES[ep.method]}`}
                      >
                        {ep.method}
                      </span>
                    </td>
                    <td className="px-4 py-3 font-mono text-xs text-text-primary whitespace-nowrap">
                      {ep.path}
                    </td>
                    <td className="px-4 py-3 text-xs text-text-secondary whitespace-nowrap">
                      {ep.auth}
                    </td>
                    <td className="px-4 py-3 text-xs text-text-secondary whitespace-nowrap">
                      {ep.caching}
                    </td>
                    <td className="px-4 py-3 text-xs text-text-secondary min-w-[240px]">
                      {ep.notes}
                    </td>
                  </tr>
                ))}
              </tbody>
            </table>
          </div>
        </Card>

        <div className="grid gap-4 md:grid-cols-3">
          <Card className="p-5 space-y-2">
            <h3 className="font-display text-sm font-bold text-text-primary">Pagination</h3>
            <p className="text-xs text-text-secondary">
              Directory queries accept <code className="font-mono">limit</code> (default 24) and{" "}
              <code className="font-mono">offset</code> (default 0). Responses include{" "}
              <code className="font-mono">total</code>, <code className="font-mono">limit</code>, and{" "}
              <code className="font-mono">offset</code> for deterministic paging.
            </p>
          </Card>

          <Card className="p-5 space-y-2">
            <h3 className="font-display text-sm font-bold text-text-primary">Rate Limits</h3>
            <p className="text-xs text-text-secondary">
              Mutating endpoints enforce per-user and per-IP rolling rate limits (for example,
              deprecation and publish operations). Exceeded limits return HTTP{" "}
              <code className="font-mono">429 Too Many Requests</code> with a JSON error payload.
            </p>
          </Card>

          <Card className="p-5 space-y-2">
            <h3 className="font-display text-sm font-bold text-text-primary">Caching</h3>
            <p className="text-xs text-text-secondary">
              Authenticated, mutating, audit, and download redirect endpoints return{" "}
              <code className="font-mono">Cache-Control: no-store</code>. Published archive blobs
              are content-addressed and immutable.
            </p>
          </Card>
        </div>

        <Card className="p-5 space-y-3">
          <h3 className="font-display text-sm font-bold text-text-primary">Error Body Format</h3>
          <p className="text-xs text-text-secondary">
            Non-2xx API responses return structured JSON with a stable machine-readable{" "}
            <code className="font-mono">error</code> code and a human-readable{" "}
            <code className="font-mono">message</code>:
          </p>
          <pre className="overflow-x-auto rounded-lg border border-border-subtle bg-surface p-3 font-mono text-xs text-text-primary">
{`{
  "error": "forbidden",
  "message": "User 'alice' is not an owner of 'example_pkg'"
}`}
          </pre>
        </Card>
      </section>

      {/* Publisher Guide */}
      <section aria-labelledby="publisher-guide-heading" className="space-y-4">
        <h2 id="publisher-guide-heading" className="font-display text-2xl font-bold text-text-primary">
          Publisher Guide
        </h2>

        <div className="grid gap-5 md:grid-cols-2">
          <Card className="p-5 sm:p-6 space-y-3">
            <h3 className="font-display text-lg font-bold text-text-primary">
              1. Local Validation
            </h3>
            <p className="text-sm text-text-secondary">
              Before uploading, verify your <code className="font-mono">agni.toml</code> metadata
              (name, SemVer 2.0.0 version, license, repository URL, description), inspect the files
              packaged in the archive, and ensure no path or local dev dependencies leak into the
              published manifest.
            </p>
            <CodeCopyBar label="Dry-run validation" command="agni publish --dry-run" />
          </Card>

          <Card className="p-5 sm:p-6 space-y-3">
            <h3 className="font-display text-lg font-bold text-text-primary">
              2. Publishing with agni publish
            </h3>
            <p className="text-sm text-text-secondary">
              Authenticate locally with GitHub or supply a scoped{" "}
              <code className="font-mono">AGNI_REGISTRY_TOKEN</code> (minimal{" "}
              <code className="font-mono">publish</code> scope) in CI. Published versions are
              permanently immutable and verified by SHA-256 and BLAKE3 checksums.
            </p>
            <CodeCopyBar label="Authenticate CLI" command="agni login" />
            <CodeCopyBar label="Publish release" command="agni publish" />
          </Card>
        </div>

        <Card className="p-5 sm:p-6 space-y-3">
          <h3 className="font-display text-lg font-bold text-text-primary">
            3. Deprecation vs Yank vs Deletion
          </h3>
          <div className="grid gap-4 sm:grid-cols-3 text-sm">
            <div className="rounded-lg border border-border-subtle bg-surface p-4 space-y-1.5">
              <Badge tone="brand">Deprecation</Badge>
              <p className="text-xs text-text-secondary">
                Package-level signal for unmaintained or superseded projects. Displays a warning
                banner with optional replacement package and HTTPS migration guide. Existing builds
                keep resolving.
              </p>
            </div>
            <div className="rounded-lg border border-border-subtle bg-surface p-4 space-y-1.5">
              <Badge tone="yanked">Yank</Badge>
              <p className="text-xs text-text-secondary">
                Version-level withdrawal that hides a broken release from new dependency resolution
                and disables copy-install commands while keeping locked builds reproducible.
                Reversible with unyank.
              </p>
            </div>
            <div className="rounded-lg border border-border-subtle bg-surface p-4 space-y-1.5">
              <Badge tone="neutral">Deletion</Badge>
              <p className="text-xs text-text-secondary">
                Normal version deletion is disallowed to guarantee supply-chain integrity and
                lockfile reproducibility. Hard removal is reserved strictly for legal takedowns or
                critical security incidents handled by registry operators.
              </p>
            </div>
          </div>
        </Card>

        <Card className="p-5 sm:p-6 space-y-3">
          <h3 className="font-display text-lg font-bold text-text-primary">
            4. Automated Docs States
          </h3>
          <p className="text-sm text-text-secondary">
            Each published version exposes a <code className="font-mono">docs.state</code> status
            shown on the package Docs tab:
          </p>
          <dl className="grid gap-2.5 sm:grid-cols-2 text-xs">
            {DOC_STATES.map((item) => (
              <div
                key={item.state}
                className="rounded-lg border border-border-subtle bg-surface p-3 space-y-1"
              >
                <dt className="font-mono font-semibold text-text-primary">{item.state}</dt>
                <dd className="text-text-secondary">{item.meaning}</dd>
              </div>
            ))}
          </dl>
        </Card>

        <div className="grid gap-5 md:grid-cols-2">
          <Card className="p-5 sm:p-6 space-y-2.5">
            <h3 className="font-display text-lg font-bold text-text-primary">
              5. Advisory Reporting
            </h3>
            <p className="text-sm text-text-secondary">
              Security vulnerabilities affecting published packages should be reported privately to
              package maintainers first, with a coordinated disclosure window. Published advisories
              appear above the install command on affected version pages with an ID (for example,{" "}
              <code className="font-mono">AGNI-SA-YYYY-NNNN</code>), severity, affected range,
              fixed version, and validated HTTPS reference URL.
            </p>
          </Card>

          <Card className="p-5 sm:p-6 space-y-2.5">
            <h3 className="font-display text-lg font-bold text-text-primary">
              6. Name Reservation &amp; Dispute Policy
            </h3>
            <p className="text-sm text-text-secondary">
              Package names are normalized to canonical lowercase identifiers on a first-come,
              first-served basis. Official namespace packages are marked with an Official badge.
              Squatted, typosquatting, or abandoned name disputes are reviewed by registry stewards
              and require evidence of trademark ownership or sustained inactive ownership.
            </p>
          </Card>
        </div>
      </section>
    </div>
  );
}
