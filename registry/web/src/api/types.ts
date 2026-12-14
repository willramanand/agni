export type TokenScope = "publish" | "yank" | "owner";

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
  official?: boolean;
  latest_version?: string;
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
  published_at: string;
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

export interface PackageDetailResponse {
  package: {
    name: string;
    canonical_name: string;
    description: string;
    repository: string;
    license: string;
    homepage: string;
    readme_md?: string;
    downloads?: number;
    official?: boolean;
    created_at: string;
    updated_at: string;
  };
  owners: string[];
  dependencies?: PackageDependency[];
  dependents?: PackageDependent[];
  versions: PackageVersion[];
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
