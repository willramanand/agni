import { useQueryClient } from "@tanstack/react-query";
import { useEffect, useRef, useState } from "react";
import type { FormEvent } from "react";
import { useSearchParams } from "react-router-dom";
import { queryKeys, usePackages } from "../api/hooks.ts";
import { PACKAGE_CATEGORIES } from "../api/types.ts";
import type { PackageSortOption } from "../api/types.ts";
import { PackageCard } from "../components/packages/PackageCard.tsx";
import { Button } from "../components/ui/Button.tsx";
import { Card } from "../components/ui/Card.tsx";
import { SearchIcon } from "../components/ui/Icons.tsx";

const PAGE_SIZE = 24;
const SEARCH_DEBOUNCE_MS = 200;

export function PackagesPage() {
  const queryClient = useQueryClient();
  const [searchParams, setSearchParams] = useSearchParams();
  const q = searchParams.get("q") ?? "";
  const category = searchParams.get("category") ?? "";
  const official = searchParams.get("official") === "true";
  const rawSort = searchParams.get("sort");
  const sortParam: PackageSortOption =
    rawSort === "name" ? "name" : rawSort === "downloads" ? "downloads" : "recent";
  const pageParam = Math.max(1, Number.parseInt(searchParams.get("page") ?? "1", 10) || 1);
  const offset = (pageParam - 1) * PAGE_SIZE;

  const [draftQuery, setDraftQuery] = useState(q);
  const debounceRef = useRef<ReturnType<typeof setTimeout> | null>(null);
  const latestRequestIdRef = useRef(0);
  const setSearchParamsRef = useRef(setSearchParams);
  setSearchParamsRef.current = setSearchParams;

  useEffect(() => {
    setDraftQuery(q);
  }, [q]);

  const { data, isLoading, isError, error } = usePackages(
    q,
    sortParam,
    PAGE_SIZE,
    offset,
    category,
    official,
  );

  // Cancel obsolete in-flight package directory requests whenever filters or page change.
  useEffect(() => {
    latestRequestIdRef.current += 1;
    const currentKey = JSON.stringify(
      queryKeys.packages(q, sortParam, PAGE_SIZE, offset, category, official),
    );
    void queryClient.cancelQueries({
      queryKey: ["packages"],
      predicate: (query) => JSON.stringify(query.queryKey) !== currentKey,
    });
  }, [q, sortParam, offset, category, official, queryClient]);

  // Cleanup debounce timer on unmount.
  useEffect(() => {
    return () => {
      if (debounceRef.current !== null) {
        clearTimeout(debounceRef.current);
      }
    };
  }, []);

  const downloadsAvailable = data?.downloads_status === "available";
  const activeSort: PackageSortOption =
    sortParam === "downloads" && !downloadsAvailable ? "recent" : sortParam;

  function updateParams(
    next: {
      q?: string;
      sort?: PackageSortOption;
      category?: string;
      official?: boolean;
      page?: number;
    },
    options?: { replace?: boolean },
  ) {
    setSearchParams((prev) => {
      const currentQ = prev.get("q") ?? "";
      const currentCategory = prev.get("category") ?? "";
      const currentOfficial = prev.get("official") === "true";
      const prevRawSort = prev.get("sort");
      const currentSort: PackageSortOption =
        prevRawSort === "name" ? "name" : prevRawSort === "downloads" ? "downloads" : "recent";
      const currentPage = Math.max(1, Number.parseInt(prev.get("page") ?? "1", 10) || 1);

      const nextQ = next.q !== undefined ? next.q : currentQ;
      const nextSort = next.sort !== undefined ? next.sort : currentSort;
      const nextCategory = next.category !== undefined ? next.category : currentCategory;
      const nextOfficial = next.official !== undefined ? next.official : currentOfficial;
      const nextPage = next.page !== undefined ? next.page : currentPage;

      if (
        nextQ === currentQ &&
        nextSort === currentSort &&
        nextCategory === currentCategory &&
        nextOfficial === currentOfficial &&
        nextPage === currentPage
      ) {
        return prev;
      }

      const params = new URLSearchParams();
      if (nextQ) params.set("q", nextQ);
      if (nextCategory) params.set("category", nextCategory);
      if (nextOfficial) params.set("official", "true");
      if (nextSort !== "recent") params.set("sort", nextSort);
      if (nextPage > 1) params.set("page", String(nextPage));
      return params;
    }, options);
  }

  function handleQueryChange(value: string) {
    setDraftQuery(value);
    if (debounceRef.current !== null) {
      clearTimeout(debounceRef.current);
    }
    debounceRef.current = setTimeout(() => {
      debounceRef.current = null;
      const trimmed = value.trim();
      setSearchParamsRef.current(
        (prev) => {
          const currentQ = prev.get("q") ?? "";
          if (trimmed === currentQ) return prev;
          const params = new URLSearchParams(prev);
          if (trimmed) {
            params.set("q", trimmed);
          } else {
            params.delete("q");
          }
          params.delete("page");
          return params;
        },
        { replace: true },
      );
    }, SEARCH_DEBOUNCE_MS);
  }

  function handleSearchSubmit(event: FormEvent) {
    event.preventDefault();
    if (debounceRef.current !== null) {
      clearTimeout(debounceRef.current);
      debounceRef.current = null;
    }
    updateParams({ q: draftQuery.trim(), page: 1 });
  }

  function handleClearFilters() {
    if (debounceRef.current !== null) {
      clearTimeout(debounceRef.current);
      debounceRef.current = null;
    }
    setDraftQuery("");
    updateParams({ q: "", category: "", official: false, page: 1 });
  }

  const hasFilters = Boolean(q || category || official);
  const total = data?.total ?? 0;
  const totalPages = Math.max(1, Math.ceil(total / PAGE_SIZE));

  return (
    <div className="mx-auto max-w-6xl px-4 py-10 sm:px-6 space-y-6">
      <div className="flex flex-col gap-4 sm:flex-row sm:items-end sm:justify-between">
        <div>
          <h1 className="font-display text-3xl font-bold text-text-primary">Package Directory</h1>
          <p className="mt-1 text-sm text-text-secondary">
            {data ? `${total} matching package${total === 1 ? "" : "s"}` : "Browse Agni packages"}
          </p>
        </div>

        <div className="inline-flex flex-wrap rounded-lg border border-border-subtle bg-surface-elevated p-1">
          <button
            type="button"
            onClick={() => updateParams({ sort: "recent", page: 1 })}
            className={`rounded-md px-3 py-1.5 text-xs font-medium transition ${
              activeSort === "recent"
                ? "bg-surface-muted text-text-primary"
                : "text-text-secondary hover:text-text-primary"
            }`}
          >
            Recently Updated
          </button>
          {downloadsAvailable ? (
            <button
              type="button"
              onClick={() => updateParams({ sort: "downloads", page: 1 })}
              className={`rounded-md px-3 py-1.5 text-xs font-medium transition ${
                activeSort === "downloads"
                  ? "bg-surface-muted text-text-primary"
                  : "text-text-secondary hover:text-text-primary"
              }`}
            >
              Most Downloaded
            </button>
          ) : null}
          <button
            type="button"
            onClick={() => updateParams({ sort: "name", page: 1 })}
            className={`rounded-md px-3 py-1.5 text-xs font-medium transition ${
              activeSort === "name"
                ? "bg-surface-muted text-text-primary"
                : "text-text-secondary hover:text-text-primary"
            }`}
          >
            Name (A–Z)
          </button>
        </div>
      </div>

      <form onSubmit={handleSearchSubmit} className="flex flex-col sm:flex-row gap-2 min-w-0">
        <div className="relative flex-1 min-w-0">
          <SearchIcon className="pointer-events-none absolute left-3.5 top-1/2 h-4 w-4 -translate-y-1/2 text-text-muted" />
          <input
            type="search"
            value={draftQuery}
            onChange={(event) => handleQueryChange(event.target.value)}
            placeholder="Search by package name or description..."
            aria-label="Filter package directory"
            className="w-full rounded-xl border border-border-subtle bg-surface-elevated py-2.5 pl-10 pr-4 text-sm text-text-primary placeholder:text-text-muted focus:border-agni-orange focus:outline-none focus:ring-2 focus:ring-agni-crimson/40"
          />
        </div>
        <Button type="submit">Filter</Button>
        {hasFilters ? (
          <Button variant="ghost" onClick={handleClearFilters}>
            Clear
          </Button>
        ) : null}
      </form>

      {/* Category & Official filters */}
      <div className="flex flex-wrap items-center justify-between gap-3">
        <div className="flex flex-wrap items-center gap-1.5" role="group" aria-label="Filter by category">
          <button
            type="button"
            aria-pressed={category === ""}
            onClick={() => updateParams({ category: "", page: 1 })}
            className={`rounded-full border px-3 py-1 text-xs font-medium transition ${
              category === ""
                ? "border-agni-orange/60 bg-agni-orange/15 text-text-primary"
                : "border-border-subtle bg-surface-elevated text-text-secondary hover:text-text-primary"
            }`}
          >
            All categories
          </button>
          {PACKAGE_CATEGORIES.map((cat) => {
            const active = category === cat;
            return (
              <button
                key={cat}
                type="button"
                aria-pressed={active}
                onClick={() => updateParams({ category: active ? "" : cat, page: 1 })}
                className={`rounded-full border px-3 py-1 text-xs font-medium transition ${
                  active
                    ? "border-agni-orange/60 bg-agni-orange/15 text-text-primary"
                    : "border-border-subtle bg-surface-elevated text-text-secondary hover:text-text-primary"
                }`}
              >
                {cat}
              </button>
            );
          })}
        </div>

        <button
          type="button"
          aria-pressed={official}
          onClick={() => updateParams({ official: !official, page: 1 })}
          className={`inline-flex items-center gap-2 rounded-full border px-3 py-1 text-xs font-medium transition ${
            official
              ? "border-agni-orange/60 bg-agni-orange/15 text-text-primary"
              : "border-border-subtle bg-surface-elevated text-text-secondary hover:text-text-primary"
          }`}
        >
          <span>Official only</span>
        </button>
      </div>

      {isLoading ? (
        <div className="grid gap-4 sm:grid-cols-2 lg:grid-cols-3">
          {Array.from({ length: 6 }).map((_, idx) => (
            <div
              key={idx}
              className="h-40 animate-pulse rounded-xl border border-border-subtle bg-surface-elevated"
            />
          ))}
        </div>
      ) : isError ? (
        <Card className="p-6 text-sm text-red-600 dark:text-red-400">
          Failed to query packages: {error.message}
        </Card>
      ) : !data || data.packages.length === 0 ? (
        <Card className="p-12 text-center">
          <h2 className="font-display text-lg font-bold text-text-primary">No packages found</h2>
          <p className="mt-1 text-sm text-text-secondary">
            {hasFilters
              ? `No packages matched the active filters${q ? ` ("${q}")` : ""}.`
              : "The registry index does not contain any packages yet."}
          </p>
        </Card>
      ) : (
        <>
          <div className="grid gap-4 sm:grid-cols-2 lg:grid-cols-3">
            {data.packages.map((pkg) => (
              <PackageCard key={pkg.name} pkg={pkg} downloadsStatus={data.downloads_status} />
            ))}
          </div>

          {totalPages > 1 ? (
            <div className="flex items-center justify-between border-t border-border-subtle pt-4">
              <span className="text-xs font-mono text-text-secondary">
                Page {pageParam} of {totalPages}
              </span>
              <div className="flex gap-2">
                <Button
                  variant="ghost"
                  size="sm"
                  disabled={pageParam <= 1}
                  onClick={() => updateParams({ page: pageParam - 1 })}
                >
                  Previous
                </Button>
                <Button
                  variant="ghost"
                  size="sm"
                  disabled={pageParam >= totalPages}
                  onClick={() => updateParams({ page: pageParam + 1 })}
                >
                  Next
                </Button>
              </div>
            </div>
          ) : null}
        </>
      )}
    </div>
  );
}
