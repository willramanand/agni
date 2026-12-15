import { Link } from "react-router-dom";

export function Footer() {
  return (
    <footer className="border-t border-border-subtle bg-surface-elevated/60">
      <div className="mx-auto flex max-w-7xl flex-col gap-6 px-4 py-10 sm:flex-row sm:items-center sm:justify-between sm:px-6">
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
              Explicit ownership, clean borrowing, native LLVM performance.
            </p>
          </div>
        </div>

        <div className="flex flex-wrap items-center gap-5 text-xs text-text-secondary">
          <Link to="/install" className="hover:text-text-primary transition">
            Install
          </Link>
          <Link to="/docs/01-tour" className="hover:text-text-primary transition">
            Language Tour
          </Link>
          <Link to="/docs" className="hover:text-text-primary transition">
            Programmer&apos;s Manual
          </Link>
          <Link to="/std" className="hover:text-text-primary transition">
            Standard Library
          </Link>
          <Link to="/errors" className="hover:text-text-primary transition">
            Error Index
          </Link>
          <a href="https://pkg.agnilang.org" target="_blank" rel="noreferrer" className="hover:text-text-primary transition">
            pkg.agnilang.org
          </a>
          <a href="https://github.com/willramanand/agni" target="_blank" rel="noreferrer" className="hover:text-text-primary transition">
            GitHub
          </a>
        </div>
      </div>
    </footer>
  );
}
