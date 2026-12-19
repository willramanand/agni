import type {
  ClearDeprecationResponse,
  CreateInvitationResponse,
  CreateOrgResponse,
  ListOrgsResponse,
  OrgSummary,
  PackageAuditLogResponse,
  PackageDetailResponse,
  PackageInvitationsResponse,
  PackageSortOption,
  PackageSourceFileResponse,
  PackageSourceListResponse,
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

export function getPackageDetail(
  name: string,
  signal?: AbortSignal,
): Promise<PackageDetailResponse> {
  return apiFetch<PackageDetailResponse>(`/api/v1/packages/${encodeURIComponent(name)}`, {
    signal,
  });
}

export function getPackageVersion(
  name: string,
  version: string,
  signal?: AbortSignal,
): Promise<PackageVersionDetailResponse> {
  return apiFetch<PackageVersionDetailResponse>(
    `/api/v1/packages/${encodeURIComponent(name)}/versions/${encodeURIComponent(version)}`,
    { signal },
  );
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
