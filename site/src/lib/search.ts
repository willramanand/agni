export type PackageCategory =
  | "web"
  | "database"
  | "cli"
  | "graphics"
  | "desktop-ui"
  | "services"
  | "networking";

export interface CatalogPackage {
  name: string;
  version: string;
  description: string;
  category: PackageCategory | string;
  keywords: string[];
  official: boolean;
  url: string;
}

export interface RegistryCatalog {
  schema_version: 1;
  generated_at?: string;
  source?: string;
  packages: CatalogPackage[];
}

export type SearchCategory =
  | "all"
  | "tour"
  | "packages"
  | "ecosystem"
  | "examples"
  | "manual"
  | "stdlib"
  | "errors";

export type SearchHitCategory = Exclude<SearchCategory, "all">;

export interface SearchHit {
  key: string;
  category: SearchHitCategory;
  badge: string;
  title: string;
  subtitle?: string;
  snippet: string;
  to: string;
  external: boolean;
  destination: string;
  version?: string;
  score: number;
}

export interface SearchResultGroup {
  category: SearchHitCategory;
  label: string;
  hits: SearchHit[];
}

export interface SearchDocItem {
  slug: string;
  num: string;
  title: string;
  summary: string;
  toc: { text: string; id: string }[];
  searchText: string;
}

export interface SearchStdModule {
  slug: string;
  modulePath: string;
  summary: string;
}

export interface SearchStdSymbol {
  name: string;
  kind: string;
  modulePath: string;
  slug: string;
  itemId: string;
  signature: string;
  summary: string;
}

export interface SearchErrorItem {
  code: string;
  severity: string;
  explanation: string;
  chapters: { num: string }[];
}

export interface SearchEcosystemItem {
  slug: string;
  name: string;
  tagline: string;
  description: string;
  keywords: string[];
}

export interface SearchTourItem {
  slug: string;
  num: string;
  title: string;
  summary: string;
  toc: { text: string; id: string }[];
  searchText: string;
}

export interface SearchExampleItem {
  slug: string;
  title: string;
  goal: string;
  category?: string;
  filename?: string;
  verificationStatus: string;
  keywords: string[];
}

export interface SearchInputs {
  packages: CatalogPackage[];
  ecosystem?: SearchEcosystemItem[];
  examples?: SearchExampleItem[];
  tour?: SearchTourItem[];
  docs: SearchDocItem[];
  stdModules: SearchStdModule[];
  stdSymbols?: SearchStdSymbol[] | null;
  errors: SearchErrorItem[];
}

export interface CatalogState {
  catalog: RegistryCatalog;
  source: "pinned" | "live" | "cache";
  refreshFailed: boolean;
}

export const REGISTRY_ORIGIN = "https://pkg.agnilang.org";
export const LIVE_CATALOG_URL = "https://pkg.agnilang.org/api/v1/catalog.json";

export const GROUP_ORDER: readonly { category: SearchHitCategory; label: string }[] = [
  { category: "packages", label: "Packages" },
  { category: "ecosystem", label: "Ecosystem Guides" },
  { category: "tour", label: "Language Tour" },
  { category: "examples", label: "Examples" },
  { category: "manual", label: "Technical Manual" },
  { category: "stdlib", label: "Standard Library" },
  { category: "errors", label: "Diagnostics" },
];

export const SYNONYM_MAP: Record<string, string[]> = {
  "web framework": ["weft", "http", "router"],
  "web api": ["weft", "http", "router", "web-api-weft"],
  "http framework": ["weft"],
  "rest api": ["weft", "validate"],
  sql: ["warp", "sql-sqlite", "sql-wire", "sql-odbc", "sql-table", "sqlite-warp"],
  sqlite: ["sql-sqlite", "warp", "sqlite-warp"],
  database: ["warp", "sql-sqlite", "sql-wire", "sql-odbc", "sql-table"],
  "desktop ui": ["seam", "veyl", "rhift"],
  gui: ["seam", "veyl", "rhift"],
  ui: ["veyl", "seam", "rhift"],
  uix: ["veyl"],
  windowing: ["seam"],
  graphics: ["rhift"],
  rendering: ["rhift"],
  "command line": ["cord", "cli-cord"],
  cli: ["cord", "cli-cord"],
  "background jobs": ["jobs", "spool"],
  validation: ["validate"],
  metrics: ["tally"],
  templates: ["loom"],
  "http/3": ["http3", "quic"],
  "object storage": ["s3"],
  email: ["smtp"],
  cache: ["redis"],
};

const CONTROL_CHAR_RE = /[\u0000-\u001f\u007f]/;

export function isSafeExternalRegistryUrl(raw: string): boolean {
  if (typeof raw !== "string" || !raw || raw !== raw.trim()) return false;
  if (CONTROL_CHAR_RE.test(raw) || raw.includes("\\")) return false;
  try {
    const parsed = new URL(raw);
    if (parsed.protocol !== "https:") return false;
    if (parsed.origin !== REGISTRY_ORIGIN) return false;
    if (parsed.username || parsed.password) return false;
    return true;
  } catch {
    return false;
  }
}

export function isSafeUrl(raw: string): boolean {
  if (typeof raw !== "string" || !raw || raw !== raw.trim()) return false;
  if (CONTROL_CHAR_RE.test(raw) || raw.includes("\\")) return false;
  if (raw.startsWith("/")) {
    if (raw.startsWith("//")) return false;
    try {
      const parsed = new URL(raw, REGISTRY_ORIGIN);
      if (parsed.origin !== REGISTRY_ORIGIN) return false;
      if (!parsed.pathname.startsWith("/") || parsed.pathname.startsWith("//")) return false;
      return true;
    } catch {
      return false;
    }
  }
  return isSafeExternalRegistryUrl(raw);
}

export function validateCatalog(raw: unknown): RegistryCatalog | null {
  if (!raw || typeof raw !== "object") return null;
  const obj = raw as Record<string, unknown>;
  if (obj.schema_version !== 1) return null;
  if (!Array.isArray(obj.packages)) return null;

  const packages: CatalogPackage[] = [];
  for (const item of obj.packages) {
    if (!item || typeof item !== "object") return null;
    const pkg = item as Record<string, unknown>;
    if (typeof pkg.name !== "string" || !pkg.name.trim()) return null;
    if (typeof pkg.description !== "string" || !pkg.description.trim()) return null;
    const version = typeof pkg.version === "string" && pkg.version.trim() ? pkg.version.trim() : "0.3.0";
    const category = typeof pkg.category === "string" && pkg.category.trim() ? pkg.category.trim() : "services";
    const official = pkg.official === true;
    const rawUrl =
      typeof pkg.url === "string" && pkg.url.trim()
        ? pkg.url.trim()
        : `${REGISTRY_ORIGIN}/packages/${encodeURIComponent(pkg.name.trim())}`;
    if (!isSafeExternalRegistryUrl(rawUrl)) return null;
    const keywords = Array.isArray(pkg.keywords)
      ? pkg.keywords.filter((k): k is string => typeof k === "string" && k.trim().length > 0)
      : [];

    packages.push({
      name: pkg.name.trim(),
      version,
      description: pkg.description.trim(),
      category,
      keywords,
      official,
      url: rawUrl,
    });
  }

  return {
    schema_version: 1,
    generated_at: typeof obj.generated_at === "string" ? obj.generated_at : undefined,
    source: typeof obj.source === "string" ? obj.source : undefined,
    packages,
  };
}

export function createCatalogLoader(options: {
  fallback: RegistryCatalog;
  fetchImpl?: typeof fetch;
  url?: string;
  ttlMs?: number;
}) {
  const url = options.url ?? LIVE_CATALOG_URL;
  const ttlMs = options.ttlMs ?? 5 * 60 * 1000;
  let lastKnownGood: RegistryCatalog = options.fallback;
  let source: "pinned" | "live" | "cache" = "pinned";
  let lastFetchedAt = 0;
  let refreshFailed = false;
  let latestSeq = 0;
  let inFlight: Promise<CatalogState> | null = null;

  function parseTimestamp(value: string | undefined): number | null {
    if (!value) return null;
    const ms = Date.parse(value);
    return Number.isFinite(ms) ? ms : null;
  }

  function getSnapshot(): CatalogState {
    return { catalog: lastKnownGood, source, refreshFailed };
  }

  async function refresh(now = Date.now()): Promise<CatalogState> {
    if (lastFetchedAt > 0 && now - lastFetchedAt < ttlMs && !refreshFailed) {
      return { catalog: lastKnownGood, source: "cache", refreshFailed: false };
    }
    if (inFlight) return inFlight;

    const fetcher = options.fetchImpl ?? (typeof fetch === "function" ? fetch : undefined);
    if (!fetcher) {
      refreshFailed = true;
      return getSnapshot();
    }

    const seq = ++latestSeq;
    const requestPromise = (async (): Promise<CatalogState> => {
      try {
        const res = await fetcher(url, {
          headers: { accept: "application/json" },
        });
        if (seq !== latestSeq) return getSnapshot();
        if (!res.ok) {
          refreshFailed = true;
          return getSnapshot();
        }
        const json: unknown = await res.json();
        if (seq !== latestSeq) return getSnapshot();
        const validated = validateCatalog(json);
        if (!validated || validated.packages.length === 0) {
          refreshFailed = true;
          return getSnapshot();
        }
        const prevTs = parseTimestamp(lastKnownGood.generated_at);
        const nextTs = parseTimestamp(validated.generated_at);
        if (prevTs !== null && nextTs !== null && nextTs < prevTs) {
          refreshFailed = true;
          return getSnapshot();
        }
        lastKnownGood = validated;
        source = "live";
        lastFetchedAt = Date.now();
        refreshFailed = false;
        return { catalog: lastKnownGood, source: "live", refreshFailed: false };
      } catch {
        if (seq === latestSeq) refreshFailed = true;
        return getSnapshot();
      } finally {
        if (seq === latestSeq) {
          inFlight = null;
        }
      }
    })();

    inFlight = requestPromise;
    return requestPromise;
  }

  return { getSnapshot, refresh };
}

function getSynonymTargets(q: string): string[] {
  const targets = new Set<string>();
  const direct = SYNONYM_MAP[q];
  if (direct) {
    for (const t of direct) targets.add(t.toLowerCase());
  }
  for (const [phrase, mapped] of Object.entries(SYNONYM_MAP)) {
    if (phrase !== q && (q.includes(phrase) || phrase.includes(q)) && q.length >= 3) {
      for (const t of mapped) targets.add(t.toLowerCase());
    }
  }
  return [...targets];
}

function isErrorCodeQuery(q: string): boolean {
  return /^[ewfp]\d{4}$/i.test(q);
}

export function searchAll(
  query: string,
  category: SearchCategory,
  inputs: SearchInputs,
  maxResults = 24,
): SearchHit[] {
  const q = query.trim().toLowerCase();
  const hits: SearchHit[] = [];
  const pushHit = (hit: SearchHit) => {
    if (hit.external ? isSafeExternalRegistryUrl(hit.to) : hit.to.startsWith("/") && isSafeUrl(hit.to)) {
      hits.push(hit);
    }
  };

  if (!q) {
    const perGroup = category === "all" ? 3 : 10;
    if (category === "all" || category === "packages") {
      for (const pkg of inputs.packages.slice(0, perGroup)) {
        pushHit({
          key: `pkg-${pkg.name}`,
          category: "packages",
          badge: pkg.official ? "OFFICIAL" : "PKG",
          title: pkg.name,
          subtitle: pkg.category,
          snippet: pkg.description,
          to: pkg.url,
          external: true,
          destination: "pkg.agnilang.org",
          version: `v${pkg.version}`,
          score: 1,
        });
      }
    }
    if ((category === "all" || category === "ecosystem") && inputs.ecosystem) {
      for (const eco of inputs.ecosystem.slice(0, category === "all" ? 2 : 10)) {
        pushHit({
          key: `eco-${eco.slug}`,
          category: "ecosystem",
          badge: "GUIDE",
          title: eco.name,
          subtitle: eco.tagline,
          snippet: eco.description,
          to: `/ecosystem/${eco.slug}`,
          external: false,
          destination: "Ecosystem",
          score: 1,
        });
      }
    }
    if ((category === "all" || category === "tour") && inputs.tour) {
      for (const lesson of inputs.tour.slice(0, category === "all" ? 3 : 12)) {
        pushHit({
          key: `tour-${lesson.slug}`,
          category: "tour",
          badge: `TOUR ${lesson.num}`,
          title: lesson.title,
          snippet: lesson.summary,
          to: `/tour/${lesson.slug}`,
          external: false,
          destination: "Tour",
          score: 1,
        });
      }
    }
    if ((category === "all" || category === "examples") && inputs.examples) {
      for (const ex of inputs.examples.slice(0, category === "all" ? 2 : 10)) {
        pushHit({
          key: `ex-${ex.slug}`,
          category: "examples",
          badge: "EXAMPLE",
          title: ex.title,
          subtitle: ex.verificationStatus,
          snippet: ex.goal,
          to: `/examples/${ex.slug}`,
          external: false,
          destination: "Examples",
          score: 1,
        });
      }
    }
    if (category === "all" || category === "manual") {
      for (const doc of inputs.docs.slice(0, category === "all" ? 3 : 10)) {
        pushHit({
          key: `doc-${doc.slug}`,
          category: "manual",
          badge: doc.num === "std" ? "REF" : `CH ${doc.num}`,
          title: doc.title,
          snippet: doc.summary,
          to: `/docs/${doc.slug}`,
          external: false,
          destination: "Manual",
          score: 1,
        });
      }
    }
    if (category === "all" || category === "stdlib") {
      for (const mod of inputs.stdModules.slice(0, category === "all" ? 2 : 10)) {
        pushHit({
          key: `mod-${mod.slug}`,
          category: "stdlib",
          badge: "MOD",
          title: mod.modulePath,
          snippet: mod.summary,
          to: `/std/${mod.slug}`,
          external: false,
          destination: "Stdlib",
          score: 1,
        });
      }
    }
    if (category === "all" || category === "errors") {
      for (const err of inputs.errors.slice(0, category === "all" ? 2 : 10)) {
        pushHit({
          key: `err-${err.code}`,
          category: "errors",
          badge: err.code,
          title: err.code,
          snippet: err.explanation,
          to: `/errors/${err.code}`,
          external: false,
          destination: "Diagnostics",
          score: 1,
        });
      }
    }
    return hits;
  }

  const terms = q.split(/\s+/).filter(Boolean);
  const synTargets = getSynonymTargets(q);
  const looksLikeError = isErrorCodeQuery(q);

  if (category === "all" || category === "packages") {
    for (const pkg of inputs.packages) {
      const nameLower = pkg.name.toLowerCase();
      const descLower = pkg.description.toLowerCase();
      const catLower = pkg.category.toLowerCase();
      const kwLower = pkg.keywords.map((k) => k.toLowerCase());
      const haystack = `${nameLower} ${catLower} ${kwLower.join(" ")} ${descLower}`;
      let score = 0;

      const synIdx = synTargets.indexOf(nameLower);
      if (nameLower === q) score += 1000;
      else if (synIdx >= 0) score += 700 - Math.min(synIdx * 80, 320);
      else if (nameLower.startsWith(q)) score += 260;
      else if (terms.every((t) => nameLower.includes(t))) score += 160;

      if (kwLower.some((k) => k === q)) score += 240;
      else if (kwLower.some((k) => k.includes(q))) score += 120;

      if (terms.every((t) => haystack.includes(t))) score += 50;
      if (pkg.official && score > 0) score += 15;

      if (score > 0) {
        pushHit({
          key: `pkg-${pkg.name}`,
          category: "packages",
          badge: pkg.official ? "OFFICIAL" : "PKG",
          title: pkg.name,
          subtitle: pkg.category,
          snippet: pkg.description,
          to: pkg.url,
          external: true,
          destination: "pkg.agnilang.org",
          version: `v${pkg.version}`,
          score,
        });
      }
    }
  }

  if ((category === "all" || category === "ecosystem") && inputs.ecosystem) {
    for (const eco of inputs.ecosystem) {
      const slugLower = eco.slug.toLowerCase();
      const nameLower = eco.name.toLowerCase();
      const kwLower = eco.keywords.map((k) => k.toLowerCase());
      const haystack = `${slugLower} ${nameLower} ${eco.tagline.toLowerCase()} ${eco.description.toLowerCase()} ${kwLower.join(" ")}`;
      let score = 0;

      if (slugLower === q || nameLower === q) score += 500;
      else if (synTargets.includes(slugLower)) score += 290;
      else if (terms.every((t) => nameLower.includes(t) || slugLower.includes(t))) score += 140;
      if (kwLower.some((k) => k === q)) score += 170;
      if (terms.every((t) => haystack.includes(t))) score += 40;

      if (score > 0) {
        pushHit({
          key: `eco-${eco.slug}`,
          category: "ecosystem",
          badge: "GUIDE",
          title: eco.name,
          subtitle: eco.tagline,
          snippet: eco.description,
          to: `/ecosystem/${eco.slug}`,
          external: false,
          destination: "Ecosystem",
          score,
        });
      }
    }
  }

  if ((category === "all" || category === "tour") && inputs.tour) {
    for (const lesson of inputs.tour) {
      const titleLower = lesson.title.toLowerCase();
      const bodyLower = lesson.searchText.toLowerCase();
      let score = 0;
      let matchedHeading: { text: string; id: string } | undefined;

      for (const h of lesson.toc) {
        if (terms.every((t) => h.text.toLowerCase().includes(t))) {
          matchedHeading = { text: h.text, id: h.id };
          score += 60;
          break;
        }
      }
      if (titleLower === q) score += 280;
      else if (terms.every((t) => titleLower.includes(t))) score += 110;
      if (terms.every((t) => bodyLower.includes(t))) score += 25;
      if (lesson.num.toLowerCase() === q) score += 75;
      if (q === "tour") score += 40;

      if (score > 0) {
        let snippet = lesson.summary;
        const idx = bodyLower.indexOf(terms[0]!);
        if (idx >= 0) {
          const start = Math.max(0, idx - 45);
          const end = Math.min(lesson.searchText.length, idx + 115);
          snippet =
            (start > 0 ? "…" : "") +
            lesson.searchText.slice(start, end) +
            (end < lesson.searchText.length ? "…" : "");
        }
        pushHit({
          key: `tour-${lesson.slug}-${matchedHeading?.id ?? "root"}`,
          category: "tour",
          badge: `TOUR ${lesson.num}`,
          title: lesson.title,
          subtitle: matchedHeading?.text,
          snippet,
          to: `/tour/${lesson.slug}${matchedHeading ? `#${matchedHeading.id}` : ""}`,
          external: false,
          destination: "Tour",
          score,
        });
      }
    }
  }

  if ((category === "all" || category === "examples") && inputs.examples) {
    for (const ex of inputs.examples) {
      const slugLower = ex.slug.toLowerCase();
      const titleLower = ex.title.toLowerCase();
      const catLower = (ex.category ?? "").toLowerCase();
      const fileLower = (ex.filename ?? "").toLowerCase();
      const kwLower = ex.keywords.map((k) => k.toLowerCase());
      const haystack = `${slugLower} ${titleLower} ${catLower} ${fileLower} ${ex.goal.toLowerCase()} ${kwLower.join(" ")}`;
      let score = 0;

      if (slugLower === q || titleLower === q || fileLower === q) score += 480;
      else if (synTargets.includes(slugLower)) score += 220;
      else if (terms.every((t) => titleLower.includes(t))) score += 130;
      else if (catLower && catLower === q) score += 95;
      else if (kwLower.some((k) => k === q)) score += 80;
      if (terms.every((t) => haystack.includes(t))) score += 35;

      if (score > 0) {
        pushHit({
          key: `ex-${ex.slug}`,
          category: "examples",
          badge: catLower ? catLower.toUpperCase() : "EXAMPLE",
          title: ex.title,
          subtitle: ex.filename ?? ex.verificationStatus,
          snippet: ex.goal,
          to: `/examples/${ex.slug}`,
          external: false,
          destination: "Examples",
          score,
        });
      }
    }
  }

  if (category === "all" || category === "manual") {
    for (const doc of inputs.docs) {
      const titleLower = doc.title.toLowerCase();
      const bodyLower = doc.searchText.toLowerCase();
      let score = 0;
      let matchedHeading: { text: string; id: string } | undefined;

      for (const h of doc.toc) {
        if (terms.every((t) => h.text.toLowerCase().includes(t))) {
          matchedHeading = { text: h.text, id: h.id };
          score += 55;
          break;
        }
      }
      if (titleLower === q) score += 240;
      else if (terms.every((t) => titleLower.includes(t))) score += 80;
      if (terms.every((t) => bodyLower.includes(t))) score += 20;
      if (doc.num.toLowerCase() === q) score += 70;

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
        pushHit({
          key: `doc-${doc.slug}-${matchedHeading?.id ?? "root"}`,
          category: "manual",
          badge: doc.num === "std" ? "REF" : `CH ${doc.num}`,
          title: doc.title,
          subtitle: matchedHeading?.text,
          snippet,
          to: `/docs/${doc.slug}${matchedHeading ? `#${matchedHeading.id}` : ""}`,
          external: false,
          destination: "Manual",
          score,
        });
      }
    }
  }

  if (category === "all" || category === "stdlib") {
    for (const mod of inputs.stdModules) {
      const pathLower = mod.modulePath.toLowerCase();
      const sumLower = mod.summary.toLowerCase();
      let score = 0;
      if (pathLower === q || mod.slug.toLowerCase() === q) score += 920;
      else if (terms.every((t) => pathLower.includes(t))) score += 85;
      else if (terms.every((t) => sumLower.includes(t))) score += 25;

      if (score > 0) {
        pushHit({
          key: `mod-${mod.slug}`,
          category: "stdlib",
          badge: "MOD",
          title: mod.modulePath,
          snippet: mod.summary,
          to: `/std/${mod.slug}`,
          external: false,
          destination: "Stdlib",
          score,
        });
      }
    }

    if (inputs.stdSymbols) {
      let symMatches = 0;
      const scoredSyms: SearchHit[] = [];
      for (const sym of inputs.stdSymbols) {
        const nameLower = sym.name.toLowerCase();
        const fullLower = `${sym.modulePath.toLowerCase()}::${nameLower}`;
        let score = 0;
        if (fullLower === q) score += 950;
        else if (nameLower === q) score += 320;
        else if (fullLower.startsWith(q) || nameLower.startsWith(q)) score += 110;
        else if (terms.every((t) => nameLower.includes(t) || fullLower.includes(t))) score += 60;
        else if (terms.every((t) => sym.summary.toLowerCase().includes(t))) score += 14;

        if (score > 0) {
          scoredSyms.push({
            key: `sym-${sym.slug}-${sym.itemId}-${symMatches}`,
            category: "stdlib",
            badge: sym.kind.toUpperCase(),
            title: sym.name,
            subtitle: sym.modulePath,
            snippet: sym.summary || sym.signature,
            to: `/std/${sym.slug}#${sym.itemId}`,
            external: false,
            destination: "Stdlib",
            score,
          });
          symMatches++;
        }
      }
      scoredSyms.sort((a, b) => b.score - a.score);
      for (const s of scoredSyms.slice(0, 20)) pushHit(s);
    }
  }

  if (category === "all" || category === "errors") {
    for (const err of inputs.errors) {
      const codeLower = err.code.toLowerCase();
      const expLower = err.explanation.toLowerCase();
      let score = 0;
      if (codeLower === q) score += 1000;
      else if (codeLower.startsWith(q) && (looksLikeError || q.length >= 2)) score += 200;
      else if (terms.every((t) => codeLower.includes(t) || expLower.includes(t))) score += 45;

      if (score > 0) {
        pushHit({
          key: `err-${err.code}`,
          category: "errors",
          badge: err.code,
          title: `${err.code} (${err.severity})`,
          subtitle: err.chapters.length > 0 ? `Ch. ${err.chapters.map((c) => c.num).join(", ")}` : undefined,
          snippet: err.explanation,
          to: `/errors/${err.code}`,
          external: false,
          destination: "Diagnostics",
          score,
        });
      }
    }
  }

  return hits
    .sort((a, b) => b.score - a.score || a.title.localeCompare(b.title))
    .slice(0, maxResults);
}

export function groupSearchHits(hits: SearchHit[]): SearchResultGroup[] {
  const byCategory = new Map<SearchHitCategory, SearchHit[]>();
  for (const hit of hits) {
    const bucket = byCategory.get(hit.category);
    if (bucket) bucket.push(hit);
    else byCategory.set(hit.category, [hit]);
  }
  const groups: SearchResultGroup[] = [];
  for (const g of GROUP_ORDER) {
    const bucket = byCategory.get(g.category);
    if (bucket && bucket.length > 0) {
      groups.push({ category: g.category, label: g.label, hits: bucket });
    }
  }
  return groups;
}
