import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

import { DOC_MANIFEST } from "../src/generated/manifest.ts";
import { TOUR_MANIFEST } from "../src/generated/tour-manifest.ts";
import { STD_MODULES } from "../src/generated/std-manifest.ts";
import { DIAGNOSTIC_ERRORS } from "../src/generated/errors.ts";
import { CURATED_EXAMPLES, LEGACY_EXAMPLE_ALIASES } from "../src/data/examples.ts";
import { ECOSYSTEM_GUIDES } from "../src/data/ecosystem.ts";
import { RELEASES } from "../src/data/releases.ts";
import { RELEASE_SNAPSHOTS } from "../src/generated/release-snapshots.ts";
import { PUBLIC_BENCHMARKS } from "../src/generated/benchmarks-data.ts";

const SITE_ORIGIN = "https://agnilang.org";
const GITHUB_BLOB_BASE = "https://github.com/willramanand/agni/blob/main/";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const siteRoot = path.resolve(__dirname, "..");
const outDir = path.join(siteRoot, "src", "generated");
const publicDir = path.join(siteRoot, "public");
const reportDir = path.join(siteRoot, "build-reports");

fs.mkdirSync(outDir, { recursive: true });
fs.mkdirSync(publicDir, { recursive: true });
fs.mkdirSync(reportDir, { recursive: true });

function stripMarkdown(input) {
  return String(input ?? "")
    .replace(/```[\s\S]*?```/g, " ")
    .replace(/`([^`]*)`/g, "$1")
    .replace(/\[([^\]]+)\]\([^)]+\)/g, "$1")
    .replace(/\*\*([^*]+)\*\*/g, "$1")
    .replace(/\*([^*]+)\*/g, "$1")
    .replace(/__([^_]+)__/g, "$1")
    .replace(/\s+/g, " ")
    .trim();
}

function truncateAtBoundary(text, maxLen = 160) {
  const clean = stripMarkdown(text);
  if (clean.length <= maxLen) return clean;
  const slice = clean.slice(0, maxLen);
  const sentenceEnd = Math.max(slice.lastIndexOf(". "), slice.lastIndexOf("! "), slice.lastIndexOf("? "));
  if (sentenceEnd >= Math.floor(maxLen * 0.5)) {
    return slice.slice(0, sentenceEnd + 1).trim();
  }
  const wordEnd = slice.lastIndexOf(" ");
  if (wordEnd >= Math.floor(maxLen * 0.5)) {
    return slice.slice(0, wordEnd).replace(/[,;:\-]+$/, "").trim();
  }
  return slice.trim();
}

function capitalizeFirst(text) {
  if (!text) return text;
  return text.charAt(0).toUpperCase() + text.slice(1);
}

function diagnosticLabel(explanation) {
  let label = stripMarkdown(explanation).replace(/\.+$/, "").trim();
  // Drop long parenthetical elaboration when building a concise title label.
  if (label.length > 56) {
    const withoutParen = label.replace(/\s*\([^)]*\)/g, "").trim();
    if (withoutParen.length >= 12) {
      label = withoutParen;
    }
  }
  // Split at first semicolon if still long.
  if (label.length > 64) {
    const semi = label.indexOf(";");
    if (semi >= 12 && semi <= 64) {
      label = label.slice(0, semi).trim();
    }
  }
  label = truncateAtBoundary(label, 64).replace(/[,;:\-.]+$/, "").trim();
  return capitalizeFirst(label) || "Compiler diagnostic";
}

function diagnosticDescription(code, explanation, severity) {
  const clean = stripMarkdown(explanation).replace(/\.+$/, "").trim();
  const kindWord =
    severity === "warning"
      ? "warning"
      : severity === "panic"
        ? "runtime panic"
        : severity === "formatter"
          ? "formatter diagnostic"
          : "diagnostic";
  if (!clean) {
    return `Agni compiler ${kindWord} ${code}. Inspect the cause, explanation, and related manual chapters.`;
  }
  const sentence = capitalizeFirst(clean) + ".";
  return truncateAtBoundary(`Agni ${kindWord} ${code}: ${sentence}`, 160);
}

function fileKeyForPath(routePath) {
  return routePath === "/" ? "home" : routePath.slice(1);
}

function xmlEscape(value) {
  return String(value)
    .replace(/&/g, "&amp;")
    .replace(/</g, "&lt;")
    .replace(/>/g, "&gt;")
    .replace(/"/g, "&quot;")
    .replace(/'/g, "&apos;");
}

function scanPublicFiles(dir, prefix = "") {
  const found = [];
  for (const entry of fs.readdirSync(dir, { withFileTypes: true })) {
    const full = path.join(dir, entry.name);
    const rel = `${prefix}/${entry.name}`;
    if (entry.isDirectory()) {
      found.push(...scanPublicFiles(full, rel));
    } else if (entry.isFile()) {
      found.push(rel);
    }
  }
  return found.sort();
}

const FIXED_PAGES = [
  {
    path: "/",
    kind: "home",
    sourceKey: "fixed:home",
    title: "The Agni Programming Language",
    description:
      "Explore the Agni programming language. Install the compiler, run your first program and learn how Agni checks ownership, borrowing and errors.",
    heading: "The Agni Programming Language",
    index: true,
    breadcrumbs: [{ label: "Agni", path: "/" }],
  },
  {
    path: "/install",
    kind: "guide",
    sourceKey: "fixed:install",
    title: "Install Agni on Windows and Linux",
    description:
      "Choose an Agni release for Windows x64 or Linux x64, build from source, verify the compiler, and run your first project.",
    heading: "Install Agni",
    index: true,
  },
  {
    path: "/learn",
    kind: "hub",
    sourceKey: "fixed:learn",
    title: "Learn Agni — Your First Native Program",
    description:
      "Guided learning paths for first programs, CLIs, web services, desktop UI, and C interop, plus VS Code and Zed setup.",
    heading: "Learn Agni",
    index: true,
  },
  {
    path: "/why",
    kind: "guide",
    sourceKey: "fixed:why",
    title: "Why Agni? Design Choices and Tradeoffs",
    description:
      "Compare Agni's ownership, borrowing, checked errors, and tooling against C/C++, Rust, Go, Zig, and C# without unmeasured claims.",
    heading: "Why Agni?",
    index: true,
  },
  {
    path: "/support",
    kind: "guide",
    sourceKey: "fixed:support",
    title: "Platform & Feature Support Matrix — Agni",
    description:
      "Evidence levels for Agni platforms and language features across Windows x64, Linux x64, and cross-target checks.",
    heading: "Platform & Feature Support Matrix",
    index: true,
  },
  {
    path: "/play",
    kind: "tool",
    sourceKey: "fixed:play",
    title: "Agni Playground — Explore Code Examples",
    description:
      "Edit vetted Agni code samples, inspect local CLI commands, and explore the asynchronous check, run, and format workflow locally.",
    heading: "Agni Playground",
    index: true,
  },
  {
    path: "/tour",
    kind: "hub",
    sourceKey: "fixed:tour",
    title: "Agni Language Tour",
    description:
      "A beginner-friendly, 12-lesson step-by-step introduction to Agni covering values, control flow, errors, ownership, borrowing, generics, and concurrency.",
    heading: "Agni Language Tour",
    index: true,
  },
  {
    path: "/docs",
    kind: "hub",
    sourceKey: "fixed:docs",
    title: "Agni Technical Manual",
    description:
      "Technical reference for Agni semantics, ownership, borrowing, checked errors, modules, concurrency, SIMD, async, targets, and C interop.",
    heading: "Agni Technical Manual",
    index: true,
  },
  {
    path: "/std",
    kind: "hub",
    sourceKey: "fixed:std",
    title: "Agni Standard Library Reference",
    description:
      "API reference for Agni standard library modules including collections, fs, net, sync, atomic, simd, task, crypto, and more.",
    heading: "Standard Library Reference",
    index: true,
  },
  {
    path: "/errors",
    kind: "hub",
    sourceKey: "fixed:errors",
    title: "Agni Compiler Diagnostics & Error Index",
    description:
      "Look up Agni errors, warnings, formatter diagnostics, and runtime panics by code, with explanations and links to the manual.",
    heading: "Compiler Diagnostics & Error Index",
    index: true,
  },
  {
    path: "/examples",
    kind: "hub",
    sourceKey: "fixed:examples",
    title: "Agni Code Examples",
    description:
      "Run verified Agni examples covering Hello World, values, structs, ownership, error handling, Weft, Warp, and Cord.",
    heading: "Agni Code Examples",
    index: true,
  },
  {
    path: "/ecosystem",
    kind: "hub",
    sourceKey: "fixed:ecosystem",
    title: "Agni Ecosystem & Official Packages",
    description:
      "Explore official Agni packages for web APIs, SQL databases, CLIs, desktop UI, graphics, services, and networking.",
    heading: "Ecosystem & Official Packages",
    index: true,
  },
  {
    path: "/releases",
    kind: "hub",
    sourceKey: "fixed:releases",
    title: "Agni Releases",
    description:
      "Release notes, asset metadata, and snapshot status for published Agni toolchain versions.",
    heading: "Agni Releases",
    index: true,
  },
  {
    path: "/benchmarks",
    kind: "hub",
    sourceKey: "fixed:benchmarks",
    title: "Agni Benchmarks & Reproducible Demonstrations",
    description:
      "Sanitized paired A/B and A/A compile-time measurements, toolchain disclosures, and reproducible Agni demonstrations.",
    heading: "Agni Benchmarks & Reproducible Demonstrations",
    index: true,
  },
  {
    path: "/benchmarks/methodology",
    kind: "guide",
    sourceKey: "fixed:benchmarks-methodology",
    title: "Benchmark Methodology & Proof Modes — Agni",
    description:
      "How Agni measures compile latency, separates checked and unchecked proof modes, and validates sanitized public datasets.",
    heading: "Benchmark Methodology & Proof Modes",
    index: true,
  },
];

const pages = [];

for (const fixed of FIXED_PAGES) {
  pages.push({
    path: fixed.path,
    kind: fixed.kind,
    sourceKey: fixed.sourceKey,
    fileKey: fileKeyForPath(fixed.path),
    title: fixed.title,
    description: fixed.description,
    heading: fixed.heading,
    index: fixed.index,
    breadcrumbs: [],
  });
}

for (const l of TOUR_MANIFEST) {
  const routePath = `/tour/${l.slug}`;
  const cleanSummary = stripMarkdown(l.summary);
  pages.push({
    path: routePath,
    kind: "lesson",
    sourceKey: `tour:${l.slug}`,
    fileKey: fileKeyForPath(routePath),
    title: `${l.title} — Agni Language Tour`,
    description: truncateAtBoundary(
      cleanSummary || `Agni Language Tour lesson ${l.num}: ${l.title}.`,
      160,
    ),
    heading: l.title,
    parentPath: "/tour",
    index: true,
    breadcrumbs: [
      { label: "Agni", path: "/" },
      { label: "Language Tour", path: "/tour" },
      { label: l.title, path: routePath },
    ],
  });
}

for (const d of DOC_MANIFEST) {
  const routePath = `/docs/${d.slug}`;
  const cleanSummary = stripMarkdown(d.summary);
  pages.push({
    path: routePath,
    kind: "chapter",
    sourceKey: `doc:${d.slug}`,
    fileKey: fileKeyForPath(routePath),
    title: `${d.title} — Agni Technical Manual`,
    description: truncateAtBoundary(
      cleanSummary || `Agni Technical Manual chapter: ${d.title}.`,
      160,
    ),
    heading: d.title,
    parentPath: "/docs",
    index: true,
    breadcrumbs: [
      { label: "Agni", path: "/" },
      { label: "Technical Manual", path: "/docs" },
      { label: d.title, path: routePath },
    ],
  });
}

for (const m of STD_MODULES) {
  const routePath = `/std/${m.slug}`;
  const cleanSummary = stripMarkdown(m.summary);
  pages.push({
    path: routePath,
    kind: "module",
    sourceKey: `std:${m.slug}`,
    fileKey: fileKeyForPath(routePath),
    title: `${m.modulePath} — Agni Standard Library`,
    description: truncateAtBoundary(
      cleanSummary || `Agni standard library module ${m.modulePath} API reference.`,
      160,
    ),
    heading: m.modulePath,
    parentPath: "/std",
    index: true,
    modulePath: m.modulePath,
    breadcrumbs: [
      { label: "Agni", path: "/" },
      { label: "Standard Library", path: "/std" },
      { label: m.modulePath, path: routePath },
    ],
  });
}

for (const e of DIAGNOSTIC_ERRORS) {
  const routePath = `/errors/${e.code}`;
  const label = diagnosticLabel(e.explanation);
  pages.push({
    path: routePath,
    kind: "diagnostic",
    sourceKey: `error:${e.code}`,
    fileKey: fileKeyForPath(routePath),
    title: `${e.code} — ${label} · Agni`,
    description: diagnosticDescription(e.code, e.explanation, e.severity),
    heading: `${e.code} — ${label}`,
    parentPath: "/errors",
    index: true,
    code: e.code,
    breadcrumbs: [
      { label: "Agni", path: "/" },
      { label: "Diagnostics", path: "/errors" },
      { label: e.code, path: routePath },
    ],
  });
}

for (const ex of CURATED_EXAMPLES) {
  const routePath = `/examples/${ex.slug}`;
  const cleanGoal = stripMarkdown(ex.goal);
  const page = {
    path: routePath,
    kind: "example",
    sourceKey: `example:${ex.slug}`,
    fileKey: fileKeyForPath(routePath),
    title: `${ex.title} — Agni Examples`,
    description: truncateAtBoundary(cleanGoal || `Agni example: ${ex.title}.`, 160),
    heading: ex.title,
    parentPath: "/examples",
    index: true,
    breadcrumbs: [
      { label: "Agni", path: "/" },
      { label: "Examples", path: "/examples" },
      { label: ex.title, path: routePath },
    ],
  };
  if (ex.relPath) {
    page.sourceUrl = `${GITHUB_BLOB_BASE}${ex.relPath}`;
  }
  pages.push(page);
}

for (const g of ECOSYSTEM_GUIDES) {
  const routePath = `/ecosystem/${g.slug}`;
  const cleanDesc = stripMarkdown(g.description);
  pages.push({
    path: routePath,
    kind: "guide",
    sourceKey: `ecosystem:${g.slug}`,
    fileKey: fileKeyForPath(routePath),
    title: `${g.name} — ${g.tagline} · Agni`,
    description: truncateAtBoundary(cleanDesc || `${g.name}: ${g.tagline}.`, 160),
    heading: g.name,
    parentPath: "/ecosystem",
    index: true,
    breadcrumbs: [
      { label: "Agni", path: "/" },
      { label: "Ecosystem", path: "/ecosystem" },
      { label: g.name, path: routePath },
    ],
  });
}

for (const r of PUBLIC_BENCHMARKS.runs) {
  const routePath = `/benchmarks/runs/${r.id}`;
  pages.push({
    path: routePath,
    kind: "guide",
    sourceKey: `benchmark-run:${r.id}`,
    fileKey: fileKeyForPath(routePath),
    title: `${r.title} — Agni Benchmarks`,
    description: truncateAtBoundary(r.notes || `Measured Agni benchmark run ${r.id}.`, 160),
    heading: `Benchmark Run · ${r.id}`,
    parentPath: "/benchmarks",
    index: true,
    breadcrumbs: [
      { label: "Agni", path: "/" },
      { label: "Benchmarks", path: "/benchmarks" },
      { label: r.id, path: routePath },
    ],
  });
}

for (const r of RELEASES) {
  const hasSubstantiveNotes =
    Boolean(r.summary && r.summary.trim().length > 0) &&
    Array.isArray(r.highlights) &&
    r.highlights.length > 0;
  if (!hasSubstantiveNotes) continue;
  const routePath = `/releases/${r.version}`;
  const cleanSummary = stripMarkdown(r.summary);
  pages.push({
    path: routePath,
    kind: "release",
    sourceKey: `release:${r.version}`,
    fileKey: fileKeyForPath(routePath),
    title: `${r.label} Release Notes`,
    description: truncateAtBoundary(cleanSummary, 160),
    heading: `${r.label} Release Notes`,
    parentPath: "/releases",
    index: true,
    breadcrumbs: [
      { label: "Agni", path: "/" },
      { label: "Releases", path: "/releases" },
      { label: r.label, path: routePath },
    ],
  });
}

// Sort deterministically by path.
pages.sort((a, b) => (a.path < b.path ? -1 : a.path > b.path ? 1 : 0));

// Build redirects map.
const redirects = Object.create(null);
function addRedirect(fromPath, toPath) {
  if (Object.hasOwn(redirects, fromPath) && redirects[fromPath] !== toPath) {
    throw new Error(`Conflicting redirect for ${fromPath}: ${redirects[fromPath]} vs ${toPath}`);
  }
  redirects[fromPath] = toPath;
}

addRedirect("/index.html", "/");
addRedirect("/manual", "/docs");
for (const d of DOC_MANIFEST) {
  addRedirect(`/manual/${d.slug}`, `/docs/${d.slug}`);
}
for (const [alias, target] of Object.entries(LEGACY_EXAMPLE_ALIASES)) {
  addRedirect(`/examples/${alias}`, `/examples/${target}`);
}
for (const e of DIAGNOSTIC_ERRORS) {
  const lower = `/errors/${e.code.toLowerCase()}`;
  const upper = `/errors/${e.code}`;
  if (lower !== upper) {
    addRedirect(lower, upper);
  }
}

// Validation assertions.
const pagePathSet = new Set();
const pageLowerSet = new Set();
const fileKeySet = new Set();

for (const page of pages) {
  if (!page.path.startsWith("/")) {
    throw new Error(`Canonical path must start with '/': ${page.path}`);
  }
  if (pagePathSet.has(page.path)) {
    throw new Error(`Duplicate canonical path: ${page.path}`);
  }
  pagePathSet.add(page.path);

  const lower = page.path.toLowerCase();
  if (pageLowerSet.has(lower)) {
    throw new Error(`Case-insensitive canonical path collision: ${page.path}`);
  }
  pageLowerSet.add(lower);

  if (!page.fileKey || page.fileKey.startsWith("/") || page.fileKey.includes("..") || page.fileKey.includes("\\") || page.fileKey.includes("//")) {
    throw new Error(`Unsafe fileKey '${page.fileKey}' for ${page.path}`);
  }
  if (fileKeySet.has(page.fileKey)) {
    throw new Error(`Duplicate fileKey '${page.fileKey}' for ${page.path}`);
  }
  fileKeySet.add(page.fileKey);

  if (!page.title || !page.title.trim()) {
    throw new Error(`Empty title for ${page.path}`);
  }
  if (/—\s*Agni\s*—\s*Agni/.test(page.title)) {
    throw new Error(`Doubled Agni suffix in title for ${page.path}: ${page.title}`);
  }
  if (!page.description || !page.description.trim()) {
    throw new Error(`Empty description for ${page.path}`);
  }
  if (page.path === "/play" && /\bF2\b/.test(page.description)) {
    throw new Error(`/play description must not mention internal milestone F2`);
  }
  if (page.parentPath && !pages.some((p) => p.path === page.parentPath)) {
    throw new Error(`Missing parentPath '${page.parentPath}' for ${page.path}`);
  }
}

const sortedRedirectEntries = Object.entries(redirects).sort(([a], [b]) => (a < b ? -1 : a > b ? 1 : 0));
for (const [fromPath, toPath] of sortedRedirectEntries) {
  if (pagePathSet.has(fromPath)) {
    throw new Error(`Redirect collides with canonical page: ${fromPath} -> ${toPath}`);
  }
  if (!pagePathSet.has(toPath)) {
    throw new Error(`Redirect target does not exist in canonical pages: ${fromPath} -> ${toPath}`);
  }
  if (Object.hasOwn(redirects, toPath)) {
    throw new Error(`Redirect chain/cycle detected: ${fromPath} -> ${toPath} -> ${redirects[toPath]}`);
  }
}

// Known release versions for /v/:version wayfinding.
const knownVersions = Array.from(
  new Set([
    ...RELEASE_SNAPSHOTS.map((s) => s.version),
    ...RELEASES.map((r) => r.version),
  ]),
).sort();

// Write sitemap.xml and robots.txt BEFORE scanning public/ so they are included.
const indexableUrls = pages
  .filter((p) => p.index)
  .map((p) => `${SITE_ORIGIN}${p.path}`);

const sitemapXml =
  `<?xml version="1.0" encoding="UTF-8"?>\n` +
  `<urlset xmlns="http://www.sitemaps.org/schemas/sitemap/0.9">\n` +
  indexableUrls.map((u) => `  <url><loc>${xmlEscape(u)}</loc></url>`).join("\n") +
  `\n</urlset>\n`;

fs.writeFileSync(path.join(publicDir, "sitemap.xml"), sitemapXml, "utf8");
fs.writeFileSync(
  path.join(publicDir, "robots.txt"),
  `User-agent: *\nAllow: /\nSitemap: ${SITE_ORIGIN}/sitemap.xml\n`,
  "utf8",
);

const publicStaticFiles = scanPublicFiles(publicDir);

// Emit route-inventory.ts with null-prototype lookup maps.
const routeInventoryTs = `// Auto-generated by scripts/gen-routes.mjs — do not edit manually.
export type RouteKind =
  | "home"
  | "hub"
  | "guide"
  | "lesson"
  | "chapter"
  | "module"
  | "diagnostic"
  | "example"
  | "release"
  | "tool";

export interface BreadcrumbItem {
  label: string;
  path: string;
}

export interface RoutePage {
  path: string;
  kind: RouteKind;
  sourceKey: string;
  fileKey: string;
  title: string;
  description: string;
  heading: string;
  parentPath?: string;
  index: boolean;
  breadcrumbs: BreadcrumbItem[];
  sourceUrl?: string;
  modulePath?: string;
  code?: string;
}

export const ROUTE_PAGES: RoutePage[] = ${JSON.stringify(pages, null, 2)};

export const ROUTE_BY_PATH: Record<string, RoutePage> = Object.assign(
  Object.create(null),
  Object.fromEntries(ROUTE_PAGES.map((p) => [p.path, p])),
);

export const ROUTE_REDIRECTS: Record<string, string> = Object.assign(
  Object.create(null),
  ${JSON.stringify(Object.fromEntries(sortedRedirectEntries), null, 2)},
);

export const PUBLIC_STATIC_FILES: Record<string, true> = Object.assign(
  Object.create(null),
  ${JSON.stringify(Object.fromEntries(publicStaticFiles.map((f) => [f, true])), null, 2)},
);

export const KNOWN_RELEASE_VERSIONS: Record<string, true> = Object.assign(
  Object.create(null),
  ${JSON.stringify(Object.fromEntries(knownVersions.map((v) => [v, true])), null, 2)},
);
`;

fs.writeFileSync(path.join(outDir, "route-inventory.ts"), routeInventoryTs, "utf8");

// Emit backwards-compatible route-meta.ts derived from ROUTE_PAGES.
const routeMetaObj = Object.fromEntries(
  pages.map((p) => [
    p.path,
    {
      title: p.title,
      description: p.description,
      kind: p.kind === "home" ? "home" : "article",
    },
  ]),
);

const routeMetaTs = `// Auto-generated by scripts/gen-routes.mjs — do not edit manually.
export interface RouteMeta {
  title: string;
  description: string;
  kind: "home" | "article";
}

export const ROUTE_META: Record<string, RouteMeta> = ${JSON.stringify(routeMetaObj, null, 2)};
`;

fs.writeFileSync(path.join(outDir, "route-meta.ts"), routeMetaTs, "utf8");

// Emit build-reports/route-inventory.json (outside dist/ and public/).
const countsByKind = {};
for (const p of pages) {
  countsByKind[p.kind] = (countsByKind[p.kind] ?? 0) + 1;
}

const report = {
  generatedFrom: "gen-routes.mjs",
  origin: SITE_ORIGIN,
  totalPages: pages.length,
  indexablePages: indexableUrls.length,
  redirectCount: sortedRedirectEntries.length,
  publicStaticFileCount: publicStaticFiles.length,
  knownReleaseVersions: knownVersions,
  countsByKind,
  redirects: Object.fromEntries(sortedRedirectEntries),
  publicStaticFiles,
  pages,
};

fs.writeFileSync(
  path.join(reportDir, "route-inventory.json"),
  JSON.stringify(report, null, 2),
  "utf8",
);

console.log(
  `Generated route inventory: ${pages.length} canonical pages (${indexableUrls.length} indexed), ${sortedRedirectEntries.length} redirects, ${publicStaticFiles.length} static files`,
);
