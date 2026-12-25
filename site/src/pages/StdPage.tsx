import { useEffect, useMemo, useState } from "react";
import { Link, useLocation, useParams } from "react-router-dom";
import { Breadcrumbs } from "../components/Breadcrumbs.tsx";
import { DocMarkdown } from "../components/DocMarkdown.tsx";
import {
  STD_MODULES,
  loadStdModule,
  loadStdSymbols,
  normalizeStdSlug,
  type StdDeprecatedInfo,
  type StdFieldOrVariant,
  type StdItem,
  type StdMethod,
  type StdModuleDoc,
  type StdModuleMeta,
  type StdSymbolEntry,
} from "../generated/std-manifest.ts";
import { highlightCode } from "../lib/highlight.tsx";
import { useInitialRouteData } from "../lib/initial-data.tsx";

const GITHUB_STDLIB_BASE = "https://github.com/willramanand/agni/blob/main/stdlib";

interface TreeNode {
  segment: string;
  fullPath: string;
  slug?: string;
  mod?: StdModuleMeta;
  children: TreeNode[];
}

function buildModuleTree(modules: StdModuleMeta[]): TreeNode[] {
  const root: TreeNode = { segment: "std", fullPath: "std", children: [] };
  const nodeMap = new Map<string, TreeNode>([["std", root]]);

  for (const mod of modules) {
    const parts = mod.modulePath.split("::");
    let current = root;
    let acc = parts[0]!;
    for (let i = 1; i < parts.length; i++) {
      acc += "::" + parts[i]!;
      let child = nodeMap.get(acc);
      if (!child) {
        child = { segment: parts[i]!, fullPath: acc, children: [] };
        nodeMap.set(acc, child);
        current.children.push(child);
      }
      current = child;
    }
    current.slug = mod.slug;
    current.mod = mod;
  }

  function sortTree(nodes: TreeNode[]) {
    nodes.sort((a, b) => a.segment.localeCompare(b.segment));
    for (const n of nodes) sortTree(n.children);
  }
  sortTree(root.children);
  return root.children;
}

const MODULE_TREE = buildModuleTree(STD_MODULES);
const STD_SLUG_SET = new Set(STD_MODULES.map((m) => m.slug));

const FEATURED_SLUGS = [
  "io",
  "fs",
  "collection/array_list",
  "collection/hash_map",
  "string",
  "result",
  "net",
  "http",
  "task",
  "sync",
  "ops",
  "memory",
  "crypto",
  "time",
  "sql",
  "process",
];

function badgeStyle(badge: string): string {
  switch (badge) {
    case "deprecated":
      return "border-amber-500/50 bg-amber-500/15 text-amber-700 dark:text-amber-300 font-semibold";
    case "unsafe":
      return "border-red-500/40 bg-red-500/10 text-red-400";
    case "fails":
      return "border-amber-500/40 bg-amber-500/10 text-amber-400";
    case "async":
      return "border-sky-500/40 bg-sky-500/10 text-sky-400";
    case "const":
      return "border-emerald-500/40 bg-emerald-500/10 text-emerald-400";
    case "extern C":
    case "C ABI":
      return "border-purple-500/40 bg-purple-500/10 text-purple-400";
    case "linear":
    case "ref":
      return "border-agni-orange/40 bg-agni-orange/10 text-agni-orange";
    default:
      return "border-border-subtle bg-surface-muted text-text-secondary";
  }
}

function DeprecatedBadge({ info }: { info?: StdDeprecatedInfo }) {
  if (!info) return null;
  return (
    <span
      className="inline-flex items-center gap-1 rounded border border-amber-500/50 bg-amber-500/15 px-1.5 py-0.5 font-mono text-[10px] font-semibold text-amber-700 dark:text-amber-300"
      title={info.note || "Deprecated"}
    >
      <span>Deprecated</span>
      {info.since ? <span className="opacity-80">since {info.since}</span> : null}
    </span>
  );
}

function DeprecatedCallout({ info }: { info?: StdDeprecatedInfo }) {
  if (!info || (!info.since && !info.note)) return null;
  return (
    <div className="mt-2.5 flex items-start gap-2 rounded-lg border border-amber-500/40 bg-amber-500/10 px-3 py-2 text-xs text-amber-800 dark:text-amber-200">
      <span className="shrink-0 font-mono font-semibold uppercase tracking-wide text-[10px] pt-0.5 text-amber-700 dark:text-amber-300">
        Deprecated{info.since ? ` (${info.since})` : ""}:
      </span>
      <span className="leading-relaxed">{info.note || "This item is deprecated."}</span>
    </div>
  );
}

function kindBadgeLabel(kind: StdItem["kind"]): string {
  return kind;
}

function kindColor(kind: StdItem["kind"] | "method"): string {
  switch (kind) {
    case "struct":
      return "text-amber-400 bg-amber-500/10 border-amber-500/30";
    case "enum":
      return "text-orange-400 bg-orange-500/10 border-orange-500/30";
    case "interface":
      return "text-sky-400 bg-sky-500/10 border-sky-500/30";
    case "fn":
    case "method":
      return "text-emerald-400 bg-emerald-500/10 border-emerald-500/30";
    case "const":
      return "text-purple-400 bg-purple-500/10 border-purple-500/30";
    case "type":
      return "text-pink-400 bg-pink-500/10 border-pink-500/30";
  }
}

function BadgeRow({ badges, hasDeprecated }: { badges: string[]; hasDeprecated?: boolean }) {
  const filtered = hasDeprecated ? badges.filter((b) => b !== "deprecated") : badges;
  if (!filtered.length) return null;
  return (
    <div className="flex flex-wrap items-center gap-1.5">
      {filtered.map((b) => (
        <span
          key={b}
          className={`rounded border px-1.5 py-0.5 font-mono text-[10px] font-medium ${badgeStyle(b)}`}
        >
          {b === "deprecated" ? "Deprecated" : b}
        </span>
      ))}
    </div>
  );
}

function SourceLink({ relPath, line }: { relPath: string; line: number }) {
  return (
    <a
      href={`${GITHUB_STDLIB_BASE}/${relPath}#L${line}`}
      target="_blank"
      rel="noreferrer"
      className="inline-flex items-center gap-1 rounded-md border border-border-subtle bg-surface px-2 py-0.5 font-mono text-[11px] text-text-muted hover:border-agni-orange/60 hover:text-agni-orange transition shrink-0"
      title={`View line ${line} in ${relPath}`}
    >
      <span>Source</span>
      <span className="text-[10px]">↗</span>
    </a>
  );
}

function SignatureBlock({ code }: { code: string }) {
  return (
    <pre className="overflow-x-auto rounded-lg border border-neutral-700/80 bg-neutral-900 px-3.5 py-2.5 font-mono text-xs sm:text-[13px] leading-relaxed text-neutral-100">
      <code>{highlightCode(code, "agni")}</code>
    </pre>
  );
}

function MemberRows({
  title,
  items,
  relPath,
}: {
  title: string;
  items: StdFieldOrVariant[];
  relPath: string;
}) {
  if (!items.length) return null;
  return (
    <div className="mt-4 space-y-2 border-t border-border-subtle/70 pt-3">
      <div className="font-mono text-[11px] font-semibold uppercase tracking-wider text-text-muted">
        {title} ({items.length})
      </div>
      <div className="space-y-2">
        {items.map((m) => (
          <div
            key={`${m.name}-${m.line}`}
            className="rounded-lg border border-border-subtle/60 bg-surface px-3 py-2"
          >
            <div className="flex items-start justify-between gap-2">
              <div className="flex flex-wrap items-center gap-2 min-w-0">
                <code className={`font-mono text-xs break-all ${m.deprecated ? "text-text-secondary line-through decoration-amber-500/60" : "text-text-primary"}`}>
                  {highlightCode(m.signature, "agni")}
                </code>
                <DeprecatedBadge info={m.deprecated} />
              </div>
              <SourceLink relPath={relPath} line={m.line} />
            </div>
            <DeprecatedCallout info={m.deprecated} />
            {m.docs ? (
              <div className="mt-1.5 text-xs text-text-secondary">
                <DocMarkdown content={m.docs} />
              </div>
            ) : null}
          </div>
        ))}
      </div>
    </div>
  );
}

function MethodRows({
  title,
  methods,
  relPath,
  prefixId,
}: {
  title: string;
  methods: StdMethod[];
  relPath: string;
  prefixId: string;
}) {
  if (!methods.length) return null;
  return (
    <div className="mt-4 space-y-2.5 border-t border-border-subtle/70 pt-3">
      <div className="font-mono text-[11px] font-semibold uppercase tracking-wider text-text-muted">
        {title} ({methods.length})
      </div>
      <div className="space-y-2.5">
        {methods.map((m, idx) => {
          const seenBefore = methods.slice(0, idx).filter((prev) => prev.name === m.name).length;
          const anchorId = seenBefore === 0 ? `${prefixId}.${m.name}` : `${prefixId}.${m.name}-${seenBefore + 1}`;
          return (
          <div
            key={`${m.name}-${m.line}-${idx}`}
            id={anchorId}
            className="scroll-mt-24 rounded-lg border border-border-subtle/70 bg-surface p-3"
          >
            <div className="flex flex-wrap items-center justify-between gap-2 mb-2">
              <div className="flex flex-wrap items-center gap-2 min-w-0">
                <a
                  href={`#${anchorId}`}
                  className={`font-mono text-sm font-semibold hover:text-agni-orange transition ${
                    m.deprecated ? "text-text-secondary line-through decoration-amber-500/60" : "text-text-primary"
                  }`}
                >
                  {m.name}
                </a>
                {m.interfaceName ? (
                  <span className="rounded border border-sky-500/35 bg-sky-500/10 px-1.5 py-0.5 font-mono text-[10px] text-sky-400">
                    impl {m.interfaceName}
                  </span>
                ) : null}
                <DeprecatedBadge info={m.deprecated} />
                <BadgeRow badges={m.badges} hasDeprecated={Boolean(m.deprecated)} />
              </div>
              <SourceLink relPath={relPath} line={m.line} />
            </div>
            <SignatureBlock code={m.signature} />
            <DeprecatedCallout info={m.deprecated} />
            {m.docs ? (
              <div className="mt-2.5 text-sm">
                <DocMarkdown content={m.docs} />
              </div>
            ) : null}
          </div>
          );
        })}
      </div>
    </div>
  );
}

function ItemCard({ item, relPath }: { item: StdItem; relPath: string }) {
  return (
    <article
      id={item.id}
      className="scroll-mt-24 rounded-xl border border-border-subtle bg-surface-elevated p-4 sm:p-5 transition hover:border-agni-orange/40"
    >
      <div className="flex flex-wrap items-center justify-between gap-2 mb-3">
        <div className="flex flex-wrap items-center gap-2 min-w-0">
          <span
            className={`rounded border px-2 py-0.5 font-mono text-[11px] font-semibold ${kindColor(item.kind)}`}
          >
            {kindBadgeLabel(item.kind)}
          </span>
          <a
            href={`#${item.id}`}
            className={`font-display text-lg font-bold hover:text-agni-orange transition ${
              item.deprecated ? "text-text-secondary line-through decoration-amber-500/60" : "text-text-primary"
            }`}
          >
            {item.name}
          </a>
          <DeprecatedBadge info={item.deprecated} />
          <BadgeRow badges={item.badges} hasDeprecated={Boolean(item.deprecated)} />
        </div>
        <SourceLink relPath={relPath} line={item.line} />
      </div>

      <SignatureBlock code={item.signature} />

      <DeprecatedCallout info={item.deprecated} />

      {item.impls && item.impls.length > 0 ? (
        <div className="mt-2.5 flex flex-wrap items-center gap-1.5 text-xs">
          <span className="font-mono text-[11px] text-text-muted">impl:</span>
          {item.impls.map((imp) => (
            <span
              key={imp}
              className="rounded border border-border-subtle bg-surface px-1.5 py-0.5 font-mono text-[11px] text-text-secondary"
            >
              {imp}
            </span>
          ))}
        </div>
      ) : null}

      {item.docs ? (
        <div className="mt-3">
          <DocMarkdown content={item.docs} />
        </div>
      ) : null}

      {item.fields && item.fields.length > 0 ? (
        <MemberRows title="Public Fields" items={item.fields} relPath={relPath} />
      ) : null}

      {item.variants && item.variants.length > 0 ? (
        <MemberRows title="Variants" items={item.variants} relPath={relPath} />
      ) : null}

      {item.methods && item.methods.length > 0 ? (
        <MethodRows
          title={item.kind === "interface" ? "Required & Provided Methods" : "Methods"}
          methods={item.methods}
          relPath={relPath}
          prefixId={item.id}
        />
      ) : null}
    </article>
  );
}

function SidebarTreeNode({
  node,
  activeSlug,
  expanded,
  onToggle,
}: {
  node: TreeNode;
  activeSlug: string;
  expanded: Set<string>;
  onToggle: (path: string) => void;
}) {
  const hasChildren = node.children.length > 0;
  const isOpen = expanded.has(node.fullPath);
  const isActive = node.slug === activeSlug;

  return (
    <li>
      <div className="flex items-center gap-1">
        {hasChildren ? (
          <button
            type="button"
            onClick={() => onToggle(node.fullPath)}
            aria-label={isOpen ? `Collapse ${node.fullPath}` : `Expand ${node.fullPath}`}
            className="flex h-6 w-5 shrink-0 items-center justify-center rounded text-text-muted hover:bg-surface-muted hover:text-text-primary transition"
          >
            <span className="font-mono text-[10px]">{isOpen ? "▾" : "▸"}</span>
          </button>
        ) : (
          <span className="w-5 shrink-0" />
        )}

        {node.slug ? (
          <Link
            to={`/std/${node.slug}`}
            className={`flex-1 truncate rounded-lg px-2 py-1 font-mono text-xs transition ${
              isActive
                ? "bg-agni-orange/15 font-semibold text-agni-orange"
                : "text-text-secondary hover:bg-surface-muted hover:text-text-primary"
            }`}
          >
            {node.segment}
          </Link>
        ) : (
          <button
            type="button"
            onClick={() => onToggle(node.fullPath)}
            className="flex-1 truncate rounded-lg px-2 py-1 text-left font-mono text-xs text-text-muted hover:bg-surface-muted hover:text-text-primary transition"
          >
            {node.segment}
          </button>
        )}
      </div>

      {hasChildren && isOpen ? (
        <ul className="ml-3 mt-0.5 space-y-0.5 border-l border-border-subtle/70 pl-1.5">
          {node.children.map((child) => (
            <SidebarTreeNode
              key={child.fullPath}
              node={child}
              activeSlug={activeSlug}
              expanded={expanded}
              onToggle={onToggle}
            />
          ))}
        </ul>
      ) : null}
    </li>
  );
}

export function StdPage() {
  const params = useParams();
  const location = useLocation();
  const initialData = useInitialRouteData();
  const rawWildcard = params["*"] ?? "";
  const activeSlug = rawWildcard ? normalizeStdSlug(rawWildcard) : "";

  const ssrModule =
    activeSlug && initialData?.pathname === `/std/${activeSlug}` && initialData.stdModule
      ? initialData.stdModule
      : null;

  const [mod, setMod] = useState<StdModuleDoc | null>(ssrModule);
  const [loading, setLoading] = useState(Boolean(activeSlug && !ssrModule));
  const [mobileNavOpen, setMobileNavOpen] = useState(false);
  const [treeFilter, setTreeFilter] = useState("");
  const [itemFilter, setItemFilter] = useState("");
  const [allSymbols, setAllSymbols] = useState<StdSymbolEntry[] | null>(null);
  const [expanded, setExpanded] = useState<Set<string>>(() => new Set(["std::collection", "std::io", "std::net"]));

  // Auto-expand ancestor segments for the active module
  useEffect(() => {
    if (!activeSlug) return;
    const parts = activeSlug.split("/");
    setExpanded((prev) => {
      const next = new Set(prev);
      let acc = "std";
      for (const p of parts) {
        acc += "::" + p;
        next.add(acc);
      }
      return next;
    });
  }, [activeSlug]);

  // Load module JSON
  useEffect(() => {
    if (!activeSlug) {
      setMod(null);
      setLoading(false);
      return;
    }
    if (ssrModule && ssrModule.slug === activeSlug) {
      setMod(ssrModule);
      setLoading(false);
      return;
    }
    let cancelled = false;
    setLoading(true);
    setMobileNavOpen(false);
    setItemFilter("");
    void loadStdModule(activeSlug).then((loaded) => {
      if (cancelled) return;
      setMod(loaded);
      setLoading(false);
    });
    return () => {
      cancelled = true;
    };
  }, [activeSlug, ssrModule]);

  // Lazy-load symbol index when user types in sidebar filter
  useEffect(() => {
    if (!treeFilter.trim() || allSymbols) return;
    void loadStdSymbols().then(setAllSymbols);
  }, [treeFilter, allSymbols]);

  // Hash scroll
  useEffect(() => {
    if (loading) return;
    if (location.hash) {
      const id = location.hash.slice(1);
      const el = document.getElementById(id);
      if (el) {
        el.scrollIntoView({ behavior: "smooth", block: "start" });
        return;
      }
    }
    window.scrollTo({ top: 0 });
  }, [loading, activeSlug, location.hash]);

  function toggleExpand(fullPath: string) {
    setExpanded((prev) => {
      const next = new Set(prev);
      if (next.has(fullPath)) next.delete(fullPath);
      else next.add(fullPath);
      return next;
    });
  }

  const filteredModules = useMemo(() => {
    const q = treeFilter.trim().toLowerCase();
    if (!q) return null;
    return STD_MODULES.filter(
      (m) => m.modulePath.toLowerCase().includes(q) || m.summary.toLowerCase().includes(q),
    ).slice(0, 40);
  }, [treeFilter]);

  const filteredSymbols = useMemo(() => {
    const q = treeFilter.trim().toLowerCase();
    if (!q || !allSymbols) return [];
    const exact: StdSymbolEntry[] = [];
    const partial: StdSymbolEntry[] = [];
    for (const sym of allSymbols) {
      const n = sym.name.toLowerCase();
      if (n === q || n.startsWith(q)) exact.push(sym);
      else if (n.includes(q)) partial.push(sym);
      if (exact.length + partial.length >= 30) break;
    }
    return [...exact, ...partial].slice(0, 25);
  }, [treeFilter, allSymbols]);

  const filterNeedle = itemFilter.trim().toLowerCase();
  const matchItem = (item: StdItem) =>
    !filterNeedle ||
    item.name.toLowerCase().includes(filterNeedle) ||
    item.signature.toLowerCase().includes(filterNeedle) ||
    (item.methods?.some((m) => m.name.toLowerCase().includes(filterNeedle)) ?? false);

  const visibleStructs = mod ? mod.structs.filter(matchItem) : [];
  const visibleEnums = mod ? mod.enums.filter(matchItem) : [];
  const visibleInterfaces = mod ? mod.interfaces.filter(matchItem) : [];
  const visibleTypes = mod ? mod.types.filter(matchItem) : [];
  const visibleFunctions = mod ? mod.functions.filter(matchItem) : [];
  const visibleConstants = mod ? mod.constants.filter(matchItem) : [];
  const visibleReexports = mod
    ? mod.reexports.filter(
        (r) => !filterNeedle || r.name.toLowerCase().includes(filterNeedle) || r.fullPath.toLowerCase().includes(filterNeedle),
      )
    : [];
  const visibleExtGroups = mod
    ? mod.extensionGroups
        .map((g) => ({
          owner: g.owner,
          methods: g.methods.filter(
            (m) =>
              !filterNeedle ||
              m.name.toLowerCase().includes(filterNeedle) ||
              g.owner.toLowerCase().includes(filterNeedle) ||
              m.signature.toLowerCase().includes(filterNeedle),
          ),
        }))
        .filter((g) => g.methods.length > 0)
    : [];

  const sidebarContent = (
    <div className="space-y-4">
      <div>
        <Link
          to="/std"
          className={`flex items-center justify-between rounded-lg px-2.5 py-2 font-display text-sm font-bold transition ${
            !activeSlug
              ? "bg-agni-orange/15 text-agni-orange"
              : "text-text-primary hover:bg-surface-muted"
          }`}
        >
          <span>std crate</span>
          <span className="font-mono text-[11px] font-normal text-text-muted">
            {STD_MODULES.length} mods
          </span>
        </Link>
      </div>

      <input
        type="search"
        value={treeFilter}
        onChange={(e) => setTreeFilter(e.target.value)}
        placeholder="Filter modules or symbols…"
        className="w-full rounded-lg border border-border-subtle bg-surface px-2.5 py-1.5 text-xs text-text-primary placeholder:text-text-muted focus:border-agni-orange focus:outline-none"
      />

      {filteredModules ? (
        <div className="space-y-4">
          <div>
            <div className="mb-1.5 px-1 font-mono text-[10px] font-semibold uppercase tracking-wider text-text-muted">
              Modules ({filteredModules.length})
            </div>
            <ul className="space-y-0.5">
              {filteredModules.map((m) => (
                <li key={m.slug}>
                  <Link
                    to={`/std/${m.slug}`}
                    className={`block truncate rounded-lg px-2 py-1 font-mono text-xs transition ${
                      m.slug === activeSlug
                        ? "bg-agni-orange/15 font-semibold text-agni-orange"
                        : "text-text-secondary hover:bg-surface-muted hover:text-text-primary"
                    }`}
                  >
                    {m.modulePath}
                  </Link>
                </li>
              ))}
            </ul>
          </div>

          {filteredSymbols.length > 0 ? (
            <div>
              <div className="mb-1.5 px-1 font-mono text-[10px] font-semibold uppercase tracking-wider text-text-muted">
                Symbols
              </div>
              <ul className="space-y-0.5">
                {filteredSymbols.map((s, i) => (
                  <li key={`${s.slug}-${s.itemId}-${i}`}>
                    <Link
                      to={`/std/${s.slug}#${s.itemId}`}
                      className="block rounded-lg px-2 py-1 text-xs hover:bg-surface-muted transition"
                    >
                      <div className="flex items-center gap-1.5">
                        <span className={`rounded border px-1 py-0.2 font-mono text-[9px] ${kindColor(s.kind)}`}>
                          {s.kind}
                        </span>
                        <span className="truncate font-mono text-text-primary">{s.name}</span>
                      </div>
                      <div className="truncate font-mono text-[10px] text-text-muted">
                        {s.modulePath}
                      </div>
                    </Link>
                  </li>
                ))}
              </ul>
            </div>
          ) : null}
        </div>
      ) : (
        <nav aria-label="Standard library modules">
          <ul className="space-y-0.5">
            {MODULE_TREE.map((node) => (
              <SidebarTreeNode
                key={node.fullPath}
                node={node}
                activeSlug={activeSlug}
                expanded={expanded}
                onToggle={toggleExpand}
              />
            ))}
          </ul>
        </nav>
      )}
    </div>
  );

  // Overview page when at /std
  const overviewMain = (
    <div className="space-y-8">
      <div>
        <div className="inline-flex items-center gap-2 rounded-md border border-agni-orange/35 bg-agni-orange/10 px-2.5 py-0.5 font-mono text-xs font-semibold text-agni-orange">
          Agni Standard Library · std
        </div>
        <h1 className="mt-3 font-display text-3xl sm:text-4xl font-bold tracking-tight text-text-primary">
          Standard Library Reference
        </h1>
        <p className="mt-2 max-w-2xl text-sm sm:text-base text-text-secondary">
          Complete API reference generated directly from all {STD_MODULES.length} modules under{" "}
          <code className="rounded bg-surface-muted px-1.5 py-0.5 font-mono text-xs">stdlib/</code>{" "}
          with full signatures, effect badges, doc comments, and source links.
        </p>
      </div>

      <div>
        <h2 className="mb-3 font-display text-lg font-bold text-text-primary">Core Modules</h2>
        <div className="grid gap-3 sm:grid-cols-2">
          {FEATURED_SLUGS.map((slug) => {
            const m = STD_MODULES.find((x) => x.slug === slug);
            if (!m) return null;
            return (
              <Link
                key={m.slug}
                to={`/std/${m.slug}`}
                className="group rounded-xl border border-border-subtle bg-surface-elevated p-4 transition hover:border-agni-orange/60"
              >
                <div className="flex items-center justify-between gap-2">
                  <span className="font-mono text-sm font-semibold text-agni-orange group-hover:underline">
                    {m.modulePath}
                  </span>
                  <span className="font-mono text-[11px] text-text-muted">
                    {m.counts.structs + m.counts.enums + m.counts.interfaces + m.counts.functions + m.counts.reexports} items
                  </span>
                </div>
                <p className="mt-1.5 line-clamp-2 text-xs text-text-secondary">{m.summary}</p>
              </Link>
            );
          })}
        </div>
      </div>

      <div>
        <h2 className="mb-3 font-display text-lg font-bold text-text-primary">
          All Modules ({STD_MODULES.length})
        </h2>
        <div className="divide-y divide-border-subtle/70 rounded-xl border border-border-subtle bg-surface-elevated">
          {STD_MODULES.map((m) => (
            <Link
              key={m.slug}
              to={`/std/${m.slug}`}
              className="flex flex-col gap-1 px-4 py-3 sm:flex-row sm:items-center sm:justify-between hover:bg-surface-muted/60 transition"
            >
              <span className="font-mono text-xs sm:text-sm font-semibold text-text-primary">
                {m.modulePath}
              </span>
              <span className="truncate text-xs text-text-secondary sm:max-w-md">{m.summary}</span>
            </Link>
          ))}
        </div>
      </div>
    </div>
  );

  const breadcrumbs = activeSlug ? activeSlug.split("/") : [];

  return (
    <div className="mx-auto max-w-7xl px-4 sm:px-6">
      <div className="flex items-center justify-between border-b border-border-subtle py-3 lg:hidden">
        <button
          type="button"
          onClick={() => setMobileNavOpen((o) => !o)}
          className="inline-flex items-center gap-2 rounded-lg border border-border-subtle bg-surface-elevated px-3 py-1.5 text-xs font-medium text-text-primary"
        >
          <span>{mobileNavOpen ? "Close modules" : "Stdlib modules"}</span>
        </button>
        {mod ? <span className="truncate pl-3 font-mono text-xs text-text-muted">{mod.modulePath}</span> : null}
      </div>

      {mobileNavOpen ? <div className="border-b border-border-subtle py-4 lg:hidden">{sidebarContent}</div> : null}

      <div className="grid gap-8 py-8 lg:grid-cols-[270px_minmax(0,1fr)] xl:grid-cols-[270px_minmax(0,1fr)_210px]">
        <aside className="hidden lg:block">
          <div className="sticky top-24 max-h-[calc(100vh-7rem)] overflow-y-auto pr-3">
            {sidebarContent}
          </div>
        </aside>

        <main id="main-content" className="min-w-0">
          {!activeSlug ? (
            overviewMain
          ) : loading ? (
            <div className="space-y-4 py-8">
              <div className="h-8 w-2/3 animate-pulse rounded-lg bg-surface-elevated" />
              <div className="h-4 w-full animate-pulse rounded bg-surface-elevated" />
              <div className="h-32 w-full animate-pulse rounded-xl bg-surface-elevated" />
            </div>
          ) : !mod ? (
            <div className="rounded-2xl border border-border-subtle bg-surface-elevated p-10 text-center">
              <h1 className="font-display text-2xl font-bold text-text-primary">Module not found</h1>
              <p className="mt-2 text-sm text-text-secondary">
                No standard library module matches <code>std::{activeSlug.replace(/\//g, "::")}</code>.
              </p>
              <Link to="/std" className="agni-btn-chamfer mt-6 px-5 py-2.5 text-sm">
                Browse Standard Library
              </Link>
            </div>
          ) : (
            <div className="space-y-8">
              {/* Module Header */}
              <div className="border-b border-border-subtle pb-6">
                <Breadcrumbs
                  items={[
                    { label: "Agni", to: "/" },
                    { label: "Standard Library", to: "/std" },
                    { label: mod.modulePath },
                  ]}
                />
                <div className="flex flex-wrap items-center justify-between gap-3">
                  <div className="flex flex-wrap items-center gap-1.5 font-mono text-xs text-text-muted">
                    <Link to="/std" className="hover:text-agni-orange transition">
                      std
                    </Link>
                    {breadcrumbs.map((seg, idx) => {
                      const segPath = breadcrumbs.slice(0, idx + 1).join("/");
                      const isLast = idx === breadcrumbs.length - 1;
                      const hasModulePage = STD_SLUG_SET.has(segPath);
                      return (
                        <span key={segPath} className="inline-flex items-center gap-1.5">
                          <span>::</span>
                          {isLast ? (
                            <span className="text-text-primary font-semibold">{seg}</span>
                          ) : hasModulePage ? (
                            <Link to={`/std/${segPath}`} className="hover:text-agni-orange transition">
                              {seg}
                            </Link>
                          ) : (
                            <span className="text-text-secondary">{seg}</span>
                          )}
                        </span>
                      );
                    })}
                  </div>
                  <a
                    href={`${GITHUB_STDLIB_BASE}/${mod.relPath}`}
                    target="_blank"
                    rel="noreferrer"
                    className="inline-flex items-center gap-1.5 rounded-lg border border-border-subtle bg-surface-elevated px-3 py-1 font-mono text-xs text-text-secondary hover:border-agni-orange/60 hover:text-agni-orange transition"
                  >
                    <span>Source</span>
                    <span>↗</span>
                  </a>
                </div>

                <h1 className="mt-3 font-mono text-2xl sm:text-3xl font-bold tracking-tight text-text-primary">
                  Module {mod.modulePath}
                </h1>

                {mod.docs ? (
                  <div className="mt-4">
                    <DocMarkdown content={mod.docs} />
                  </div>
                ) : null}

                <div className="mt-5 flex flex-wrap items-center justify-between gap-3">
                  <div className="flex flex-wrap gap-2 font-mono text-[11px] text-text-muted">
                    {mod.structs.length > 0 ? <a href="#structs" className="rounded bg-surface-elevated px-2 py-1 border border-border-subtle hover:border-agni-orange">Structs ({mod.structs.length})</a> : null}
                    {mod.enums.length > 0 ? <a href="#enums" className="rounded bg-surface-elevated px-2 py-1 border border-border-subtle hover:border-agni-orange">Enums ({mod.enums.length})</a> : null}
                    {mod.interfaces.length > 0 ? <a href="#interfaces" className="rounded bg-surface-elevated px-2 py-1 border border-border-subtle hover:border-agni-orange">Interfaces ({mod.interfaces.length})</a> : null}
                    {mod.types.length > 0 ? <a href="#types" className="rounded bg-surface-elevated px-2 py-1 border border-border-subtle hover:border-agni-orange">Types ({mod.types.length})</a> : null}
                    {mod.functions.length > 0 ? <a href="#functions" className="rounded bg-surface-elevated px-2 py-1 border border-border-subtle hover:border-agni-orange">Functions ({mod.functions.length})</a> : null}
                    {mod.constants.length > 0 ? <a href="#constants" className="rounded bg-surface-elevated px-2 py-1 border border-border-subtle hover:border-agni-orange">Constants ({mod.constants.length})</a> : null}
                    {mod.reexports.length > 0 ? <a href="#reexports" className="rounded bg-surface-elevated px-2 py-1 border border-border-subtle hover:border-agni-orange">Re-exports ({mod.reexports.length})</a> : null}
                  </div>
                  <input
                    type="search"
                    value={itemFilter}
                    onChange={(e) => setItemFilter(e.target.value)}
                    placeholder="Filter in module…"
                    className="w-full sm:w-56 rounded-lg border border-border-subtle bg-surface-elevated px-3 py-1.5 text-xs text-text-primary placeholder:text-text-muted focus:border-agni-orange focus:outline-none"
                  />
                </div>
              </div>

              {/* Re-exports */}
              {visibleReexports.length > 0 ? (
                <section id="reexports" className="scroll-mt-24 space-y-3">
                  <h2 className="font-display text-xl font-bold text-text-primary">Re-exports</h2>
                  <div className="grid gap-2 sm:grid-cols-2">
                    {visibleReexports.map((r) => (
                      <Link
                        key={`${r.fullPath}-${r.line}`}
                        to={`/std/${r.targetSlug}`}
                        className="flex items-center justify-between gap-2 rounded-lg border border-border-subtle bg-surface-elevated px-3 py-2 font-mono text-xs hover:border-agni-orange/60 transition"
                      >
                        <span className="truncate font-semibold text-agni-orange">{r.name}</span>
                        <span className="truncate text-[11px] text-text-muted">{r.targetModule}</span>
                      </Link>
                    ))}
                  </div>
                </section>
              ) : null}

              {visibleStructs.length > 0 ? (
                <section id="structs" className="scroll-mt-24 space-y-4">
                  <h2 className="font-display text-xl font-bold text-text-primary">Structs</h2>
                  {visibleStructs.map((item) => (
                    <ItemCard key={item.id} item={item} relPath={mod.relPath} />
                  ))}
                </section>
              ) : null}

              {visibleEnums.length > 0 ? (
                <section id="enums" className="scroll-mt-24 space-y-4">
                  <h2 className="font-display text-xl font-bold text-text-primary">Enums</h2>
                  {visibleEnums.map((item) => (
                    <ItemCard key={item.id} item={item} relPath={mod.relPath} />
                  ))}
                </section>
              ) : null}

              {visibleInterfaces.length > 0 ? (
                <section id="interfaces" className="scroll-mt-24 space-y-4">
                  <h2 className="font-display text-xl font-bold text-text-primary">Interfaces</h2>
                  {visibleInterfaces.map((item) => (
                    <ItemCard key={item.id} item={item} relPath={mod.relPath} />
                  ))}
                </section>
              ) : null}

              {visibleTypes.length > 0 ? (
                <section id="types" className="scroll-mt-24 space-y-4">
                  <h2 className="font-display text-xl font-bold text-text-primary">
                    Type Aliases &amp; Distinct Types
                  </h2>
                  {visibleTypes.map((item) => (
                    <ItemCard key={item.id} item={item} relPath={mod.relPath} />
                  ))}
                </section>
              ) : null}

              {visibleFunctions.length > 0 ? (
                <section id="functions" className="scroll-mt-24 space-y-4">
                  <h2 className="font-display text-xl font-bold text-text-primary">Functions</h2>
                  {visibleFunctions.map((item) => (
                    <ItemCard key={item.id} item={item} relPath={mod.relPath} />
                  ))}
                </section>
              ) : null}

              {visibleConstants.length > 0 ? (
                <section id="constants" className="scroll-mt-24 space-y-4">
                  <h2 className="font-display text-xl font-bold text-text-primary">Constants</h2>
                  {visibleConstants.map((item) => (
                    <ItemCard key={item.id} item={item} relPath={mod.relPath} />
                  ))}
                </section>
              ) : null}

              {visibleExtGroups.map((grp) => (
                <section key={grp.owner} className="space-y-3">
                  <h2 className="font-display text-xl font-bold text-text-primary">
                    Methods on <code className="font-mono text-agni-orange">{grp.owner}</code>
                  </h2>
                  <MethodRows
                    title="Implementations"
                    methods={grp.methods}
                    relPath={mod.relPath}
                    prefixId={`ext.${grp.owner}`}
                  />
                </section>
              ))}
            </div>
          )}
        </main>

        {/* Right On-this-page Outline */}
        <aside className="hidden xl:block">
          {mod ? (
            <div className="sticky top-24 max-h-[calc(100vh-7rem)] overflow-y-auto border-l border-border-subtle pl-4 text-xs">
              <div className="mb-2.5 font-mono text-[11px] font-semibold uppercase tracking-wider text-text-muted">
                Items in module
              </div>
              <ul className="space-y-1">
                {[...mod.structs, ...mod.enums, ...mod.interfaces, ...mod.types, ...mod.functions, ...mod.constants].map((item) => (
                  <li key={item.id}>
                    <a
                      href={`#${item.id}`}
                      className="flex items-center gap-1.5 truncate py-0.5 text-text-secondary hover:text-agni-orange transition"
                    >
                      <span className="font-mono text-[10px] text-text-muted">{item.kind}</span>
                      <span className="truncate font-mono">{item.name}</span>
                    </a>
                  </li>
                ))}
              </ul>
            </div>
          ) : null}
        </aside>
      </div>
    </div>
  );
}
