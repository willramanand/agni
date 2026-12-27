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

function cleanJsonDir(dir) {
  for (const entry of fs.readdirSync(dir)) {
    if (entry.endsWith(".json")) {
      fs.unlinkSync(path.join(dir, entry));
    }
  }
}

cleanJsonDir(chaptersOutDir);
cleanJsonDir(tourOutDir);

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

console.log(
  `Generated ${tourLessons.length} tour lessons + ${docs.length} manual chapters into ${outDir}`,
);
