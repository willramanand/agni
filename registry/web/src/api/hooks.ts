import { useMutation, useQuery, useQueryClient } from "@tanstack/react-query";
import { ApiError, apiFetch, setCsrfToken } from "./client.ts";
import type {
  CreateTokenRequest,
  CreateTokenResponse,
  ListTokensResponse,
  MeResponse,
  MyPackagesResponse,
  PackageDetailResponse,
  SearchPackagesResponse,
} from "./types.ts";

export const queryKeys = {
  me: ["me"] as const,
  myPackages: ["me", "packages"] as const,
  packages: (q: string, sort: "recent" | "name" | "downloads", limit: number, offset: number) =>
    ["packages", { q, sort, limit, offset }] as const,
  packageDetail: (name: string) => ["package", name] as const,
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
  sort: "recent" | "name" | "downloads" = "recent",
  limit = 24,
  offset = 0,
) {
  return useQuery<SearchPackagesResponse, ApiError>({
    queryKey: queryKeys.packages(q, sort, limit, offset),
    queryFn: () => {
      const params = new URLSearchParams({
        q,
        sort,
        limit: String(limit),
        offset: String(offset),
      });
      return apiFetch<SearchPackagesResponse>(`/api/v1/packages?${params.toString()}`);
    },
    staleTime: 15_000,
  });
}

export function usePackageDetail(name: string) {
  return useQuery<PackageDetailResponse, ApiError>({
    queryKey: queryKeys.packageDetail(name),
    queryFn: () => apiFetch<PackageDetailResponse>(`/api/v1/packages/${encodeURIComponent(name)}`),
    enabled: name.length > 0,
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
