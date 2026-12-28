import { Link } from "react-router-dom";

export function Footer() {
  return (
    <footer className="border-t border-border-subtle bg-surface-elevated/60">
      <div className="mx-auto flex max-w-7xl flex-col gap-6 px-4 py-10 lg:flex-row lg:items-center lg:justify-between sm:px-6">
        <div className="flex items-center gap-3.5">
          <img
            src="/agni-flame.svg"
            alt=""
            aria-hidden="true"
            width={28}
            height={28}
            className="h-7 w-7 shrink-0 object-contain"
          />
          <div>
            <div className="font-display text-sm font-semibold text-text-primary">
              Agni Programming Language
            </div>
            <p className="text-xs text-text-secondary">
              Explicit ownership, clean borrowing, native LLVM builds.
            </p>
          </div>
        </div>

        <nav aria-label="Footer" className="flex flex-wrap items-center gap-x-5 gap-y-2.5 text-xs text-text-secondary">
          <Link to="/tour" className="hover:text-text-primary transition">
            Tour
          </Link>
          <Link to="/docs" className="hover:text-text-primary transition">
            Manual
          </Link>
          <Link to="/examples" className="hover:text-text-primary transition">
            Examples
          </Link>
          <Link to="/std" className="hover:text-text-primary transition">
            Stdlib
          </Link>
          <Link to="/play" className="hover:text-text-primary transition">
            Playground
          </Link>
          <Link to="/ecosystem" className="hover:text-text-primary transition">
            Ecosystem
          </Link>
          <Link to="/learn" className="hover:text-text-primary transition">
            Learn
          </Link>
          <Link to="/errors" className="hover:text-text-primary transition">
            Errors
          </Link>
          <Link to="/releases" className="hover:text-text-primary transition">
            Releases
          </Link>
          <Link to="/benchmarks" className="hover:text-text-primary transition">
            Benchmarks
          </Link>
          <Link to="/support" className="hover:text-text-primary transition">
            Support
          </Link>
          <Link to="/why" className="hover:text-text-primary transition">
            Why Agni
          </Link>
          <Link to="/install" className="hover:text-text-primary transition">
            Install
          </Link>
          <a href="https://pkg.agnilang.org" target="_blank" rel="noreferrer" className="hover:text-text-primary transition">
            pkg.agnilang.org ↗
          </a>
          <a href="https://github.com/willramanand/agni" target="_blank" rel="noreferrer" className="hover:text-text-primary transition">
            GitHub ↗
          </a>
        </nav>
      </div>
    </footer>
  );
}
