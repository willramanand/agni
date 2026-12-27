import { useEffect, useId, useRef, useState } from "react";
import { Link, NavLink, useLocation } from "react-router-dom";
import { useTheme } from "../context/ThemeContext.tsx";

interface HeaderProps {
  onOpenSearch: () => void;
}

const PRIMARY_LINKS = [
  { to: "/tour", label: "Tour", end: false, aliases: [] as string[] },
  { to: "/docs", label: "Manual", end: false, aliases: ["/manual"] },
  { to: "/examples", label: "Examples", end: false, aliases: [] as string[] },
  { to: "/std", label: "Stdlib", end: false, aliases: [] as string[] },
  { to: "/play", label: "Playground", end: true, aliases: [] as string[] },
  { to: "/ecosystem", label: "Ecosystem", end: false, aliases: [] as string[] },
  { to: "/install", label: "Install", end: true, aliases: [] as string[] },
] as const;

export function Header({ onOpenSearch }: HeaderProps) {
  const { theme, toggle } = useTheme();
  const [menuOpen, setMenuOpen] = useState(false);
  const menuId = useId();
  const toggleBtnRef = useRef<HTMLButtonElement>(null);
  const { pathname } = useLocation();

  useEffect(() => {
    setMenuOpen(false);
  }, [pathname]);

  useEffect(() => {
    if (!menuOpen) return;
    function onKeyDown(e: KeyboardEvent) {
      if (e.key === "Escape") {
        e.preventDefault();
        setMenuOpen(false);
        toggleBtnRef.current?.focus();
      }
    }
    window.addEventListener("keydown", onKeyDown);
    return () => window.removeEventListener("keydown", onKeyDown);
  }, [menuOpen]);

  const isItemActive = (item: (typeof PRIMARY_LINKS)[number], routerActive: boolean) =>
    routerActive || item.aliases.some((alias) => pathname === alias || pathname.startsWith(`${alias}/`));

  const navClass = (item: (typeof PRIMARY_LINKS)[number]) => ({ isActive }: { isActive: boolean }) =>
    `whitespace-nowrap border-b-2 py-1 text-sm font-medium transition ${
      isItemActive(item, isActive)
        ? "border-agni-orange text-agni-orange"
        : "border-transparent text-text-secondary hover:text-text-primary"
    }`;

  const mobileLinkClass = (active: boolean) =>
    `flex items-center justify-between rounded-lg px-3 py-2.5 text-sm font-medium transition ${
      active
        ? "bg-agni-orange/15 text-agni-orange ring-1 ring-agni-orange/40"
        : "text-text-secondary hover:bg-surface-muted hover:text-text-primary"
    }`;

  const mobileNavClass = ({ isActive }: { isActive: boolean }) => mobileLinkClass(isActive);

  return (
    <header className="sticky top-0 z-40 border-b border-border-subtle bg-surface/90 backdrop-blur-md">
      <div className="mx-auto flex h-16 max-w-7xl items-center justify-between gap-2 px-3 sm:gap-4 sm:px-6">
        <div className="flex min-w-0 items-center gap-5 lg:gap-7">
          <Link
            to="/"
            className="inline-flex shrink-0 items-center select-none"
            aria-label="Agni home"
          >
            <img
              src="/agni-wordmark-light.png"
              alt="Agni"
              width={58}
              height={36}
              className="block dark:hidden h-8 sm:h-9 w-auto shrink-0 object-contain"
            />
            <img
              src="/agni-wordmark-dark.png"
              alt="Agni"
              width={58}
              height={36}
              className="hidden dark:block h-8 sm:h-9 w-auto shrink-0 object-contain"
            />
          </Link>

          <nav className="hidden lg:flex items-center gap-5" aria-label="Primary">
            {PRIMARY_LINKS.map((item) => (
              <NavLink key={item.to} to={item.to} end={item.end} className={navClass(item)}>
                {item.label}
              </NavLink>
            ))}
            <a
              href="https://pkg.agnilang.org"
              target="_blank"
              rel="noreferrer"
              className="inline-flex shrink-0 items-center gap-1 whitespace-nowrap py-1 text-sm font-medium text-text-secondary hover:text-text-primary transition"
            >
              <span>Registry</span>
              <span className="text-[11px] text-text-muted" aria-hidden="true">↗</span>
            </a>
            <a
              href="https://github.com/willramanand/agni"
              target="_blank"
              rel="noreferrer"
              className="inline-flex shrink-0 items-center gap-1 whitespace-nowrap py-1 text-sm font-medium text-text-secondary hover:text-text-primary transition"
            >
              <span>GitHub</span>
              <span className="text-[11px] text-text-muted" aria-hidden="true">↗</span>
            </a>
          </nav>
        </div>

        <div className="flex shrink-0 items-center gap-2">
          <button
            type="button"
            onClick={onOpenSearch}
            aria-label="Search Agni documentation, packages, and errors"
            className="inline-flex h-9 items-center gap-2 rounded-lg border border-border-subtle bg-surface-elevated px-2.5 sm:px-3 text-xs text-text-muted hover:border-agni-orange/60 hover:text-text-primary transition"
          >
            <svg
              className="h-3.5 w-3.5 shrink-0 text-agni-orange"
              viewBox="0 0 24 24"
              fill="none"
              stroke="currentColor"
              strokeWidth={2}
              aria-hidden="true"
            >
              <circle cx="11" cy="11" r="7" />
              <path d="m20 20-3.5-3.5" strokeLinecap="round" />
            </svg>
            <span className="hidden sm:inline">Search</span>
            <kbd className="hidden md:inline rounded border border-border-subtle bg-surface px-1.5 py-0.5 font-mono text-[10px]">
              Ctrl K
            </kbd>
          </button>

          <button
            type="button"
            onClick={toggle}
            aria-label={`Switch to ${theme === "dark" ? "light" : "dark"} mode`}
            className="inline-flex h-9 w-9 shrink-0 items-center justify-center rounded-lg border border-border-subtle bg-surface-elevated text-text-secondary hover:border-agni-orange/60 hover:text-text-primary transition"
          >
            {theme === "dark" ? (
              <svg className="h-4 w-4" viewBox="0 0 24 24" fill="none" stroke="currentColor" strokeWidth={1.8} aria-hidden="true">
                <circle cx="12" cy="12" r="4.2" fill="#FFB800" fillOpacity={0.22} />
                <path d="M12 2.5v2.2M12 19.3v2.2M4.9 4.9l1.6 1.6M17.5 17.5l1.6 1.6M2.5 12h2.2M19.3 12h2.2M4.9 19.1l1.6-1.6M17.5 6.5l1.6-1.6" strokeLinecap="round" />
              </svg>
            ) : (
              <svg className="h-4 w-4" viewBox="0 0 24 24" fill="none" stroke="currentColor" strokeWidth={1.8} aria-hidden="true">
                <path d="M20 14.5A8 8 0 0 1 9.5 4a8.2 8.2 0 1 0 10.5 10.5Z" fill="#F97316" fillOpacity={0.18} strokeLinejoin="round" />
              </svg>
            )}
          </button>

          <button
            ref={toggleBtnRef}
            type="button"
            onClick={() => setMenuOpen((prev) => !prev)}
            aria-expanded={menuOpen}
            aria-controls={menuId}
            aria-label={menuOpen ? "Close navigation menu" : "Open navigation menu"}
            className="inline-flex lg:hidden h-9 w-9 shrink-0 items-center justify-center rounded-lg border border-border-subtle bg-surface-elevated text-text-secondary hover:border-agni-orange/60 hover:text-text-primary transition"
          >
            {menuOpen ? (
              <svg className="h-4 w-4" viewBox="0 0 24 24" fill="none" stroke="currentColor" strokeWidth={2} aria-hidden="true">
                <path d="M6 6l12 12M18 6 6 18" strokeLinecap="round" />
              </svg>
            ) : (
              <svg className="h-4 w-4" viewBox="0 0 24 24" fill="none" stroke="currentColor" strokeWidth={2} aria-hidden="true">
                <path d="M4 7h16M4 12h16M4 17h16" strokeLinecap="round" />
              </svg>
            )}
          </button>
        </div>
      </div>

      {menuOpen ? (
        <nav
          id={menuId}
          aria-label="Mobile navigation"
          className="border-t border-border-subtle bg-surface-elevated lg:hidden"
        >
          <div className="mx-auto max-w-7xl space-y-1 px-3 py-3 sm:px-6">
            {PRIMARY_LINKS.map((item) => (
              <NavLink
                key={item.to}
                to={item.to}
                end={item.end}
                className={({ isActive }) => mobileLinkClass(isItemActive(item, isActive))}
              >
                <span>{item.label}</span>
              </NavLink>
            ))}
            <div className="grid grid-cols-2 gap-2 border-t border-border-subtle pt-3 mt-2">
              <NavLink to="/learn" className={mobileNavClass}>
                <span>Learn</span>
              </NavLink>
              <NavLink to="/errors" className={mobileNavClass}>
                <span>Errors</span>
              </NavLink>
              <NavLink to="/releases" className={mobileNavClass}>
                <span>Releases</span>
              </NavLink>
              <NavLink to="/support" className={mobileNavClass}>
                <span>Support</span>
              </NavLink>
              <NavLink to="/why" className={mobileNavClass}>
                <span>Why Agni</span>
              </NavLink>
            </div>
            <div className="flex items-center gap-2 border-t border-border-subtle pt-3 mt-2">
              <a
                href="https://pkg.agnilang.org"
                target="_blank"
                rel="noreferrer"
                className="flex-1 rounded-lg border border-border-subtle bg-surface px-3 py-2 text-center text-xs font-medium text-text-primary hover:border-agni-orange/60 transition"
              >
                Registry ↗
              </a>
              <a
                href="https://github.com/willramanand/agni"
                target="_blank"
                rel="noreferrer"
                className="flex-1 rounded-lg border border-border-subtle bg-surface px-3 py-2 text-center text-xs font-medium text-text-primary hover:border-agni-orange/60 transition"
              >
                GitHub ↗
              </a>
            </div>
          </div>
        </nav>
      ) : null}
    </header>
  );
}
