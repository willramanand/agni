import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const siteRoot = path.resolve(__dirname, "..");
const repoRoot = path.resolve(siteRoot, "..");
const manualDir = path.join(repoRoot, "docs", "manual");
const stdIndexPath = path.join(repoRoot, "docs", "std-index.md");
const outDir = path.join(siteRoot, "src", "generated");
const chaptersOutDir = path.join(outDir, "chapters");

fs.mkdirSync(chaptersOutDir, { recursive: true });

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
    .replace(/\s+/g, "-")
    .replace(/-+/g, "-");
}

function normalizeBranding(md) {
  // Normalize legacy Crux branding in manual prose & code fences to Agni,
  // while preserving explicit C ABI symbol names like crux_panic / crux_rt_*.
  let out = md.replace(/\r\n/g, "\n");
  out = out.replace(/```crux\b/g, "```agni");
  out = out.replace(/```cx\b/g, "```agni");
  out = out.replace(/\bcrux\.toml\b/g, "agni.toml");
  out = out.replace(/\bcrux\.lock\b/g, "agni.lock");
  out = out.replace(/\bcrux-fmt\.toml\b/g, "agni-fmt.toml");
  out = out.replace(/\.crux\//g, ".agni/");
  out = out.replace(/\bCRUX_/g, "AGNI_");
  out = out.replace(/\bcruxc\b/g, "agnic");
  out = out.replace(/\bCrux\b/g, "Agni");
  out = out.replace(/\bcrux\b(?![_\w])/g, "agni");
  out = out.replace(/\.cx\b/g, ".agni");
  // Rewrite relative links to other manual chapters: (05-ownership.md#sec) -> (/docs/05-ownership#sec)
  out = out.replace(/\]\(([0-9]{2}-[a-z0-9-]+)\.md(#[^)]+)?\)/g, "](/docs/$1$2)");
  out = out.replace(/\]\(\.\.\/std-index\.md(#[^)]+)?\)/g, "](/docs/std-index$1)");
  return out;
}

function extractTitleAndToc(md, fallbackTitle) {
  const lines = md.split("\n");
  let title = fallbackTitle;
  let foundH1 = false;
  let summary = "";
  const toc = [];
  let inFence = false;
  const seenIds = new Map();

  for (const line of lines) {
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
      toc.push({ level, text, id });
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
  const content = normalizeBranding(raw);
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
  const content = normalizeBranding(raw);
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
      "Install the Agni compiler and toolchain on Windows, Linux, or macOS with one command, verify SHA-256 checksums, or build from source.",
    kind: "article",
  },
  "/docs": {
    title: "The Agni Programmer's Manual — Agni",
    description:
      "Comprehensive 29-chapter manual covering Agni ownership, borrowing, checked errors, modules, concurrency, SIMD, async, and C interop.",
    kind: "article",
  },
  "/std": {
    title: "Agni Standard Library Documentation — Agni",
    description:
      "Complete API reference for all 282 Agni standard library modules: collections, fs, net, sync, atomic, simd, task, crypto, and more.",
    kind: "article",
  },
  "/errors": {
    title: "Agni Compiler Diagnostics & Error Index — Agni",
    description:
      "Searchable reference of all Agni compiler error and diagnostic codes (E0001–E09xx) with explanations and manual chapter links.",
    kind: "article",
  },
};

for (const d of docs) {
  routeMeta[`/docs/${d.slug}`] = {
    title: `${d.title} — Agni Manual`,
    description: d.summary || `Agni Programmer's Manual: ${d.title}.`,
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
      title: `${m[1]} — Agni Compiler Error`,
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

const today = new Date().toISOString().slice(0, 10);
const urls = [
  "https://agnilang.org/",
  "https://agnilang.org/install",
  "https://agnilang.org/docs",
  ...docs.map((d) => `https://agnilang.org/docs/${d.slug}`),
  "https://agnilang.org/std",
  ...stdSlugs.map((s) => `https://agnilang.org/std/${s}`),
  "https://agnilang.org/errors",
  ...errorCodes.map((c) => `https://agnilang.org/errors/${c}`),
];
const sitemapXml = `<?xml version="1.0" encoding="UTF-8"?>\n<urlset xmlns="http://www.sitemaps.org/schemas/sitemap/0.9">\n${urls
  .map((u) => `  <url><loc>${u}</loc><lastmod>${today}</lastmod></url>`)
  .join("\n")}\n</urlset>\n`;
fs.writeFileSync(path.join(publicDir, "sitemap.xml"), sitemapXml, "utf8");
fs.writeFileSync(
  path.join(publicDir, "robots.txt"),
  "User-agent: *\nAllow: /\nSitemap: https://agnilang.org/sitemap.xml\n",
  "utf8",
);

console.log(
  `Generated ${docs.length} documentation chapters + sitemap (${urls.length} URLs) into ${outDir}`,
);
