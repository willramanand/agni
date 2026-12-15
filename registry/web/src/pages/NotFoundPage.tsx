import { Link, useLocation } from "react-router-dom";
import { Button } from "../components/ui/Button.tsx";
import { Card } from "../components/ui/Card.tsx";

export function NotFoundPage() {
  const { pathname } = useLocation();
  const safePath = pathname.length > 64 ? `${pathname.slice(0, 61)}...` : pathname;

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

        <div className="flex flex-wrap justify-center gap-3 pt-1">
          <Link to="/">
            <Button>Return to Scope (/)</Button>
          </Link>
          <Link to="/packages">
            <Button variant="secondary">Browse Real Packages</Button>
          </Link>
        </div>
      </Card>
    </div>
  );
}
