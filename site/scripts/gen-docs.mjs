import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const siteRoot = path.resolve(__dirname, "..");
const repoRoot = path.resolve(siteRoot, "..");
const manualDir = path.join(repoRoot, "docs", "manual");
const tourDir = path.join(repoRoot, "docs", "tour");
const stdIndexPath = path.join(repoRoot, "docs", "std-index.md");
const outDir = path.join(siteRoot, "src", "generated");
const chaptersOutDir = path.join(outDir, "chapters");
const tourOutDir = path.join(outDir, "tour");

fs.mkdirSync(chaptersOutDir, { recursive: true });
fs.mkdirSync(tourOutDir, { recursive: true });

const CHAPTER_GROUPS = [
  { id: "foundations", title: "Foundations", chapters: ["01", "02", "03", "04", "08", "09"] },
  { id: "memory", title: "Ownership & Memory", chapters: ["05", "06", "07", "11", "14", "15"] },
  { id: "abstractions", title: "Modules & Abstractions", chapters: ["10", "16", "18", "19", "27", "29"] },
  { id: "systems", title: "Systems & Concurrency", chapters: ["20", "21", "22", "23", "24", "26", "28"] },
  { id: "interop", title: "Interop, Targets & Diagnostics", chapters: ["12", "13", "17", "25"] },
  { id: "reference", title: "Reference", chapters: ["std"] },
];

function groupForNum(num) {
  for (const g of CHAPTER_GROUPS) {
    if (g.chapters.includes(num)) return g.id;
  }
  return "reference";
}

function slugifyHeading(text) {
  return text
    .toLowerCase()
    .replace(/`([^`]+)`/g, "$1")
    .replace(/[^a-z0-9\s-]/g, "")
    .trim()
    .replace(/\s+/g, "-");
}

function extractTitleAndToc(md, fallbackTitle) {
  const lines = md.split("\n");
  let title = fallbackTitle;
  let foundH1 = false;
  let summary = "";
  const toc = [];
  let inFence = false;
  const seenIds = new Map();

  for (const [index, line] of lines.entries()) {
    if (/^\s*```/.test(line)) {
      inFence = !inFence;
      continue;
    }
    if (inFence) continue;
    const h1 = /^#\s+(.+)$/.exec(line);
    if (h1 && !foundH1) {
      title = h1[1].replace(/`([^`]+)`/g, "$1").trim();
      foundH1 = true;
      continue;
    }
    if (foundH1 && !summary && line.trim() && !line.startsWith("#") && !line.startsWith(">") && !line.startsWith("|")) {
      summary = line
        .trim()
        .replace(/`([^`]+)`/g, "$1")
        .replace(/\[([^\]]+)\]\([^)]+\)/g, "$1")
        .replace(/\*\*([^*]+)\*\*/g, "$1");
      if (summary.length > 180) summary = summary.slice(0, 177) + "...";
    }
    const h = /^(#{2,3})\s+(.+)$/.exec(line);
    if (h) {
      const level = h[1].length;
      const rawText = h[2].trim();
      const text = rawText.replace(/`([^`]+)`/g, "$1").replace(/\[([^\]]+)\]\([^)]+\)/g, "$1");
      const base = slugifyHeading(text) || "section";
      const count = seenIds.get(base) || 0;
      seenIds.set(base, count + 1);
      const id = count === 0 ? base : `${base}-${count}`;
      toc.push({ level, text, id, line: index + 1 });
    }
  }
  return { title, summary, toc };
}

function stripMarkdownForSearch(md) {
  return md
    .replace(/```[\s\S]*?```/g, " ")
    .replace(/`([^`]+)`/g, "$1")
    .replace(/\[([^\]]+)\]\([^)]+\)/g, "$1")
    .replace(/[#>*_|~-]/g, " ")
    .replace(/\s+/g, " ")
    .trim();
}

const manualFiles = fs
  .readdirSync(manualDir)
  .filter((f) => /^[0-9]{2}-.*\.md$/.test(f))
  .sort();

const docs = [];

for (const file of manualFiles) {
  const slug = file.replace(/\.md$/, "");
  const num = slug.slice(0, 2);
  const raw = fs.readFileSync(path.join(manualDir, file), "utf8");
  const content = raw.replace(/\r\n/g, "\n");
  const { title, summary, toc } = extractTitleAndToc(content, slug);
  const words = stripMarkdownForSearch(content).split(/\s+/).filter(Boolean).length;
  const readingMinutes = Math.max(1, Math.round(words / 220));
  const group = groupForNum(num);
  const searchText = stripMarkdownForSearch(content).slice(0, 2400);

  docs.push({
    slug,
    num,
    group,
    title,
    summary,
    readingMinutes,
    toc,
    searchText,
  });

  fs.writeFileSync(
    path.join(chaptersOutDir, `${slug}.json`),
    JSON.stringify({ slug, num, group, title, summary, readingMinutes, toc, content }),
    "utf8",
  );
}

if (fs.existsSync(stdIndexPath)) {
  const raw = fs.readFileSync(stdIndexPath, "utf8");
  const content = raw.replace(/\r\n/g, "\n");
  const { title, summary, toc } = extractTitleAndToc(content, "Standard Library Index");
  const words = stripMarkdownForSearch(content).split(/\s+/).filter(Boolean).length;
  const readingMinutes = Math.max(1, Math.round(words / 220));
  const searchText = stripMarkdownForSearch(content).slice(0, 2400);

  docs.push({
    slug: "std-index",
    num: "std",
    group: "reference",
    title: title || "Standard Library Index",
    summary: summary || "Complete index of Agni standard library modules and primitives.",
    readingMinutes,
    toc,
    searchText,
  });

  fs.writeFileSync(
    path.join(chaptersOutDir, "std-index.json"),
    JSON.stringify({
      slug: "std-index",
      num: "std",
      group: "reference",
      title: title || "Standard Library Index",
      summary: summary || "Complete index of Agni standard library modules and primitives.",
      readingMinutes,
      toc,
      content,
    }),
    "utf8",
  );
}

const manifestTs = `// Auto-generated by scripts/gen-docs.mjs — do not edit manually.
export interface TocItem {
  line: number;
  level: number;
  text: string;
  id: string;
}

export interface DocMeta {
  slug: string;
  num: string;
  group: string;
  title: string;
  summary: string;
  readingMinutes: number;
  toc: TocItem[];
  searchText: string;
}

export interface DocChapter extends Omit<DocMeta, "searchText"> {
  content: string;
}

export interface DocGroup {
  id: string;
  title: string;
  chapters: string[];
}

export const DOC_GROUPS: DocGroup[] = ${JSON.stringify(CHAPTER_GROUPS, null, 2)};

export const DOC_MANIFEST: DocMeta[] = ${JSON.stringify(docs, null, 2)};

const CHAPTER_LOADERS: Record<string, () => Promise<{ default: DocChapter }>> = {
${docs.map((d) => `  ${JSON.stringify(d.slug)}: () => import("./chapters/${d.slug}.json"),`).join("\n")}
};

export async function loadChapter(slug: string): Promise<DocChapter | null> {
  const loader = CHAPTER_LOADERS[slug];
  if (!loader) return null;
  const mod = await loader();
  return mod.default;
}
`;

fs.writeFileSync(path.join(outDir, "manifest.ts"), manifestTs, "utf8");

// Generate Language Tour lessons from docs/tour/[0-9][0-9]-*.md
const tourFiles = fs.existsSync(tourDir)
  ? fs
      .readdirSync(tourDir)
      .filter((f) => /^[0-9]{2}-.*\.md$/.test(f))
      .sort()
  : [];

const tourLessons = [];

for (const file of tourFiles) {
  const slug = file.replace(/\.md$/, "");
  const num = slug.slice(0, 2);
  const raw = fs.readFileSync(path.join(tourDir, file), "utf8");
  const content = raw.replace(/\r\n/g, "\n");
  const { title: rawTitle, summary, toc } = extractTitleAndToc(content, slug);
  const title = rawTitle.replace(/^\d+\.\s+/, "").trim() || rawTitle;
  const words = stripMarkdownForSearch(content).split(/\s+/).filter(Boolean).length;
  const readingMinutes = Math.max(1, Math.round(words / 220));
  const searchText = stripMarkdownForSearch(content).slice(0, 2400);

  tourLessons.push({
    slug,
    num,
    title,
    summary,
    readingMinutes,
    toc,
    searchText,
  });

  fs.writeFileSync(
    path.join(tourOutDir, `${slug}.json`),
    JSON.stringify({ slug, num, title, summary, readingMinutes, toc, content }),
    "utf8",
  );
}

const tourManifestTs = `// Auto-generated by scripts/gen-docs.mjs — do not edit manually.
import type { TocItem } from "./manifest.ts";

export interface TourMeta {
  slug: string;
  num: string;
  title: string;
  summary: string;
  readingMinutes: number;
  toc: TocItem[];
  searchText: string;
}

export interface TourLesson extends Omit<TourMeta, "searchText"> {
  content: string;
}

export const TOUR_MANIFEST: TourMeta[] = ${JSON.stringify(tourLessons, null, 2)};

const TOUR_LOADERS: Record<string, () => Promise<{ default: TourLesson }>> = {
${tourLessons.map((l) => `  ${JSON.stringify(l.slug)}: () => import("./tour/${l.slug}.json"),`).join("\n")}
};

export async function loadTourLesson(slug: string): Promise<TourLesson | null> {
  const loader = TOUR_LOADERS[slug];
  if (!loader) return null;
  const mod = await loader();
  return mod.default;
}
`;

fs.writeFileSync(path.join(outDir, "tour-manifest.ts"), tourManifestTs, "utf8");

// Generate sitemap.xml and robots.txt for web search indexing
const publicDir = path.join(siteRoot, "public");
fs.mkdirSync(publicDir, { recursive: true });

const routeMeta = {
  "/": {
    title: "Agni — Systems Programming Language",
    description:
      "Agni is a native systems programming language with explicit ownership, clean borrowing, checked errors, and LLVM code generation.",
    kind: "home",
  },
  "/install": {
    title: "Install Agni — Agni",
    description:
      "Choose an Agni release for your platform or build from source. Verify the compiler, run a project and navigate the terminal menu.",
    kind: "article",
  },
  "/tour": {
    title: "Agni Language Tour — Agni",
    description:
      "A beginner-friendly, 12-lesson step-by-step introduction to Agni covering values, control flow, errors, ownership, borrowing, generics, and concurrency.",
    kind: "article",
  },
  "/docs": {
    title: "Agni Technical Manual — Agni",
    description:
      "Deep technical reference for Agni semantics, ownership, borrowing, checked errors, modules, concurrency, SIMD, async, targets, and C interop.",
    kind: "article",
  },
  "/manual": {
    title: "Agni Technical Manual — Agni",
    description:
      "Deep technical reference for Agni semantics, ownership, borrowing, checked errors, modules, concurrency, SIMD, async, targets, and C interop.",
    kind: "article",
  },
  "/std": {
    title: "Agni Standard Library Documentation — Agni",
    description:
      "API reference for Agni standard library modules including collections, fs, net, sync, atomic, simd, task, crypto, and more.",
    kind: "article",
  },
  "/errors": {
    title: "Agni Compiler Diagnostics & Error Index — Agni",
    description:
      "Look up Agni errors, warnings, formatter diagnostics and runtime panics by code, with explanations and links to the manual.",
    kind: "article",
  },
  "/ecosystem": {
    title: "Ecosystem & Official Packages — Agni",
    description:
      "Explore official Agni packages for web APIs, SQL databases, CLIs, desktop UI, graphics, services, and networking.",
    kind: "article",
  },
  "/examples": {
    title: "Curated Examples — Agni",
    description:
      "Run verified Agni examples covering Hello World, values, structs, ownership, error handling, Weft, Warp, and Cord.",
    kind: "article",
  },
  "/releases": {
    title: "Releases — Agni",
    description:
      "Release notes, asset metadata, and snapshot status for published Agni toolchain versions.",
    kind: "article",
  },
  "/support": {
    title: "Platform & Feature Support Matrix — Agni",
    description:
      "Evidence levels for Agni platforms and language features across Windows x64, Linux x64, and cross-target checks.",
    kind: "article",
  },
  "/learn": {
    title: "Learn Agni — Guided Paths & Editor Setup",
    description:
      "Guided learning paths for first programs, CLIs, backends, desktop UI, and native interop, plus VS Code and Zed setup.",
    kind: "article",
  },
  "/play": {
    title: "Playground — Agni",
    description:
      "Edit vetted Agni snippets, inspect local CLI commands, and explore the F2 asynchronous check/run/format job contract.",
    kind: "article",
  },
  "/why": {
    title: "Why Agni? — Comparisons & Tradeoffs",
    description:
      "Honest comparisons of Agni against C/C++, Rust, Go, Zig, and C# without unmeasured performance claims.",
    kind: "article",
  },
};

for (const l of tourLessons) {
  routeMeta[`/tour/${l.slug}`] = {
    title: `${l.title} — Agni Language Tour`,
    description: l.summary || `Agni Language Tour Lesson ${l.num}: ${l.title}.`,
    kind: "article",
  };
}

for (const d of docs) {
  routeMeta[`/docs/${d.slug}`] = {
    title: `${d.title} — Agni Technical Manual`,
    description: d.summary || `Agni Technical Manual: ${d.title}.`,
    kind: "article",
  };
  routeMeta[`/manual/${d.slug}`] = {
    title: `${d.title} — Agni Technical Manual`,
    description: d.summary || `Agni Technical Manual: ${d.title}.`,
    kind: "article",
  };
}

const repoExampleSlugs = [];
const repoExamplesJsonPath = path.join(outDir, "repo-examples.json");
if (fs.existsSync(repoExamplesJsonPath)) {
  const parsed = JSON.parse(fs.readFileSync(repoExamplesJsonPath, "utf8"));
  for (const ex of parsed.examples || []) {
    if (ex.slug) {
      repoExampleSlugs.push(ex.slug);
      routeMeta[`/examples/${ex.slug}`] = {
        title: `${ex.title} — Agni Examples`,
        description: (ex.summary || `Agni example: ${ex.title}.`).slice(0, 160),
        kind: "article",
      };
    }
  }
}

const packageExampleSlugs = [
  { slug: "web-api-weft", title: "Web API with Weft", desc: "Declare a Weft web service project and verify dependency wiring via pkg.agnilang.org." },
  { slug: "sqlite-warp", title: "SQLite with Warp", desc: "Pair Warp with the sql-sqlite driver for typed local database access." },
  { slug: "cli-cord", title: "CLI with Cord", desc: "Set up a command-line utility project with Cord for typed flags and subcommands." },
];
for (const ex of packageExampleSlugs) {
  routeMeta[`/examples/${ex.slug}`] = {
    title: `${ex.title} — Agni Examples`,
    description: ex.desc,
    kind: "article",
  };
}

const stdSlugs = [];
const stdJsonDir = path.join(outDir, "std");
if (fs.existsSync(stdJsonDir)) {
  for (const file of fs.readdirSync(stdJsonDir).filter((f) => f.endsWith(".json")).sort()) {
    const mod = JSON.parse(fs.readFileSync(path.join(stdJsonDir, file), "utf8"));
    if (mod.slug) {
      stdSlugs.push(mod.slug);
      const rawDesc = (mod.doc || "").replace(/\s+/g, " ").trim();
      routeMeta[`/std/${mod.slug}`] = {
        title: `${mod.modulePath || mod.slug} — Agni Standard Library`,
        description:
          rawDesc.length > 0
            ? rawDesc.slice(0, 160)
            : `Agni standard library module ${mod.modulePath || mod.slug} API reference.`,
        kind: "article",
      };
    }
  }
}

const errorCodes = [];
const incPath = path.join(repoRoot, "src", "diagnostic_index.inc");
if (fs.existsSync(incPath)) {
  const incSrc = fs.readFileSync(incPath, "utf8");
  for (const m of incSrc.matchAll(/^DIAGNOSTIC\(\s*([A-Z]\d{4})\s*,\s*"((?:[^"\\]|\\.)*)"\s*,/gm)) {
    errorCodes.push(m[1]);
    const desc = m[2].replace(/\\"/g, '"').replace(/\\\\/g, "\\");
    routeMeta[`/errors/${m[1]}`] = {
      title: `${m[1]} — Agni Diagnostic`,
      description: `Agni diagnostic ${m[1]}: ${desc}`.slice(0, 160),
      kind: "article",
    };
  }
}

const routeMetaTs = `// Auto-generated by scripts/gen-docs.mjs — do not edit manually.
export interface RouteMeta {
  title: string;
  description: string;
  kind: "home" | "article";
}

export const ROUTE_META: Record<string, RouteMeta> = ${JSON.stringify(routeMeta)};
`;
fs.writeFileSync(path.join(outDir, "route-meta.ts"), routeMetaTs, "utf8");

const urls = [
  "https://agnilang.org/",
  "https://agnilang.org/install",
  "https://agnilang.org/learn",
  "https://agnilang.org/play",
  "https://agnilang.org/ecosystem",
  "https://agnilang.org/examples",
  ...repoExampleSlugs.map((s) => `https://agnilang.org/examples/${s}`),
  ...packageExampleSlugs.map((e) => `https://agnilang.org/examples/${e.slug}`),
  "https://agnilang.org/releases",
  "https://agnilang.org/support",
  "https://agnilang.org/why",
  "https://agnilang.org/tour",
  ...tourLessons.map((l) => `https://agnilang.org/tour/${l.slug}`),
  "https://agnilang.org/docs",
  ...docs.map((d) => `https://agnilang.org/docs/${d.slug}`),
  "https://agnilang.org/std",
  ...stdSlugs.map((s) => `https://agnilang.org/std/${s}`),
  "https://agnilang.org/errors",
  ...errorCodes.map((c) => `https://agnilang.org/errors/${c}`),
];
const sitemapXml = `<?xml version="1.0" encoding="UTF-8"?>\n<urlset xmlns="http://www.sitemaps.org/schemas/sitemap/0.9">\n${urls
  .map((u) => `  <url><loc>${u}</loc></url>`)
  .join("\n")}\n</urlset>\n`;
fs.writeFileSync(path.join(publicDir, "sitemap.xml"), sitemapXml, "utf8");
fs.writeFileSync(
  path.join(publicDir, "robots.txt"),
  "User-agent: *\nAllow: /\nSitemap: https://agnilang.org/sitemap.xml\n",
  "utf8",
);

console.log(
  `Generated ${tourLessons.length} tour lessons + ${docs.length} manual chapters + ${repoExampleSlugs.length} repo examples + sitemap (${urls.length} URLs) into ${outDir}`,
);
