import { useEffect, useMemo, useRef, useState } from "react";
import { useNavigate } from "react-router-dom";
import { catalogLoader } from "../data/catalog.ts";
import { ECOSYSTEM_GUIDES } from "../data/ecosystem.ts";
import { CURATED_EXAMPLES } from "../data/examples.ts";
import { DIAGNOSTIC_ERRORS } from "../generated/errors.ts";
import { DOC_MANIFEST } from "../generated/manifest.ts";
import { STD_MODULES, loadStdSymbols, type StdSymbolEntry } from "../generated/std-manifest.ts";
import { TOUR_MANIFEST } from "../generated/tour-manifest.ts";
import {
  REGISTRY_ORIGIN,
  groupSearchHits,
  isSafeUrl,
  searchAll,
  type CatalogState,
  type SearchCategory,
  type SearchHit,
} from "../lib/search.ts";

interface SearchModalProps {
  open: boolean;
  onClose: () => void;
}

const CATEGORY_TABS: { id: SearchCategory; label: string }[] = [
  { id: "all", label: "All" },
  { id: "tour", label: "Tour" },
  { id: "examples", label: "Examples" },
  { id: "manual", label: "Manual" },
  { id: "stdlib", label: "Stdlib" },
  { id: "packages", label: "Packages" },
  { id: "ecosystem", label: "Guides" },
  { id: "errors", label: "Errors" },
];

export function SearchModal({ open, onClose }: SearchModalProps) {
  const [query, setQuery] = useState("");
  const [category, setCategory] = useState<SearchCategory>("all");
  const [selected, setSelected] = useState(0);
  const [stdSymbols, setStdSymbols] = useState<StdSymbolEntry[] | null>(null);
  const [catalogState, setCatalogState] = useState<CatalogState>(() => catalogLoader.getSnapshot());
  const dialogRef = useRef<HTMLDialogElement>(null);
  const inputRef = useRef<HTMLInputElement>(null);
  const pressedOutsideRef = useRef(false);
  const navigate = useNavigate();

  // Sync native <dialog> modal state; browser handles top-layer, inert background, Esc, and focus return.
  useEffect(() => {
    const dialog = dialogRef.current;
    if (!dialog) return;

    if (open) {
      setQuery("");
      setSelected(0);
      if (!dialog.open) {
        dialog.showModal();
      }
      inputRef.current?.focus();

      // Trigger cached background catalog refresh once per open (never per keystroke).
      void catalogLoader.refresh().then((next) => {
        setCatalogState(next);
      });
    } else if (dialog.open) {
      dialog.close();
    }
  }, [open]);

  // Load stdlib symbols lazily without resetting query state when they arrive.
  useEffect(() => {
    if (!open || stdSymbols) return;
    void loadStdSymbols().then(setStdSymbols);
  }, [open, stdSymbols]);

  const ecosystemItems = useMemo(
    () =>
      ECOSYSTEM_GUIDES.map((g) => ({
        slug: g.slug,
        name: g.name,
        tagline: g.tagline,
        description: g.description,
        keywords: g.keywords,
      })),
    [],
  );

  const exampleItems = useMemo(
    () =>
      CURATED_EXAMPLES.map((ex) => ({
        slug: ex.slug,
        title: ex.title,
        goal: ex.goal,
        category: ex.category,
        filename: ex.filename,
        verificationStatus: ex.verificationStatus,
        keywords: ex.keywords,
      })),
    [],
  );

  const flatHits = useMemo<SearchHit[]>(() => {
    const raw = searchAll(
      query,
      category,
      {
        packages: catalogState.catalog.packages,
        ecosystem: ecosystemItems,
        examples: exampleItems,
        tour: TOUR_MANIFEST,
        docs: DOC_MANIFEST,
        stdModules: STD_MODULES,
        stdSymbols,
        errors: DIAGNOSTIC_ERRORS,
      },
      28,
    );
    // Keep keyboard order aligned with rendered grouped order.
    return groupSearchHits(raw).flatMap((g) => g.hits);
  }, [query, category, catalogState.catalog.packages, ecosystemItems, exampleItems, stdSymbols]);

  const groups = useMemo(() => groupSearchHits(flatHits), [flatHits]);

  useEffect(() => {
    setSelected(0);
  }, [query, category]);

  function openHit(hit: SearchHit) {
    if (!isSafeUrl(hit.to)) return;
    if (hit.external) {
      window.open(hit.to, "_blank", "noopener,noreferrer");
    } else {
      navigate(hit.to);
    }
    onClose();
  }

  function isPointerOutsideDialog(e: React.PointerEvent<HTMLDialogElement>, dialog: HTMLDialogElement) {
    const r = dialog.getBoundingClientRect();
    return e.clientX < r.left || e.clientX > r.right || e.clientY < r.top || e.clientY > r.bottom;
  }

  const registrySearchFallback = `${REGISTRY_ORIGIN}/packages${
    query.trim() ? `?q=${encodeURIComponent(query.trim())}` : ""
  }`;

  const statusText =
    flatHits.length === 0
      ? "No results found"
      : `${flatHits.length} ${flatHits.length === 1 ? "result" : "results"} in ${groups.length} ${
          groups.length === 1 ? "group" : "groups"
        }`;

  let flatIndex = 0;

  return (
    <dialog
      ref={dialogRef}
      aria-label="Search Agni documentation and packages"
      onCancel={(e) => {
        e.preventDefault();
        onClose();
      }}
      onClose={() => {
        if (open) onClose();
      }}
      onPointerDown={(e) => {
        const dialog = dialogRef.current;
        pressedOutsideRef.current = dialog ? isPointerOutsideDialog(e, dialog) : false;
      }}
      onPointerUp={(e) => {
        const dialog = dialogRef.current;
        if (dialog && pressedOutsideRef.current && isPointerOutsideDialog(e, dialog)) {
          onClose();
        }
        pressedOutsideRef.current = false;
      }}
      className="m-0 mx-auto mt-[8vh] w-[calc(100%-1.5rem)] max-w-2xl overflow-hidden rounded-2xl border border-border-subtle bg-surface-elevated p-0 text-text-primary shadow-2xl backdrop:bg-black/70 backdrop:backdrop-blur-sm"
    >
      <div className="flex items-center gap-3 border-b border-border-subtle px-4 py-3">
        <svg
          className="h-5 w-5 shrink-0 text-agni-orange"
          viewBox="0 0 24 24"
          fill="none"
          stroke="currentColor"
          strokeWidth={2}
          aria-hidden="true"
        >
          <circle cx="11" cy="11" r="7" />
          <path d="m20 20-3.5-3.5" strokeLinecap="round" />
        </svg>
        <input
          ref={inputRef}
          type="search"
          autoFocus
          value={query}
          onChange={(e) => setQuery(e.target.value)}
          onKeyDown={(e) => {
            if (e.key === "ArrowDown") {
              e.preventDefault();
              setSelected((s) => (flatHits.length > 0 ? Math.min(flatHits.length - 1, s + 1) : 0));
            } else if (e.key === "ArrowUp") {
              e.preventDefault();
              setSelected((s) => Math.max(0, s - 1));
            } else if (e.key === "Enter" && flatHits[selected]) {
              e.preventDefault();
              openHit(flatHits[selected]!);
            }
          }}
          placeholder="Search weft, web framework, SQL, std::collection::ArrayList, E0202…"
          aria-label="Search query"
          className="w-full bg-transparent text-sm text-text-primary placeholder:text-text-muted focus:outline-none"
        />
        <button
          type="button"
          onClick={onClose}
          aria-label="Close search"
          className="shrink-0 rounded border border-border-subtle bg-surface px-1.5 py-0.5 font-mono text-[10px] text-text-muted hover:text-text-primary transition"
        >
          ESC
        </button>
      </div>

      {/* Category Filter Tabs */}
      <div className="flex items-center gap-1.5 overflow-x-auto border-b border-border-subtle bg-surface/60 px-4 py-2">
        {CATEGORY_TABS.map((tab) => {
          const active = category === tab.id;
          return (
            <button
              key={tab.id}
              type="button"
              onClick={() => setCategory(tab.id)}
              aria-pressed={active}
              className={`shrink-0 rounded-lg px-2.5 py-1 font-mono text-xs transition ${
                active
                  ? "bg-agni-orange/15 font-semibold text-agni-orange ring-1 ring-agni-orange/40"
                  : "text-text-secondary hover:bg-surface-muted hover:text-text-primary"
              }`}
            >
              {tab.label}
            </button>
          );
        })}
      </div>

      <div aria-live="polite" className="sr-only">
        {statusText}
      </div>

      <div className="max-h-[58vh] overflow-y-auto p-2">
        {flatHits.length === 0 ? (
          <div className="px-4 py-10 text-center text-sm text-text-muted space-y-2">
            <p>No matches for &ldquo;{query}&rdquo;.</p>
            <a
              href={registrySearchFallback}
              target="_blank"
              rel="noreferrer"
              className="inline-flex items-center gap-1 text-xs font-semibold text-agni-orange hover:underline"
            >
              Search packages on pkg.agnilang.org ↗
            </a>
          </div>
        ) : (
          <div className="space-y-3">
            {groups.map((group) => (
              <section key={group.category} aria-label={group.label}>
                <div className="px-3 py-1 font-mono text-[11px] font-semibold uppercase tracking-wider text-text-muted">
                  {group.label}
                </div>
                <ul className="space-y-1">
                  {group.hits.map((hit) => {
                    const idx = flatIndex++;
                    const active = idx === selected;
                    return (
                      <li key={hit.key}>
                        <button
                          type="button"
                          onMouseEnter={() => setSelected(idx)}
                          onClick={() => openHit(hit)}
                          className={`w-full rounded-xl px-3.5 py-2.5 text-left transition ${
                            active
                              ? "bg-agni-orange/15 ring-1 ring-agni-orange/50"
                              : "hover:bg-surface-muted"
                          }`}
                        >
                          <div className="flex flex-wrap items-center gap-2 min-w-0">
                            <span className="shrink-0 rounded bg-surface px-1.5 py-0.5 font-mono text-[11px] font-semibold text-agni-orange">
                              {hit.badge}
                            </span>
                            <span className="truncate font-display text-sm font-semibold text-text-primary">
                              {hit.title}
                            </span>
                            {hit.subtitle ? (
                              <span className="truncate font-mono text-xs text-text-muted">
                                › {hit.subtitle}
                              </span>
                            ) : null}
                            <span className="ml-auto flex shrink-0 items-center gap-1.5">
                              {hit.version ? (
                                <span className="rounded border border-border-subtle bg-surface px-1.5 py-0.5 font-mono text-[10px] text-text-muted">
                                  {hit.version}
                                </span>
                              ) : null}
                              <span className="rounded bg-surface-muted px-1.5 py-0.5 font-mono text-[10px] text-text-secondary">
                                {hit.destination}
                                {hit.external ? " ↗" : ""}
                              </span>
                            </span>
                          </div>
                          {hit.snippet ? (
                            <p className="mt-1 line-clamp-2 text-xs text-text-secondary">
                              {hit.snippet}
                            </p>
                          ) : null}
                        </button>
                      </li>
                    );
                  })}
                </ul>
              </section>
            ))}
          </div>
        )}
      </div>

      {/* Footer status & fallback */}
      <div className="flex flex-wrap items-center justify-between gap-2 border-t border-border-subtle bg-surface/60 px-4 py-2 text-[11px] text-text-muted">
        <div className="flex items-center gap-2">
          <span>{statusText}</span>
          <span>·</span>
          <span>
            {catalogState.source === "live" || catalogState.source === "cache"
              ? "Live registry catalog"
              : "Pinned catalog"}
          </span>
        </div>
        {catalogState.refreshFailed ? (
          <a
            href={registrySearchFallback}
            target="_blank"
            rel="noreferrer"
            className="font-medium text-agni-orange hover:underline"
          >
            Live refresh unavailable — search pkg.agnilang.org ↗
          </a>
        ) : (
          <span className="hidden sm:inline font-mono">↑↓ navigate · Enter open · Esc close</span>
        )}
      </div>
    </dialog>
  );
}
