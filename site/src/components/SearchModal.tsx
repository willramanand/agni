import { useEffect, useMemo, useRef, useState } from "react";
import { useNavigate } from "react-router-dom";
import { DIAGNOSTIC_ERRORS } from "../generated/errors.ts";
import { DOC_MANIFEST } from "../generated/manifest.ts";
import { STD_MODULES, loadStdSymbols, type StdSymbolEntry } from "../generated/std-manifest.ts";

type SearchCategory = "all" | "manual" | "stdlib" | "errors";

interface SearchHit {
  key: string;
  category: Exclude<SearchCategory, "all">;
  badge: string;
  title: string;
  subtitle?: string;
  snippet: string;
  to: string;
  score: number;
}

interface SearchModalProps {
  open: boolean;
  onClose: () => void;
}

const CATEGORY_TABS: { id: SearchCategory; label: string }[] = [
  { id: "all", label: "All" },
  { id: "manual", label: "Manual" },
  { id: "stdlib", label: "Stdlib" },
  { id: "errors", label: "Errors" },
];

export function SearchModal({ open, onClose }: SearchModalProps) {
  const [query, setQuery] = useState("");
  const [category, setCategory] = useState<SearchCategory>("all");
  const [selected, setSelected] = useState(0);
  const [stdSymbols, setStdSymbols] = useState<StdSymbolEntry[] | null>(null);
  const inputRef = useRef<HTMLInputElement>(null);
  const navigate = useNavigate();

  useEffect(() => {
    if (!open) return;
    setQuery("");
    setSelected(0);
    window.setTimeout(() => inputRef.current?.focus(), 10);
    if (!stdSymbols) {
      void loadStdSymbols().then(setStdSymbols);
    }
  }, [open, stdSymbols]);

  const results = useMemo<SearchHit[]>(() => {
    const q = query.trim().toLowerCase();
    if (!q) {
      const defaults: SearchHit[] = [];
      if (category === "all" || category === "manual") {
        for (const doc of DOC_MANIFEST.slice(0, category === "all" ? 4 : 10)) {
          defaults.push({
            key: `doc-${doc.slug}`,
            category: "manual",
            badge: doc.num === "std" ? "REF" : `CH ${doc.num}`,
            title: doc.title,
            snippet: doc.summary,
            to: `/docs/${doc.slug}`,
            score: 1,
          });
        }
      }
      if (category === "all" || category === "stdlib") {
        for (const mod of STD_MODULES.slice(0, category === "all" ? 3 : 10)) {
          defaults.push({
            key: `mod-${mod.slug}`,
            category: "stdlib",
            badge: "MOD",
            title: mod.modulePath,
            snippet: mod.summary,
            to: `/std/${mod.slug}`,
            score: 1,
          });
        }
      }
      if (category === "all" || category === "errors") {
        for (const err of DIAGNOSTIC_ERRORS.slice(0, category === "all" ? 3 : 10)) {
          defaults.push({
            key: `err-${err.code}`,
            category: "errors",
            badge: err.code,
            title: err.code,
            snippet: err.explanation,
            to: `/errors/${err.code}`,
            score: 1,
          });
        }
      }
      return defaults;
    }

    const terms = q.split(/\s+/).filter(Boolean);
    const hits: SearchHit[] = [];

    if (category === "all" || category === "manual") {
      for (const doc of DOC_MANIFEST) {
        const titleLower = doc.title.toLowerCase();
        const bodyLower = doc.searchText.toLowerCase();
        let score = 0;
        let matchedHeading: { text: string; id: string } | undefined;

        for (const h of doc.toc) {
          if (terms.every((t) => h.text.toLowerCase().includes(t))) {
            matchedHeading = { text: h.text, id: h.id };
            score += 40;
            break;
          }
        }
        if (terms.every((t) => titleLower.includes(t))) score += 60;
        if (terms.every((t) => bodyLower.includes(t))) score += 15;
        if (doc.num.toLowerCase() === q) score += 50;

        if (score > 0) {
          let snippet = doc.summary;
          const idx = bodyLower.indexOf(terms[0]!);
          if (idx >= 0) {
            const start = Math.max(0, idx - 45);
            const end = Math.min(doc.searchText.length, idx + 115);
            snippet =
              (start > 0 ? "…" : "") +
              doc.searchText.slice(start, end) +
              (end < doc.searchText.length ? "…" : "");
          }
          hits.push({
            key: `doc-${doc.slug}-${matchedHeading?.id ?? "root"}`,
            category: "manual",
            badge: doc.num === "std" ? "REF" : `CH ${doc.num}`,
            title: doc.title,
            subtitle: matchedHeading?.text,
            snippet,
            to: `/docs/${doc.slug}${matchedHeading ? `#${matchedHeading.id}` : ""}`,
            score,
          });
        }
      }
    }

    if (category === "all" || category === "stdlib") {
      for (const mod of STD_MODULES) {
        const pathLower = mod.modulePath.toLowerCase();
        const sumLower = mod.summary.toLowerCase();
        let score = 0;
        if (pathLower === q || mod.slug === q) score += 100;
        else if (terms.every((t) => pathLower.includes(t))) score += 65;
        else if (terms.every((t) => sumLower.includes(t))) score += 20;

        if (score > 0) {
          hits.push({
            key: `mod-${mod.slug}`,
            category: "stdlib",
            badge: "MOD",
            title: mod.modulePath,
            snippet: mod.summary,
            to: `/std/${mod.slug}`,
            score,
          });
        }
      }

      if (stdSymbols) {
        let symMatches = 0;
        for (const sym of stdSymbols) {
          const nameLower = sym.name.toLowerCase();
          const fullLower = `${sym.modulePath}::${nameLower}`;
          let score = 0;
          if (nameLower === q) score += 95;
          else if (nameLower.startsWith(q)) score += 75;
          else if (terms.every((t) => nameLower.includes(t) || fullLower.includes(t))) score += 45;
          else if (terms.every((t) => sym.summary.toLowerCase().includes(t))) score += 12;

          if (score > 0) {
            hits.push({
              key: `sym-${sym.slug}-${sym.itemId}-${symMatches}`,
              category: "stdlib",
              badge: sym.kind.toUpperCase(),
              title: sym.name,
              subtitle: sym.modulePath,
              snippet: sym.summary || sym.signature,
              to: `/std/${sym.slug}#${sym.itemId}`,
              score,
            });
            symMatches++;
            if (symMatches >= 40) break;
          }
        }
      }
    }

    if (category === "all" || category === "errors") {
      for (const err of DIAGNOSTIC_ERRORS) {
        const codeLower = err.code.toLowerCase();
        const expLower = err.explanation.toLowerCase();
        let score = 0;
        if (codeLower === q) score += 120;
        else if (codeLower.startsWith(q)) score += 85;
        else if (terms.every((t) => codeLower.includes(t) || expLower.includes(t))) score += 40;

        if (score > 0) {
          hits.push({
            key: `err-${err.code}`,
            category: "errors",
            badge: err.code,
            title: `${err.code} (${err.severity})`,
            subtitle: err.chapters.length > 0 ? `Ch. ${err.chapters.map((c) => c.num).join(", ")}` : undefined,
            snippet: err.explanation,
            to: `/errors/${err.code}`,
            score,
          });
        }
      }
    }

    return hits.sort((a, b) => b.score - a.score).slice(0, 16);
  }, [query, category, stdSymbols]);

  useEffect(() => {
    setSelected(0);
  }, [query, category]);

  function openHit(hit: SearchHit) {
    navigate(hit.to);
    onClose();
  }

  if (!open) return null;

  return (
    <div
      className="fixed inset-0 z-50 flex items-start justify-center bg-black/70 backdrop-blur-sm px-4 pt-[10vh]"
      role="dialog"
      aria-modal="true"
      aria-label="Search Agni documentation"
      onClick={onClose}
    >
      <div
        className="w-full max-w-2xl overflow-hidden rounded-2xl border border-border-subtle bg-surface-elevated shadow-2xl"
        onClick={(e) => e.stopPropagation()}
      >
        <div className="flex items-center gap-3 border-b border-border-subtle px-4 py-3">
          <svg
            className="h-5 w-5 shrink-0 text-agni-orange"
            viewBox="0 0 24 24"
            fill="none"
            stroke="currentColor"
            strokeWidth={2}
          >
            <circle cx="11" cy="11" r="7" />
            <path d="m20 20-3.5-3.5" strokeLinecap="round" />
          </svg>
          <input
            ref={inputRef}
            type="search"
            value={query}
            onChange={(e) => setQuery(e.target.value)}
            onKeyDown={(e) => {
              if (e.key === "Escape") {
                onClose();
              } else if (e.key === "ArrowDown") {
                e.preventDefault();
                setSelected((s) => Math.min(results.length - 1, s + 1));
              } else if (e.key === "ArrowUp") {
                e.preventDefault();
                setSelected((s) => Math.max(0, s - 1));
              } else if (e.key === "Enter" && results[selected]) {
                e.preventDefault();
                openHit(results[selected]!);
              }
            }}
            placeholder="Search manual, std::ArrayList, E0204, ownership…"
            className="w-full bg-transparent text-sm text-text-primary placeholder:text-text-muted focus:outline-none"
          />
          <kbd className="rounded border border-border-subtle bg-surface px-1.5 py-0.5 font-mono text-[10px] text-text-muted">
            ESC
          </kbd>
        </div>

        {/* Category Filter Tabs */}
        <div className="flex items-center gap-1.5 border-b border-border-subtle bg-surface/60 px-4 py-2">
          {CATEGORY_TABS.map((tab) => {
            const active = category === tab.id;
            return (
              <button
                key={tab.id}
                type="button"
                onClick={() => setCategory(tab.id)}
                className={`rounded-lg px-2.5 py-1 font-mono text-xs transition ${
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

        <div className="max-h-[58vh] overflow-y-auto p-2">
          {results.length === 0 ? (
            <div className="px-4 py-10 text-center text-sm text-text-muted">
              No documentation matches &ldquo;{query}&rdquo;.
            </div>
          ) : (
            <ul className="space-y-1">
              {results.map((hit, idx) => {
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
                      <div className="flex items-center gap-2 min-w-0">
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
          )}
        </div>
      </div>
    </div>
  );
}
