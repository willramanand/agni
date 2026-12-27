import { useState } from "react";
import type { FormEvent } from "react";
import { Link, useNavigate } from "react-router-dom";
import { useMe, usePackages } from "../api/hooks.ts";
import { PackageCard } from "../components/packages/PackageCard.tsx";
import { Badge } from "../components/ui/Badge.tsx";
import { Button } from "../components/ui/Button.tsx";
import { Card } from "../components/ui/Card.tsx";
import { CodeCopyBar } from "../components/ui/CodeCopyBar.tsx";
import {
  ArrowRightIcon,
  SearchIcon,
} from "../components/ui/Icons.tsx";

export function HomePage() {
  const [liveQuery, setLiveQuery] = useState("");
  const navigate = useNavigate();
  const { data: me } = useMe();
  const trimmed = liveQuery.trim();
  const { data, isLoading, isError, error } = usePackages(trimmed, "recent", 6, 0);

  function handleSearchSubmit(event: FormEvent) {
    event.preventDefault();
    navigate(trimmed ? `/packages?q=${encodeURIComponent(trimmed)}` : "/packages");
  }

  return (
    <div>
      {/* Hero */}
      <section className="hero-grid border-b border-border-subtle">
        <div className="mx-auto max-w-6xl px-4 py-16 sm:px-6 sm:py-20">
          <div className="grid gap-10 lg:grid-cols-12 lg:items-center min-w-0">
            <div className="lg:col-span-7 min-w-0 space-y-6">
              <div className="flex flex-wrap items-center gap-2.5">
                <Badge tone="brand">AGNI REGISTRY</Badge>
              </div>

              <h1 className="font-display text-4xl font-bold tracking-tight text-text-primary sm:text-5xl">
                <span className="agni-gradient-text">Agni</span> Package Registry
              </h1>

              <p className="max-w-xl text-base leading-relaxed text-text-secondary sm:text-lg">
                Find, install, and publish packages for the Agni programming language.
              </p>

              <form onSubmit={handleSearchSubmit} className="flex flex-col gap-3 sm:flex-row">
                <div className="relative flex-1">
                  <SearchIcon className="pointer-events-none absolute left-3.5 top-1/2 h-4 w-4 -translate-y-1/2 text-text-muted" />
                  <input
                    type="search"
                    value={liveQuery}
                    onChange={(event) => setLiveQuery(event.target.value)}
                    placeholder="Search packages by name or description"
                    aria-label="Search registry packages"
                    className="w-full rounded-xl border border-border-subtle bg-surface-elevated py-3 pl-10 pr-4 text-sm text-text-primary placeholder:text-text-muted focus:border-agni-orange focus:outline-none focus:ring-2 focus:ring-agni-crimson/40"
                  />
                </div>
                <Button type="submit" size="lg">
                  <span>Search</span>
                  <ArrowRightIcon className="h-4 w-4" />
                </Button>
              </form>

              <div className="flex flex-wrap items-center gap-3 pt-1">
                <Link to="/packages">
                  <Button variant="secondary" size="md">
                    Browse Directory
                  </Button>
                </Link>
                {me ? (
                  <Link to="/dashboard">
                    <Button variant="ghost" size="md">
                      Open Publisher Dashboard
                    </Button>
                  </Link>
                ) : (
                  <a href="/auth/github/start?return_to=%2Fdashboard">
                    <Button variant="ghost" size="md">
                      Publisher Sign-In
                    </Button>
                  </a>
                )}
              </div>
            </div>

            <div className="lg:col-span-5 min-w-0">
              <Card accent className="p-5 sm:p-6 min-w-0 shadow-xl shadow-agni-orange/10 space-y-4">
                <div className="flex items-center justify-between">
                  <span className="font-mono text-xs uppercase tracking-wider text-text-muted">
                    CLI Quickstart
                  </span>
                  <div className="flex items-center gap-3 text-xs font-mono text-text-secondary">
                    <span>
                      <strong className="text-text-primary">{data?.packages_total ?? "—"}</strong>{" "}
                      pkgs
                    </span>
                    <span>
                      <strong className="text-text-primary">{data?.versions_total ?? "—"}</strong>{" "}
                      versions
                    </span>
                  </div>
                </div>

                <p className="text-sm leading-relaxed text-text-secondary">
                  <a href="https://agnilang.org/install" className="font-semibold text-agni-orange underline underline-offset-2">
                    Install Agni
                  </a>{" "}
                  and open a project containing <code>agni.toml</code>. Public packages need no sign-in.
                </p>
                <CodeCopyBar label="Add a dependency" command="agni add knot" />
                <CodeCopyBar label="Build with the new lockfile" command="agni build --locked" />
                <Link to="/packages/knot" className="inline-block text-sm font-medium text-agni-orange underline underline-offset-2">
                  Read the knot examples
                </Link>
              </Card>
            </div>
          </div>
        </div>
      </section>

      {/* Recent / Filtered Packages */}
      <section className="mx-auto max-w-6xl px-4 py-14 sm:px-6">
        <div className="flex flex-wrap items-end justify-between gap-4 mb-6">
          <div>
            <h2 className="font-display text-2xl font-bold text-text-primary">
              {trimmed ? `Matches for "${trimmed}"` : "Recently Updated Packages"}
            </h2>
            <p className="mt-1 text-sm text-text-secondary">
              {trimmed
                ? "Live results from the registry index."
                : "Open a package for its install command, examples and version history."}
            </p>
          </div>
          <Link
            to={trimmed ? `/packages?q=${encodeURIComponent(trimmed)}` : "/packages"}
            className="inline-flex items-center gap-1.5 text-sm font-medium text-agni-orange hover:text-agni-crimson transition"
          >
            <span>View all packages</span>
            <ArrowRightIcon className="h-4 w-4" />
          </Link>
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
            Failed to load packages: {error.message}
          </Card>
        ) : !data || data.packages.length === 0 ? (
          <Card className="p-10 text-center">
            <p className="font-display text-base font-semibold text-text-primary">
              {trimmed ? `No packages matched "${trimmed}"` : "No packages published yet"}
            </p>
            <p className="mt-1 text-sm text-text-secondary">
              {trimmed
                ? "Try a broader keyword or browse the full directory."
                : "Publish the first package using `agni publish`."}
            </p>
          </Card>
        ) : (
          <div className="grid gap-4 sm:grid-cols-2 lg:grid-cols-3">
            {data.packages.map((pkg) => (
              <PackageCard key={pkg.name} pkg={pkg} downloadsStatus={data.downloads_status} />
            ))}
          </div>
        )}
      </section>
    </div>
  );
}
