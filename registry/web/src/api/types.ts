export type TokenScope = "publish" | "yank" | "owner";

export type DownloadsStatus = "unavailable" | "available";
export type PackageSortOption = "recent" | "name" | "downloads";

export const PACKAGE_CATEGORIES = [
  "web",
  "networking",
  "desktop",
  "graphics",
  "database",
  "storage",
  "security",
  "cli",
  "infrastructure",
  "data-formats",
] as const;

export type PackageCategory = (typeof PACKAGE_CATEGORIES)[number];

export interface PackageDeprecation {
  reason?: string;
  message?: string;
  replacement?: string | null;
  replacement_package?: string | null;
  migration_url?: string | null;
  deprecated_at?: string | null;
}

export type PackageDocsStatus =
  | "ready"
  | "pending"
  | "building"
  | "failed"
  | "unsupported"
  | "not_built";

export interface PackageDocsState {
  state: PackageDocsStatus;
  url?: string | null;
  message?: string | null;
  built_at?: string | null;
  error?: string | null;
  package_name?: string;
  version?: string;
  compiler_version?: string;
  generator_version?: string;
  index_url?: string | null;
  summary?: string;
  updated_at?: string | null;
}

export interface PackageAdvisory {
  id: string;
  severity: "low" | "medium" | "high" | "critical" | string;
  summary: string;
  affected?: string;
  affected_range?: string;
  affected_versions?: string;
  fixed_version?: string | null;
  patched_versions?: string | null;
  url?: string | null;
  reference_url?: string | null;
  title?: string;
  state?: "published" | "withdrawn" | string;
  package_name?: string;
  published_at?: string | null;
  withdrawn_at?: string | null;
  updated_at?: string;
}

export interface MeResponse {
  github_login: string;
  display_name: string;
  created_at: string;
  csrf_token: string;
}

export interface PackageSummary {
  name: string;
  description: string;
  license: string;
  repository: string;
  homepage: string;
  updated_at: string;
  downloads?: number;
  downloads_status?: DownloadsStatus;
  official?: boolean;
  latest_version?: string;
  recommended_stable?: string | null;
  latest_preview?: string | null;
  all_yanked?: boolean;
  keywords?: string[];
  categories?: string[];
  deprecation?: PackageDeprecation | null;
  yanked_count?: number;
  version_count?: number;
}

export interface SearchPackagesResponse {
  packages: PackageSummary[];
  limit: number;
  offset: number;
  total: number;
  packages_total: number;
  versions_total: number;
  downloads_status?: DownloadsStatus;
  recommended_stable?: string | null;
  latest_preview?: string | null;
  all_yanked?: boolean;
  keywords?: string[];
  categories?: string[];
  deprecation?: PackageDeprecation | null;
}

export interface MyPackagesResponse {
  packages: PackageSummary[];
}

export interface PackageVersion {
  version: string;
  archive_sha256: string;
  tree_blake3: string;
  size_bytes: number;
  yanked: boolean;
  yanked_reason: string;
  downloads?: number;
  downloads_status?: DownloadsStatus;
  published_at: string;
  description?: string;
  license?: string;
  repository?: string;
  homepage?: string;
  readme_md?: string;
  features?: Record<string, string[]>;
  dependencies?: PackageDependency[];
  docs?: PackageDocsState;
  advisories?: PackageAdvisory[];
  deprecation?: PackageDeprecation | null;
  compatibility?: Record<string, unknown>;
  source_tag?: string | null;
  source_url?: string | null;
  source_status?: string | null;
}

export interface PackageDependency {
  name: string;
  package_name: string;
  req: string;
  features: string[];
  default_features: boolean;
  registry?: string;
  in_registry: boolean;
}

export interface PackageDependent {
  name: string;
  latest_version: string;
  req: string;
  description: string;
}

export interface PackageMetadata {
  name: string;
  canonical_name: string;
  description: string;
  repository: string;
  license: string;
  homepage: string;
  readme_md?: string;
  downloads?: number;
  downloads_status?: DownloadsStatus;
  official?: boolean;
  keywords?: string[];
  categories?: string[];
  deprecation?: PackageDeprecation | null;
  created_at: string;
  updated_at: string;
}

export interface PackageDetailResponse {
  package: PackageMetadata;
  owners: string[];
  dependencies?: PackageDependency[];
  dependents?: PackageDependent[];
  versions: PackageVersion[];
  selected_version?: string | null;
  recommended_stable?: string | null;
  latest_preview?: string | null;
  all_yanked?: boolean;
  downloads_status?: DownloadsStatus;
  deprecation?: PackageDeprecation | null;
  features?: Record<string, string[]>;
  docs?: PackageDocsState;
  advisories?: PackageAdvisory[];
  source_tag?: string | null;
  source_url?: string | null;
  source_status?: string | null;
}

export interface PackageVersionDetailResponse {
  package: PackageMetadata;
  version: PackageVersion;
  owners: string[];
  dependencies?: PackageDependency[];
  dependents?: PackageDependent[];
  versions?: PackageVersion[];
  selected_version?: string | null;
  recommended_stable?: string | null;
  latest_preview?: string | null;
  all_yanked?: boolean;
  downloads_status?: DownloadsStatus;
  deprecation?: PackageDeprecation | null;
  features?: Record<string, string[]>;
  docs?: PackageDocsState;
  advisories?: PackageAdvisory[];
  readme_md?: string;
  compatibility?: Record<string, unknown>;
  source_tag?: string | null;
  source_url?: string | null;
  source_status?: string | null;
}

export interface ApiTokenSummary {
  id: number;
  name: string;
  token_prefix: string;
  scopes: string;
  expires_at: string | null;
  last_used_at: string | null;
  revoked_at: string | null;
  created_at: string;
}

export interface ListTokensResponse {
  tokens: ApiTokenSummary[];
}

export interface CreateTokenRequest {
  name: string;
  scopes: TokenScope[];
  ttl_days: number | null;
}

export interface CreateTokenResponse {
  id: number;
  name: string;
  token: string;
  token_prefix: string;
  scopes: TokenScope[];
  expires_at: string | null;
}

export interface SourceFileEntry {
  path: string;
  size_bytes: number;
  is_binary: boolean;
}

export interface PackageSourceListResponse {
  package_name: string;
  version: string;
  archive_sha256: string;
  files: SourceFileEntry[];
}

export interface PackageSourceFileResponse {
  path: string;
  size_bytes: number;
  is_binary: boolean;
  truncated?: boolean;
  content: string | null;
}

export interface SetDeprecationRequest {
  reason?: string;
  replacement_package?: string | null;
  migration_url?: string | null;
}

export interface SetDeprecationResponse {
  name: string;
  deprecated: boolean;
  reason?: string;
  replacement_package?: string | null;
  migration_url?: string | null;
  deprecated_at?: string;
  updated_at?: string;
}

export interface ClearDeprecationResponse {
  name: string;
  deprecated: boolean;
}

export interface PackageAuditEntry {
  id?: number | string;
  action: string;
  actor_login: string;
  summary: string;
  created_at: string;
}

export interface PackageAuditLogResponse {
  package_name?: string;
  events: PackageAuditEntry[];
}

export interface PackageInvitation {
  id?: number | string;
  invitee_github_login: string;
  invited_by?: string;
  accepted_at?: string | null;
  revoked_at?: string | null;
  created_at?: string;
  expires_at?: string | null;
}

export interface PackageInvitationsResponse {
  invitations: PackageInvitation[];
}

export interface CreateInvitationResponse {
  id?: number | string;
  package_name?: string;
  invitee_github_login: string;
  accepted_at?: string | null;
  revoked_at?: string | null;
  created_at?: string;
}

export interface TransferOwnershipResponse {
  name?: string;
  package_name?: string;
  transferred_to: string;
  transferred?: boolean;
}

export interface OrgSummary {
  slug: string;
  display_name: string;
  role: string;
  created_at?: string;
}

export interface ListOrgsResponse {
  orgs: OrgSummary[];
}

export interface CreateOrgResponse {
  org: OrgSummary;
}
