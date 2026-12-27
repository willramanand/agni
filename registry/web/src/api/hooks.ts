import { useMutation, useQuery, useQueryClient } from "@tanstack/react-query";
import {
  ApiError,
  apiFetch,
  clearPackageDeprecation,
  createOrg,
  createPackageInvitation,
  getPackageAuditLog,
  getPackageDetail,
  getPackageVersion,
  getPackageVersionSource,
  getPackageVersionSourceFile,
  listMyOrgs,
  listPackageInvitations,
  searchPackages,
  setCsrfToken,
  setPackageDeprecation,
  transferPackageOwnership,
} from "./client.ts";
import type {
  ClearDeprecationResponse,
  CreateInvitationResponse,
  CreateTokenRequest,
  CreateTokenResponse,
  ListOrgsResponse,
  ListTokensResponse,
  MeResponse,
  MyPackagesResponse,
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

export const queryKeys = {
  me: ["me"] as const,
  myPackages: ["me", "packages"] as const,
  myOrgs: ["me", "orgs"] as const,
  packages: (
    q: string,
    sort: PackageSortOption,
    limit: number,
    offset: number,
    category = "",
    official = false,
  ) => ["packages", { q, sort, limit, offset, category, official }] as const,
  packageDetail: (name: string) => ["package", name] as const,
  packageVersion: (name: string, version: string) => ["package", name, "version", version] as const,
  packageSource: (name: string, version: string) =>
    ["package", name, "version", version, "source"] as const,
  packageSourceFile: (name: string, version: string, path: string) =>
    ["package", name, "version", version, "source", path] as const,
  packageAudit: (name: string) => ["package", name, "audit"] as const,
  packageInvitations: (name: string) => ["package", name, "invitations"] as const,
  tokens: ["tokens"] as const,
};

export function useMe() {
  return useQuery<MeResponse | null, ApiError>({
    queryKey: queryKeys.me,
    queryFn: async () => {
      try {
        const data = await apiFetch<MeResponse>("/api/v1/me");
        setCsrfToken(data.csrf_token);
        return data;
      } catch (err) {
        if (err instanceof ApiError && err.status === 401) {
          setCsrfToken(null);
          return null;
        }
        throw err;
      }
    },
    staleTime: 60_000,
    retry: false,
  });
}

export function useLogout() {
  const qc = useQueryClient();
  return useMutation<{ ok: boolean }, ApiError, void>({
    mutationFn: () => apiFetch<{ ok: boolean }>("/api/v1/auth/logout", { method: "POST" }),
    onSuccess: () => {
      setCsrfToken(null);
      qc.setQueryData(queryKeys.me, null);
      void qc.invalidateQueries({ queryKey: queryKeys.myPackages });
      void qc.invalidateQueries({ queryKey: queryKeys.tokens });
    },
  });
}

export function usePackages(
  q: string,
  sort: PackageSortOption = "recent",
  limit = 24,
  offset = 0,
  category = "",
  official = false,
) {
  return useQuery<SearchPackagesResponse, ApiError>({
    queryKey: queryKeys.packages(q, sort, limit, offset, category, official),
    queryFn: ({ signal }) =>
      searchPackages({ q, sort, limit, offset, category, official }, signal),
    staleTime: 15_000,
  });
}

export function usePackageDetail(name: string, enabled = true) {
  return useQuery<PackageDetailResponse, ApiError>({
    queryKey: queryKeys.packageDetail(name),
    queryFn: ({ signal }) => getPackageDetail(name, signal),
    enabled: enabled && name.length > 0,
    retry: (count, err) => (err.status === 404 ? false : count < 2),
  });
}

export function usePackageVersion(name: string, version: string) {
  return useQuery<PackageVersionDetailResponse, ApiError>({
    queryKey: queryKeys.packageVersion(name, version),
    queryFn: ({ signal }) => getPackageVersion(name, version, signal),
    enabled: name.length > 0 && version.length > 0,
    retry: (count, err) => (err.status === 404 ? false : count < 2),
  });
}

export function useMyPackages(enabled: boolean) {
  return useQuery<MyPackagesResponse, ApiError>({
    queryKey: queryKeys.myPackages,
    queryFn: () => apiFetch<MyPackagesResponse>("/api/v1/me/packages"),
    enabled,
  });
}

export function useTokens(enabled: boolean) {
  return useQuery<ListTokensResponse, ApiError>({
    queryKey: queryKeys.tokens,
    queryFn: () => apiFetch<ListTokensResponse>("/api/v1/tokens"),
    enabled,
  });
}

export function useCreateToken() {
  const qc = useQueryClient();
  return useMutation<CreateTokenResponse, ApiError, CreateTokenRequest>({
    mutationFn: (payload) =>
      apiFetch<CreateTokenResponse>("/api/v1/tokens", {
        method: "POST",
        body: JSON.stringify(payload),
      }),
    onSuccess: () => {
      void qc.invalidateQueries({ queryKey: queryKeys.tokens });
    },
  });
}

export function useRevokeToken() {
  const qc = useQueryClient();
  return useMutation<{ revoked: boolean; id: number }, ApiError, number>({
    mutationFn: (id) =>
      apiFetch<{ revoked: boolean; id: number }>(`/api/v1/tokens/${id}`, {
        method: "DELETE",
      }),
    onSuccess: () => {
      void qc.invalidateQueries({ queryKey: queryKeys.tokens });
    },
  });
}

export function useYankVersion(packageName: string) {
  const qc = useQueryClient();
  return useMutation<
    { name: string; version: string; yanked: boolean; reason: string },
    ApiError,
    { version: string; yanked: boolean; reason?: string }
  >({
    mutationFn: ({ version, yanked, reason }) =>
      apiFetch(
        `/api/v1/packages/${encodeURIComponent(packageName)}/${encodeURIComponent(version)}/${yanked ? "yank" : "unyank"}`,
        {
          method: "POST",
          body: yanked ? JSON.stringify({ reason: reason ?? "" }) : JSON.stringify({}),
        },
      ),
    onSuccess: () => {
      void qc.invalidateQueries({ queryKey: queryKeys.packageDetail(packageName) });
      void qc.invalidateQueries({ queryKey: queryKeys.myPackages });
    },
  });
}

export function useAddOwner(packageName: string) {
  const qc = useQueryClient();
  return useMutation<{ name: string; added: string }, ApiError, string>({
    mutationFn: (githubLogin) =>
      apiFetch(`/api/v1/packages/${encodeURIComponent(packageName)}/owners`, {
        method: "POST",
        body: JSON.stringify({ github_login: githubLogin }),
      }),
    onSuccess: () => {
      void qc.invalidateQueries({ queryKey: queryKeys.packageDetail(packageName) });
      void qc.invalidateQueries({ queryKey: queryKeys.myPackages });
    },
  });
}

export function useRemoveOwner(packageName: string) {
  const qc = useQueryClient();
  return useMutation<{ name: string; removed: string }, ApiError, string>({
    mutationFn: (login) =>
      apiFetch(
        `/api/v1/packages/${encodeURIComponent(packageName)}/owners/${encodeURIComponent(login)}`,
        { method: "DELETE" },
      ),
    onSuccess: () => {
      void qc.invalidateQueries({ queryKey: queryKeys.packageDetail(packageName) });
      void qc.invalidateQueries({ queryKey: queryKeys.myPackages });
    },
  });
}

export function usePackageSource(name: string, version: string, enabled = true) {
  return useQuery<PackageSourceListResponse, ApiError>({
    queryKey: queryKeys.packageSource(name, version),
    queryFn: ({ signal }) => getPackageVersionSource(name, version, signal),
    enabled: enabled && name.length > 0 && version.length > 0,
    staleTime: 60_000,
    retry: (count, err) => (err.status === 404 ? false : count < 1),
  });
}

export function usePackageSourceFile(
  name: string,
  version: string,
  path: string,
  enabled = true,
) {
  return useQuery<PackageSourceFileResponse, ApiError>({
    queryKey: queryKeys.packageSourceFile(name, version, path),
    queryFn: ({ signal }) => getPackageVersionSourceFile(name, version, path, signal),
    enabled: enabled && name.length > 0 && version.length > 0 && path.length > 0,
    staleTime: 60_000,
    retry: (count, err) => (err.status === 404 ? false : count < 1),
  });
}

export function usePackageAuditLog(name: string, enabled = true) {
  return useQuery<PackageAuditLogResponse, ApiError>({
    queryKey: queryKeys.packageAudit(name),
    queryFn: ({ signal }) => getPackageAuditLog(name, signal),
    enabled: enabled && name.length > 0,
    retry: false,
  });
}

export function useSetPackageDeprecation(packageName: string) {
  const qc = useQueryClient();
  return useMutation<SetDeprecationResponse, ApiError, SetDeprecationRequest>({
    mutationFn: (body) => setPackageDeprecation(packageName, body),
    onSuccess: () => {
      void qc.invalidateQueries({ queryKey: queryKeys.packageDetail(packageName) });
      void qc.invalidateQueries({ queryKey: queryKeys.myPackages });
      void qc.invalidateQueries({ queryKey: queryKeys.packageAudit(packageName) });
    },
  });
}

export function useClearPackageDeprecation(packageName: string) {
  const qc = useQueryClient();
  return useMutation<ClearDeprecationResponse, ApiError, void>({
    mutationFn: () => clearPackageDeprecation(packageName),
    onSuccess: () => {
      void qc.invalidateQueries({ queryKey: queryKeys.packageDetail(packageName) });
      void qc.invalidateQueries({ queryKey: queryKeys.myPackages });
      void qc.invalidateQueries({ queryKey: queryKeys.packageAudit(packageName) });
    },
  });
}

export function usePackageInvitations(name: string, enabled = true) {
  return useQuery<PackageInvitationsResponse, ApiError>({
    queryKey: queryKeys.packageInvitations(name),
    queryFn: ({ signal }) => listPackageInvitations(name, signal),
    enabled: enabled && name.length > 0,
    retry: false,
  });
}

export function useCreatePackageInvitation(packageName: string) {
  const qc = useQueryClient();
  return useMutation<CreateInvitationResponse, ApiError, string>({
    mutationFn: (login) => createPackageInvitation(packageName, login),
    onSuccess: () => {
      void qc.invalidateQueries({ queryKey: queryKeys.packageInvitations(packageName) });
      void qc.invalidateQueries({ queryKey: queryKeys.packageDetail(packageName) });
      void qc.invalidateQueries({ queryKey: queryKeys.packageAudit(packageName) });
    },
  });
}

export function useTransferPackageOwnership(packageName: string) {
  const qc = useQueryClient();
  return useMutation<TransferOwnershipResponse, ApiError, string>({
    mutationFn: (toLogin) => transferPackageOwnership(packageName, toLogin),
    onSuccess: () => {
      void qc.invalidateQueries({ queryKey: queryKeys.packageDetail(packageName) });
      void qc.invalidateQueries({ queryKey: queryKeys.myPackages });
      void qc.invalidateQueries({ queryKey: queryKeys.packageAudit(packageName) });
    },
  });
}

export function useMyOrgs(enabled = true) {
  return useQuery<ListOrgsResponse, ApiError>({
    queryKey: queryKeys.myOrgs,
    queryFn: ({ signal }) => listMyOrgs(signal),
    enabled,
    retry: false,
  });
}

export function useCreateOrg() {
  const qc = useQueryClient();
  return useMutation<OrgSummary, ApiError, { slug: string; displayName: string }>({
    mutationFn: ({ slug, displayName }) => createOrg(slug, displayName),
    onSuccess: () => {
      void qc.invalidateQueries({ queryKey: queryKeys.myOrgs });
    },
  });
}
