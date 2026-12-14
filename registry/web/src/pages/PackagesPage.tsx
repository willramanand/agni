import { useEffect, useState } from "react";
import type { FormEvent } from "react";
import { useSearchParams } from "react-router-dom";
import { usePackages } from "../api/hooks.ts";
import { PackageCard } from "../components/packages/PackageCard.tsx";
import { Button } from "../components/ui/Button.tsx";
import { Card } from "../components/ui/Card.tsx";
import { SearchIcon } from "../components/ui/Icons.tsx";

const PAGE_SIZE = 24;

export function PackagesPage() {
  const [searchParams, setSearchParams] = useSearchParams();
  const q = searchParams.get("q") ?? "";
  const rawSort = searchParams.get("sort");
  const sortParam: "recent" | "name" | "downloads" =
    rawSort === "name" ? "name" : rawSort === "downloads" ? "downloads" : "recent";
  const pageParam = Math.max(1, Number.parseInt(searchParams.get("page") ?? "1", 10) || 1);
  const offset = (pageParam - 1) * PAGE_SIZE;

  const [draftQuery, setDraftQuery] = useState(q);
  useEffect(() => {
    setDraftQuery(q);
  }, [q]);

  const { data, isLoading, isError, error } = usePackages(q, sortParam, PAGE_SIZE, offset);

  function updateParams(next: { q?: string; sort?: "recent" | "name" | "downloads"; page?: number }) {
    const params = new URLSearchParams();
    const nextQ = next.q !== undefined ? next.q : q;
    const nextSort = next.sort !== undefined ? next.sort : sortParam;
    const nextPage = next.page !== undefined ? next.page : pageParam;
    if (nextQ) params.set("q", nextQ);
    if (nextSort !== "recent") params.set("sort", nextSort);
    if (nextPage > 1) params.set("page", String(nextPage));
    setSearchParams(params);
  }

  function handleSearchSubmit(event: FormEvent) {
    event.preventDefault();
    updateParams({ q: draftQuery.trim(), page: 1 });
  }

  const total = data?.total ?? 0;
  const totalPages = Math.max(1, Math.ceil(total / PAGE_SIZE));

  return (
    <div className="mx-auto max-w-6xl px-4 py-10 sm:px-6 space-y-6">
      <div className="flex flex-col gap-4 sm:flex-row sm:items-end sm:justify-between">
        <div>
          <h1 className="font-display text-3xl font-bold text-text-primary">Package Directory</h1>
          <p className="mt-1 text-sm text-text-secondary">
            {data ? `${total} matching package${total === 1 ? "" : "s"}` : "Browse Clynx packages"}
          </p>
        </div>

        <div className="inline-flex flex-wrap rounded-lg border border-border-subtle bg-surface-elevated p-1">
          <button
            type="button"
            onClick={() => updateParams({ sort: "recent", page: 1 })}
            className={`rounded-md px-3 py-1.5 text-xs font-medium transition ${
              sortParam === "recent"
                ? "bg-surface-muted text-text-primary"
                : "text-text-secondary hover:text-text-primary"
            }`}
          >
            Recently Updated
          </button>
          <button
            type="button"
            onClick={() => updateParams({ sort: "downloads", page: 1 })}
            className={`rounded-md px-3 py-1.5 text-xs font-medium transition ${
              sortParam === "downloads"
                ? "bg-surface-muted text-text-primary"
                : "text-text-secondary hover:text-text-primary"
            }`}
          >
            Most Downloaded
          </button>
          <button
            type="button"
            onClick={() => updateParams({ sort: "name", page: 1 })}
            className={`rounded-md px-3 py-1.5 text-xs font-medium transition ${
              sortParam === "name"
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
            onChange={(event) => setDraftQuery(event.target.value)}
            placeholder="Search by package name or description..."
            aria-label="Filter package directory"
            className="w-full rounded-xl border border-border-subtle bg-surface-elevated py-2.5 pl-10 pr-4 text-sm text-text-primary placeholder:text-text-muted focus:border-clynx-violet focus:outline-none focus:ring-2 focus:ring-clynx-magenta/40"
          />
        </div>
        <Button type="submit">Filter</Button>
        {q ? (
          <Button
            variant="ghost"
            onClick={() => {
              setDraftQuery("");
              updateParams({ q: "", page: 1 });
            }}
          >
            Clear
          </Button>
        ) : null}
      </form>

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
            {q ? `No packages matched "${q}".` : "The registry index does not contain any packages yet."}
          </p>
        </Card>
      ) : (
        <>
          <div className="grid gap-4 sm:grid-cols-2 lg:grid-cols-3">
            {data.packages.map((pkg) => (
              <PackageCard key={pkg.name} pkg={pkg} />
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
