import { useState } from "react";
import type { FormEvent } from "react";
import { Link, NavLink, useLocation, useNavigate } from "react-router-dom";
import { useLogout, useMe } from "../../api/hooks.ts";
import { useToast } from "../../context/ToastContext.tsx";
import { GitHubIcon, SearchIcon } from "../ui/Icons.tsx";
import { AgniLogo } from "../ui/Logo.tsx";
import { ThemeToggle } from "../ui/ThemeToggle.tsx";

export function Header() {
  const [query, setQuery] = useState("");
  const navigate = useNavigate();
  const location = useLocation();
  const { data: me, isLoading: meLoading } = useMe();
  const logout = useLogout();
  const { pushToast } = useToast();

  function handleSearchSubmit(event: FormEvent) {
    event.preventDefault();
    const trimmed = query.trim();
    navigate(trimmed ? `/packages?q=${encodeURIComponent(trimmed)}` : "/packages");
  }

  function handleSignOut() {
    logout.mutate(undefined, {
      onSuccess: () => {
        pushToast("Signed out", "info");
        if (location.pathname.startsWith("/dashboard")) {
          navigate("/");
        }
      },
      onError: (err) => {
        pushToast("Sign out failed", "error", err.message);
      },
    });
  }

  const returnTo = `${location.pathname}${location.search}`;
  const signInHref = `/auth/github/start?return_to=${encodeURIComponent(
    returnTo.startsWith("/") && !returnTo.startsWith("//") ? returnTo : "/dashboard",
  )}`;

  return (
    <header className="sticky top-0 z-40 border-b border-border-subtle bg-surface/85 backdrop-blur-md">
      <div className="mx-auto flex h-16 max-w-6xl items-center justify-between gap-4 px-4 sm:px-6">
        <div className="flex items-center gap-6">
          <Link to="/" className="shrink-0 focus:outline-none">
            <AgniLogo size={34} />
          </Link>
          <nav className="hidden md:flex items-center gap-1" aria-label="Primary navigation">
            <NavLink
              to="/packages"
              className={({ isActive }) =>
                `rounded-lg px-3 py-1.5 text-sm font-medium transition ${
                  isActive
                    ? "bg-surface-muted text-text-primary"
                    : "text-text-secondary hover:text-text-primary hover:bg-surface-muted/60"
                }`
              }
            >
              Packages
            </NavLink>
            <NavLink
              to="/dashboard"
              className={({ isActive }) =>
                `rounded-lg px-3 py-1.5 text-sm font-medium transition ${
                  isActive
                    ? "bg-surface-muted text-text-primary"
                    : "text-text-secondary hover:text-text-primary hover:bg-surface-muted/60"
                }`
              }
            >
              Dashboard
            </NavLink>
            <NavLink
              to="/docs/publishing"
              className={({ isActive }) =>
                `rounded-lg px-3 py-1.5 text-sm font-medium transition ${
                  isActive
                    ? "bg-surface-muted text-text-primary"
                    : "text-text-secondary hover:text-text-primary hover:bg-surface-muted/60"
                }`
              }
            >
              Docs
            </NavLink>
          </nav>
        </div>

        <form onSubmit={handleSearchSubmit} className="hidden sm:flex flex-1 max-w-sm">
          <div className="relative w-full">
            <SearchIcon className="pointer-events-none absolute left-3 top-1/2 h-4 w-4 -translate-y-1/2 text-text-muted" />
            <input
              type="search"
              value={query}
              onChange={(event) => setQuery(event.target.value)}
              placeholder="Search packages..."
              aria-label="Search packages"
              className="w-full rounded-lg border border-border-subtle bg-surface-elevated py-1.5 pl-9 pr-3 text-sm text-text-primary placeholder:text-text-muted focus:border-agni-orange focus:outline-none focus:ring-2 focus:ring-agni-crimson/40"
            />
          </div>
        </form>

        <div className="flex items-center gap-2 sm:gap-2.5 shrink-0">
          <ThemeToggle />
          {meLoading ? (
            <div className="h-9 w-20 sm:w-24 animate-pulse rounded-lg bg-surface-muted" />
          ) : me ? (
            <div className="flex items-center gap-1.5 sm:gap-2 min-w-0">
              <Link
                to="/dashboard"
                className="agni-gradient-border inline-flex items-center gap-1.5 rounded-lg px-2.5 sm:px-3 py-1.5 text-xs font-mono font-medium text-text-primary hover:brightness-105 transition max-w-[130px] sm:max-w-none truncate"
              >
                <span className="h-2 w-2 shrink-0 rounded-full bg-emerald-400" aria-hidden="true" />
                <span className="truncate">@{me.github_login}</span>
              </Link>
              <button
                type="button"
                onClick={handleSignOut}
                disabled={logout.isPending}
                className="rounded-lg border border-border-subtle px-2 sm:px-2.5 py-1.5 text-xs font-medium text-text-secondary hover:text-text-primary hover:bg-surface-muted transition shrink-0"
              >
                Sign out
              </button>
            </div>
          ) : (
            <a href={signInHref} className="agni-btn-chamfer px-3 sm:px-3.5 py-2 text-xs sm:text-sm whitespace-nowrap">
              <GitHubIcon className="h-4 w-4 shrink-0" />
              <span>Sign in</span>
            </a>
          )}
        </div>
      </div>

      {/* Mobile navigation strip */}
      <nav
        className="flex md:hidden items-center gap-1 border-t border-border-subtle/70 px-4 py-1.5 bg-surface/95"
        aria-label="Mobile navigation"
      >
        <NavLink
          to="/packages"
          className={({ isActive }) =>
            `rounded-md px-2.5 py-1 text-xs font-medium transition ${
              isActive
                ? "bg-surface-muted text-text-primary"
                : "text-text-secondary hover:text-text-primary"
            }`
          }
        >
          Packages
        </NavLink>
        <NavLink
          to="/dashboard"
          className={({ isActive }) =>
            `rounded-md px-2.5 py-1 text-xs font-medium transition ${
              isActive
                ? "bg-surface-muted text-text-primary"
                : "text-text-secondary hover:text-text-primary"
            }`
          }
        >
          Dashboard
        </NavLink>
        <NavLink
          to="/docs/publishing"
          className={({ isActive }) =>
            `rounded-md px-2.5 py-1 text-xs font-medium transition ${
              isActive
                ? "bg-surface-muted text-text-primary"
                : "text-text-secondary hover:text-text-primary"
            }`
          }
        >
          Docs
        </NavLink>
      </nav>
    </header>
  );
}
