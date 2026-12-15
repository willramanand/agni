import { Link, NavLink } from "react-router-dom";
import { useTheme } from "../context/ThemeContext.tsx";

interface HeaderProps {
  onOpenSearch: () => void;
}

export function Header({ onOpenSearch }: HeaderProps) {
  const { theme, toggle } = useTheme();

  const navClass = ({ isActive }: { isActive: boolean }) =>
    `text-sm font-medium transition ${
      isActive ? "text-agni-orange" : "text-text-secondary hover:text-text-primary"
    }`;

  return (
    <header className="sticky top-0 z-40 border-b border-border-subtle bg-surface/85 backdrop-blur-md">
      <div className="mx-auto flex h-16 max-w-7xl items-center justify-between gap-4 px-4 sm:px-6">
        <div className="flex items-center gap-7">
          <Link to="/" className="inline-flex items-center select-none" aria-label="Agni home">
            <img
              src="/agni-wordmark-light.png"
              alt="Agni"
              width={58}
              height={36}
              className="block dark:hidden h-9 w-auto shrink-0 object-contain"
            />
            <img
              src="/agni-wordmark-dark.png"
              alt="Agni"
              width={58}
              height={36}
              className="hidden dark:block h-9 w-auto shrink-0 object-contain"
            />
          </Link>

          <nav className="hidden md:flex items-center gap-6" aria-label="Primary">
            <NavLink to="/install" className={navClass}>
              Install
            </NavLink>
            <NavLink to="/docs/01-tour" className={navClass}>
              Tour
            </NavLink>
            <NavLink to="/docs" end className={navClass}>
              Manual
            </NavLink>
            <NavLink to="/std" className={navClass}>
              Stdlib
            </NavLink>
            <NavLink to="/errors" className={navClass}>
              Errors
            </NavLink>
            <a
              href="https://pkg.agnilang.org"
              target="_blank"
              rel="noreferrer"
              className="inline-flex items-center gap-1 text-sm font-medium text-text-secondary hover:text-text-primary transition"
            >
              <span>Packages</span>
              <span className="text-[11px] text-text-muted">↗</span>
            </a>
            <a
              href="https://github.com/willramanand/agni"
              target="_blank"
              rel="noreferrer"
              className="inline-flex items-center gap-1 text-sm font-medium text-text-secondary hover:text-text-primary transition"
            >
              <span>GitHub</span>
              <span className="text-[11px] text-text-muted">↗</span>
            </a>
          </nav>
        </div>

        <div className="flex items-center gap-2.5">
          <button
            type="button"
            onClick={onOpenSearch}
            className="inline-flex items-center gap-2.5 rounded-lg border border-border-subtle bg-surface-elevated px-3 py-1.5 text-xs text-text-muted hover:border-agni-orange/60 hover:text-text-primary transition"
          >
            <svg className="h-3.5 w-3.5 text-agni-orange" viewBox="0 0 24 24" fill="none" stroke="currentColor" strokeWidth={2}>
              <circle cx="11" cy="11" r="7" />
              <path d="m20 20-3.5-3.5" strokeLinecap="round" />
            </svg>
            <span className="hidden sm:inline">Search docs…</span>
            <kbd className="hidden sm:inline rounded border border-border-subtle bg-surface px-1.5 py-0.5 font-mono text-[10px]">
              Ctrl K
            </kbd>
          </button>

          <button
            type="button"
            onClick={toggle}
            aria-label={`Switch to ${theme === "dark" ? "light" : "dark"} mode`}
            className="inline-flex h-9 w-9 items-center justify-center rounded-lg border border-border-subtle bg-surface-elevated text-text-secondary hover:border-agni-orange/60 hover:text-text-primary transition"
          >
            {theme === "dark" ? (
              <svg className="h-4 w-4" viewBox="0 0 24 24" fill="none" stroke="currentColor" strokeWidth={1.8}>
                <circle cx="12" cy="12" r="4.2" fill="#FFB800" fillOpacity={0.22} />
                <path d="M12 2.5v2.2M12 19.3v2.2M4.9 4.9l1.6 1.6M17.5 17.5l1.6 1.6M2.5 12h2.2M19.3 12h2.2M4.9 19.1l1.6-1.6M17.5 6.5l1.6-1.6" strokeLinecap="round" />
              </svg>
            ) : (
              <svg className="h-4 w-4" viewBox="0 0 24 24" fill="none" stroke="currentColor" strokeWidth={1.8}>
                <path d="M20 14.5A8 8 0 0 1 9.5 4a8.2 8.2 0 1 0 10.5 10.5Z" fill="#F97316" fillOpacity={0.18} strokeLinejoin="round" />
              </svg>
            )}
          </button>
        </div>
      </div>
    </header>
  );
}
