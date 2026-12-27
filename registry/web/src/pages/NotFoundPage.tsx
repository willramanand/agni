import { useState } from "react";
import type { FormEvent } from "react";
import { Link, useLocation, useNavigate } from "react-router-dom";
import { Button } from "../components/ui/Button.tsx";
import { Card } from "../components/ui/Card.tsx";
import { SearchIcon } from "../components/ui/Icons.tsx";

export function NotFoundPage() {
  const { pathname } = useLocation();
  const navigate = useNavigate();
  const [query, setQuery] = useState("");
  const safePath = pathname.length > 64 ? `${pathname.slice(0, 61)}...` : pathname;

  function handleSearch(event: FormEvent) {
    event.preventDefault();
    const trimmed = query.trim();
    navigate(trimmed ? `/packages?q=${encodeURIComponent(trimmed)}` : "/packages");
  }

  return (
    <div className="mx-auto max-w-2xl px-4 py-14 sm:py-20 text-center sm:px-6 min-w-0">
      <Card accent className="p-5 sm:p-10 min-w-0 space-y-6 overflow-hidden">
        <div className="font-mono text-xs uppercase tracking-widest text-agni-crimson">
          error[E0404] &middot; dangling route
        </div>
        <h1 className="font-display text-3xl sm:text-4xl font-bold text-text-primary">
          This page moved out of scope
        </h1>
        <p className="text-sm text-text-secondary max-w-md mx-auto">
          The borrow checker searched the entire registry and confirmed this URL was borrowed
          after it never existed.
        </p>

        <pre className="text-left rounded-xl bg-neutral-900 border border-neutral-700 p-4 sm:p-5 overflow-x-auto font-mono text-xs sm:text-sm leading-relaxed text-neutral-100">
          <code>
            <span className="text-[#FF6B8A] font-semibold">error[E0404]</span>
            {`: cannot resolve route `}
            <span className="text-[#38E4FF]">{`"${safePath}"`}</span>
            {"\n"}
            <span className="text-[#7A7299]">{"  --> "}</span>
            {`pkg.agnilang.org:404:1\n`}
            <span className="text-[#7A7299]">{"   |\n 1 | "}</span>
            <span className="text-[#E066FF]">import</span>
            {` registry::`}
            <span className="text-[#38E4FF]">{safePath.replace(/^\//, "") || "void"}</span>
            {`;\n`}
            <span className="text-[#7A7299]">{"   |        "}</span>
            <span className="text-[#FF6B8A]">{"^^^^^^^^^^^^^^^^^ value moved (or never existed)"}</span>
            {"\n"}
            <span className="text-[#7EE787] font-semibold">help</span>
            {`: try importing a package that actually compiles\n`}
            <span className="text-[#A682FF] font-semibold">note</span>
            {`: 0 bytes leaked, 100% memory-safe disappointment`}
          </code>
        </pre>

        <form onSubmit={handleSearch} className="flex flex-col sm:flex-row gap-2 max-w-md mx-auto">
          <div className="relative flex-1 min-w-0">
            <SearchIcon className="pointer-events-none absolute left-3 top-1/2 h-4 w-4 -translate-y-1/2 text-text-muted" />
            <input
              type="search"
              value={query}
              onChange={(event) => setQuery(event.target.value)}
              placeholder="Search packages..."
              aria-label="Search packages from not found page"
              className="w-full rounded-xl border border-border-subtle bg-surface-elevated py-2 pl-9 pr-3 text-sm text-text-primary placeholder:text-text-muted focus:border-agni-orange focus:outline-none focus:ring-2 focus:ring-agni-crimson/40"
            />
          </div>
          <Button type="submit" variant="secondary">
            Search
          </Button>
        </form>

        <div className="flex flex-wrap justify-center gap-3 pt-1">
          <Link to="/">
            <Button>Home</Button>
          </Link>
          <Link to="/packages">
            <Button variant="secondary">Browse Packages</Button>
          </Link>
          <Link to="/packages?q=">
            <Button variant="ghost">Search Packages</Button>
          </Link>
        </div>
      </Card>
    </div>
  );
}
