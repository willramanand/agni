import type {
  ClearDeprecationResponse,
  CreateInvitationResponse,
  CreateOrgResponse,
  DownloadsStatus,
  ListOrgsResponse,
  OrgSummary,
  PackageAdvisory,
  PackageAuditLogResponse,
  PackageDependency,
  PackageDependent,
  PackageDeprecation,
  PackageDetailResponse,
  PackageDocsState,
  PackageDocsStatus,
  PackageInvitationsResponse,
  PackageMetadata,
  PackageSortOption,
  PackageSourceFileResponse,
  PackageSourceListResponse,
  PackageVersion,
  PackageVersionDetailResponse,
  SearchPackagesResponse,
  SetDeprecationRequest,
  SetDeprecationResponse,
  TransferOwnershipResponse,
} from "./types.ts";

export class ApiError extends Error {
  readonly status: number;
  readonly code: string;

  constructor(status: number, code: string, message: string) {
    super(message);
    this.status = status;
    this.code = code;
  }
}

export interface SearchPackagesParams {
  q?: string;
  sort?: PackageSortOption;
  category?: string;
  official?: boolean;
  limit?: number;
  offset?: number;
}

let inMemoryCsrf: string | null = null;

export function setCsrfToken(token: string | null): void {
  inMemoryCsrf = token;
}

export function readCsrfCookie(): string | null {
  if (typeof document === "undefined") {
    return inMemoryCsrf;
  }
  const cookies = document.cookie.split(";");
  for (const part of cookies) {
    const eq = part.indexOf("=");
    if (eq <= 0) continue;
    const key = part.slice(0, eq).trim();
    if (key === "agni_csrf") {
      return decodeURIComponent(part.slice(eq + 1).trim());
    }
  }
  return inMemoryCsrf;
}

export async function apiFetch<T>(
  path: string,
  init: RequestInit = {},
): Promise<T> {
  const method = (init.method ?? "GET").toUpperCase();
  const headers = new Headers(init.headers);
  if (init.body !== undefined && !headers.has("content-type")) {
    headers.set("content-type", "application/json");
  }
  if (method !== "GET" && method !== "HEAD" && method !== "OPTIONS") {
    const csrf = readCsrfCookie();
    if (csrf && !headers.has("x-csrf-token")) {
      headers.set("x-csrf-token", csrf);
    }
  }

  const resp = await fetch(path, {
    ...init,
    credentials: "same-origin",
    headers,
  });

  const text = await resp.text();
  let parsed: unknown = null;
  if (text.length > 0) {
    try {
      parsed = JSON.parse(text);
    } catch {
      parsed = null;
    }
  }

  if (!resp.ok) {
    const errObj =
      parsed && typeof parsed === "object"
        ? (parsed as { error?: unknown; message?: unknown })
        : {};
    const code = typeof errObj.error === "string" ? errObj.error : `http_${resp.status}`;
    const message =
      typeof errObj.message === "string"
        ? errObj.message
        : `Request failed with status ${resp.status}`;
    throw new ApiError(resp.status, code, message);
  }

  return parsed as T;
}

export function searchPackages(
  params: SearchPackagesParams = {},
  signal?: AbortSignal,
): Promise<SearchPackagesResponse> {
  const qs = new URLSearchParams();
  qs.set("q", params.q ?? "");
  qs.set("sort", params.sort ?? "recent");
  qs.set("limit", String(params.limit ?? 24));
  qs.set("offset", String(params.offset ?? 0));
  if (params.category) {
    qs.set("category", params.category);
  }
  if (params.official) {
    qs.set("official", "true");
  }
  return apiFetch<SearchPackagesResponse>(`/api/v1/packages?${qs.toString()}`, { signal });
}

function normalizeDocs(raw: unknown): PackageDocsState | undefined {
  if (!raw || typeof raw !== "object") {
    return undefined;
  }
  const obj = raw as Record<string, unknown>;
  const state = (typeof obj.state === "string" ? obj.state : "not_built") as PackageDocsStatus;
  const url =
    typeof obj.url === "string"
      ? obj.url
      : typeof obj.index_url === "string"
        ? obj.index_url
        : null;
  const message =
    typeof obj.message === "string"
      ? obj.message
      : typeof obj.summary === "string"
        ? obj.summary
        : "";
  const builtAt =
    typeof obj.built_at === "string"
      ? obj.built_at
      : typeof obj.updated_at === "string"
        ? obj.updated_at
        : undefined;
  return {
    ...(obj as unknown as PackageDocsState),
    state,
    url,
    message,
    ...(builtAt !== undefined ? { built_at: builtAt } : { built_at: undefined }),
  };
}

function normalizeAdvisories(raw: unknown): PackageAdvisory[] {
  if (!Array.isArray(raw)) {
    return [];
  }
  return raw
    .filter((item): item is Record<string, unknown> => Boolean(item && typeof item === "object"))
    .map((obj) => ({
      ...(obj as unknown as PackageAdvisory),
      id: typeof obj.id === "string" ? obj.id : "",
      severity: typeof obj.severity === "string" ? obj.severity : "low",
      summary:
        typeof obj.summary === "string" && obj.summary.length > 0
          ? obj.summary
          : typeof obj.title === "string"
            ? obj.title
            : "",
      affected_range:
        typeof obj.affected_range === "string"
          ? obj.affected_range
          : typeof obj.affected_versions === "string"
            ? obj.affected_versions
            : typeof obj.affected === "string"
              ? obj.affected
              : undefined,
      fixed_version:
        typeof obj.fixed_version === "string"
          ? obj.fixed_version
          : typeof obj.patched_versions === "string"
            ? obj.patched_versions
            : null,
      url:
        typeof obj.url === "string"
          ? obj.url
          : typeof obj.reference_url === "string"
            ? obj.reference_url
            : null,
    }));
}

function normalizePackageDetail(raw: PackageDetailResponse): PackageDetailResponse {
  if (!raw || typeof raw !== "object") {
    return raw;
  }
  const docs = normalizeDocs(raw.docs);
  const advisories = Array.isArray(raw.advisories) ? normalizeAdvisories(raw.advisories) : undefined;
  return {
    ...raw,
    ...(docs !== undefined ? { docs } : { docs: undefined }),
    ...(advisories !== undefined ? { advisories } : {}),
  };
}

function normalizePackageVersion(raw: unknown): PackageVersionDetailResponse {
  if (!raw || typeof raw !== "object") {
    return raw as PackageVersionDetailResponse;
  }
  const obj = raw as Record<string, unknown>;

  // Nested shape: { package: { ... }, version: { ... }, ... }
  if (
    obj.package &&
    typeof obj.package === "object" &&
    obj.version &&
    typeof obj.version === "object"
  ) {
    const nested = obj as unknown as PackageVersionDetailResponse;
    const docs = normalizeDocs(nested.docs ?? nested.version.docs);
    const verDocs = normalizeDocs(nested.version.docs);
    const advisories = Array.isArray(nested.advisories)
      ? normalizeAdvisories(nested.advisories)
      : Array.isArray(nested.version.advisories)
        ? normalizeAdvisories(nested.version.advisories)
        : undefined;
    return {
      ...nested,
      version: {
        ...nested.version,
        ...(verDocs !== undefined ? { docs: verDocs } : {}),
      },
      ...(docs !== undefined ? { docs } : { docs: undefined }),
      ...(advisories !== undefined ? { advisories } : {}),
    };
  }

  // Flat Worker shape: ExactReleaseDetail where version is a string
  if (typeof obj.version === "string") {
    const rawVersions = Array.isArray(obj.versions) ? (obj.versions as PackageVersion[]) : [];
    const matchedVersion = rawVersions.find((v) => v && v.version === obj.version);
    const docs = normalizeDocs(obj.docs);
    const advisories = normalizeAdvisories(obj.advisories);
    const features =
      obj.features && typeof obj.features === "object" && !Array.isArray(obj.features)
        ? (obj.features as Record<string, string[]>)
        : undefined;
    const dependencies = Array.isArray(obj.dependencies)
      ? (obj.dependencies as PackageDependency[])
      : [];
    const dependents = Array.isArray(obj.dependents)
      ? (obj.dependents as PackageDependent[])
      : [];
    const owners = Array.isArray(obj.owners) ? (obj.owners as string[]) : [];
    const readmeMd = typeof obj.readme_md === "string" ? obj.readme_md : "";
    const downloadsStatus =
      typeof obj.downloads_status === "string"
        ? (obj.downloads_status as DownloadsStatus)
        : undefined;
    const pkgDownloads = typeof obj.downloads === "number" ? obj.downloads : undefined;
    const versionDownloads =
      typeof obj.downloads === "number"
        ? obj.downloads
        : typeof matchedVersion?.downloads === "number"
          ? matchedVersion.downloads
          : undefined;
    const publishedAt =
      typeof obj.published_at === "string"
        ? obj.published_at
        : (matchedVersion?.published_at ?? "");
    const deprecation =
      obj.deprecation !== undefined
        ? (obj.deprecation as PackageDeprecation | null)
        : null;
    const compatibility =
      obj.compatibility && typeof obj.compatibility === "object" && !Array.isArray(obj.compatibility)
        ? (obj.compatibility as Record<string, unknown>)
        : undefined;
    const pkgName = typeof obj.name === "string" ? obj.name : "";

    const pkg: PackageMetadata = {
      name: pkgName,
      canonical_name:
        typeof obj.canonical_name === "string" ? obj.canonical_name : pkgName,
      description: typeof obj.description === "string" ? obj.description : "",
      repository: typeof obj.repository === "string" ? obj.repository : "",
      license: typeof obj.license === "string" ? obj.license : "",
      homepage: typeof obj.homepage === "string" ? obj.homepage : "",
      readme_md: readmeMd,
      ...(pkgDownloads !== undefined ? { downloads: pkgDownloads } : {}),
      ...(downloadsStatus ? { downloads_status: downloadsStatus } : {}),
      ...(typeof obj.official === "boolean" ? { official: obj.official } : {}),
      ...(Array.isArray(obj.keywords) ? { keywords: obj.keywords as string[] } : {}),
      ...(Array.isArray(obj.categories) ? { categories: obj.categories as string[] } : {}),
      deprecation,
      created_at: typeof obj.created_at === "string" ? obj.created_at : publishedAt,
      updated_at: typeof obj.updated_at === "string" ? obj.updated_at : publishedAt,
    };

    const version: PackageVersion = {
      ...(matchedVersion ?? {}),
      version: obj.version,
      archive_sha256:
        typeof obj.archive_sha256 === "string"
          ? obj.archive_sha256
          : (matchedVersion?.archive_sha256 ?? ""),
      tree_blake3:
        typeof obj.tree_blake3 === "string"
          ? obj.tree_blake3
          : (matchedVersion?.tree_blake3 ?? ""),
      size_bytes:
        typeof obj.size_bytes === "number"
          ? obj.size_bytes
          : (matchedVersion?.size_bytes ?? 0),
      yanked:
        typeof obj.yanked === "boolean" ? obj.yanked : (matchedVersion?.yanked ?? false),
      yanked_reason:
        typeof obj.yanked_reason === "string"
          ? obj.yanked_reason
          : (matchedVersion?.yanked_reason ?? ""),
      ...(versionDownloads !== undefined ? { downloads: versionDownloads } : {}),
      ...(downloadsStatus ? { downloads_status: downloadsStatus } : {}),
      published_at: publishedAt,
      description: pkg.description,
      license: pkg.license,
      repository: pkg.repository,
      homepage: pkg.homepage,
      readme_md: readmeMd,
      ...(features !== undefined ? { features } : {}),
      dependencies,
      ...(docs !== undefined ? { docs } : {}),
      advisories,
      deprecation,
      ...(compatibility !== undefined ? { compatibility } : {}),
      ...(obj.source_tag !== undefined ? { source_tag: obj.source_tag as string | null } : {}),
      ...(obj.source_url !== undefined ? { source_url: obj.source_url as string | null } : {}),
      ...(obj.source_status !== undefined
        ? { source_status: obj.source_status as string | null }
        : {}),
    };

    return {
      package: pkg,
      version,
      owners,
      dependencies,
      dependents,
      versions: rawVersions,
      selected_version: obj.version,
      recommended_stable:
        obj.recommended_stable !== undefined
          ? (obj.recommended_stable as string | null)
          : undefined,
      latest_preview:
        obj.latest_preview !== undefined
          ? (obj.latest_preview as string | null)
          : undefined,
      all_yanked: typeof obj.all_yanked === "boolean" ? obj.all_yanked : undefined,
      downloads_status: downloadsStatus,
      deprecation,
      ...(features !== undefined ? { features } : {}),
      ...(docs !== undefined ? { docs } : {}),
      advisories,
      readme_md: readmeMd,
      ...(compatibility !== undefined ? { compatibility } : {}),
      ...(obj.source_tag !== undefined ? { source_tag: obj.source_tag as string | null } : {}),
      ...(obj.source_url !== undefined ? { source_url: obj.source_url as string | null } : {}),
      ...(obj.source_status !== undefined
        ? { source_status: obj.source_status as string | null }
        : {}),
    };
  }

  return raw as PackageVersionDetailResponse;
}

export async function getPackageDetail(
  name: string,
  signal?: AbortSignal,
): Promise<PackageDetailResponse> {
  const raw = await apiFetch<PackageDetailResponse>(
    `/api/v1/packages/${encodeURIComponent(name)}`,
    { signal },
  );
  return normalizePackageDetail(raw);
}

export async function getPackageVersion(
  name: string,
  version: string,
  signal?: AbortSignal,
): Promise<PackageVersionDetailResponse> {
  const raw = await apiFetch<unknown>(
    `/api/v1/packages/${encodeURIComponent(name)}/versions/${encodeURIComponent(version)}`,
    { signal },
  );
  return normalizePackageVersion(raw);
}

function encodeSourcePath(path: string): string {
  if (path.includes("\\") || path.includes("\0")) {
    throw new ApiError(400, "invalid_path", "Invalid source file path");
  }
  const segments = path.replace(/^\/+/, "").split("/").filter((segment) => segment.length > 0);
  if (segments.length === 0 || segments.some((segment) => segment === "." || segment === "..")) {
    throw new ApiError(400, "invalid_path", "Invalid source file path");
  }
  return segments.map((segment) => encodeURIComponent(segment)).join("/");
}

function csrfHeaders(csrf?: string): HeadersInit | undefined {
  return csrf ? { "x-csrf-token": csrf } : undefined;
}

export function getPackageVersionSource(
  name: string,
  version: string,
  signal?: AbortSignal,
): Promise<PackageSourceListResponse> {
  return apiFetch<PackageSourceListResponse>(
    `/api/v1/packages/${encodeURIComponent(name)}/versions/${encodeURIComponent(version)}/source`,
    { signal },
  );
}

export function getPackageVersionSourceFile(
  name: string,
  version: string,
  path: string,
  signal?: AbortSignal,
): Promise<PackageSourceFileResponse> {
  const encoded = encodeSourcePath(path);
  return apiFetch<PackageSourceFileResponse>(
    `/api/v1/packages/${encodeURIComponent(name)}/versions/${encodeURIComponent(version)}/source/${encoded}`,
    { signal },
  );
}

export function setPackageDeprecation(
  name: string,
  body: SetDeprecationRequest,
  csrf?: string,
): Promise<SetDeprecationResponse> {
  return apiFetch<SetDeprecationResponse>(
    `/api/v1/packages/${encodeURIComponent(name)}/deprecation`,
    {
      method: "PUT",
      headers: csrfHeaders(csrf),
      body: JSON.stringify(body),
    },
  );
}

export function clearPackageDeprecation(
  name: string,
  csrf?: string,
): Promise<ClearDeprecationResponse> {
  return apiFetch<ClearDeprecationResponse>(
    `/api/v1/packages/${encodeURIComponent(name)}/deprecation`,
    {
      method: "DELETE",
      headers: csrfHeaders(csrf),
    },
  );
}

export function getPackageAuditLog(
  name: string,
  signal?: AbortSignal,
): Promise<PackageAuditLogResponse> {
  return apiFetch<PackageAuditLogResponse>(
    `/api/v1/packages/${encodeURIComponent(name)}/audit`,
    { signal },
  );
}

export function listPackageInvitations(
  name: string,
  signal?: AbortSignal,
): Promise<PackageInvitationsResponse> {
  return apiFetch<PackageInvitationsResponse>(
    `/api/v1/packages/${encodeURIComponent(name)}/invitations`,
    { signal },
  );
}

export function createPackageInvitation(
  name: string,
  login: string,
  csrf?: string,
): Promise<CreateInvitationResponse> {
  return apiFetch<CreateInvitationResponse>(
    `/api/v1/packages/${encodeURIComponent(name)}/invitations`,
    {
      method: "POST",
      headers: csrfHeaders(csrf),
      body: JSON.stringify({ github_login: login }),
    },
  );
}

export function transferPackageOwnership(
  name: string,
  toLogin: string,
  csrf?: string,
): Promise<TransferOwnershipResponse> {
  return apiFetch<TransferOwnershipResponse>(
    `/api/v1/packages/${encodeURIComponent(name)}/transfer`,
    {
      method: "POST",
      headers: csrfHeaders(csrf),
      body: JSON.stringify({ to_github_login: toLogin }),
    },
  );
}

export function listMyOrgs(signal?: AbortSignal): Promise<ListOrgsResponse> {
  return apiFetch<ListOrgsResponse>("/api/v1/orgs", { signal });
}

export async function createOrg(
  slug: string,
  displayName: string,
  csrf?: string,
): Promise<OrgSummary> {
  const res = await apiFetch<CreateOrgResponse>("/api/v1/orgs", {
    method: "POST",
    headers: csrfHeaders(csrf),
    body: JSON.stringify({ slug, display_name: displayName }),
  });
  return res.org;
}
