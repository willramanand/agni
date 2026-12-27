import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";
import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

import {
  KNOWN_RELEASE_VERSIONS,
  PUBLIC_STATIC_FILES,
  ROUTE_BY_PATH,
  ROUTE_PAGES,
  ROUTE_REDIRECTS,
} from "../src/generated/route-inventory.ts";
import { STD_MODULES } from "../src/generated/std-manifest.ts";
import { ECOSYSTEM_GUIDES } from "../src/data/ecosystem.ts";
import { LEGACY_EXAMPLE_ALIASES } from "../src/data/examples.ts";
import { RELEASES } from "../src/data/releases.ts";
import { RELEASE_SNAPSHOTS } from "../src/generated/release-snapshots.ts";
import { buildPageHead, renderHeadHtml, SITE_ORIGIN } from "../src/lib/seo.ts";
import { resolveSiteRoute } from "../worker/routes.ts";
import { handleSiteRequest } from "../worker/index.ts";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const siteRoot = path.resolve(__dirname, "..");
const distDir = path.join(siteRoot, "dist");
const pagesDir = path.join(distDir, "__pages");
const publicDir = path.join(siteRoot, "public");
const reportDir = path.join(siteRoot, "build-reports");
const appTsxPath = path.join(siteRoot, "src", "App.tsx");

const MIME_BY_EXT = Object.assign(Object.create(null), {
  ".html": "text/html; charset=utf-8",
  ".js": "text/javascript; charset=utf-8",
  ".mjs": "text/javascript; charset=utf-8",
  ".cjs": "text/javascript; charset=utf-8",
  ".css": "text/css; charset=utf-8",
  ".svg": "image/svg+xml",
  ".png": "image/png",
  ".jpg": "image/jpeg",
  ".jpeg": "image/jpeg",
  ".webp": "image/webp",
  ".gif": "image/gif",
  ".ico": "image/x-icon",
  ".woff2": "font/woff2",
  ".woff": "font/woff",
  ".sh": "text/plain; charset=utf-8",
  ".ps1": "text/plain; charset=utf-8",
  ".txt": "text/plain; charset=utf-8",
  ".xml": "application/xml; charset=utf-8",
  ".json": "application/json; charset=utf-8",
  ".webmanifest": "application/manifest+json; charset=utf-8",
});

// ---------------------------------------------------------------------------
// Minimal strict HTML tokenizer & DOM summary extractor (zero dependencies)
// Handles multiline tags, quoted/unquoted/boolean attrs, comments, raw-text
// elements (<script>, <style>, <title>, <textarea>), and entity decoding.
// ---------------------------------------------------------------------------

const VOID_ELEMENTS = new Set([
  "area",
  "base",
  "br",
  "col",
  "embed",
  "hr",
  "img",
  "input",
  "link",
  "meta",
  "param",
  "source",
  "track",
  "wbr",
]);

const RAW_TEXT_ELEMENTS = new Set(["script", "style", "title", "textarea"]);

const BLOCK_ELEMENTS = new Set([
  "address", "article", "aside", "blockquote", "br", "dd", "details", "dialog",
  "div", "dl", "dt", "fieldset", "figcaption", "figure", "footer", "form",
  "h1", "h2", "h3", "h4", "h5", "h6", "header", "hr", "li", "main", "nav",
  "ol", "p", "pre", "section", "summary", "table", "tbody", "td", "tfoot",
  "th", "thead", "tr", "ul",
]);

const NAMED_ENTITIES = Object.assign(Object.create(null), {
  amp: "&",
  lt: "<",
  gt: ">",
  quot: '"',
  apos: "'",
  nbsp: "\u00a0",
  middot: "\u00b7",
  mdash: "\u2014",
  ndash: "\u2013",
  hellip: "\u2026",
  copy: "\u00a9",
  rarr: "\u2192",
  larr: "\u2190",
});

function decodeEntities(raw) {
  if (!raw || raw.indexOf("&") === -1) return raw;
  let out = "";
  let i = 0;
  while (i < raw.length) {
    const amp = raw.indexOf("&", i);
    if (amp === -1) {
      out += raw.slice(i);
      break;
    }
    out += raw.slice(i, amp);
    const semi = raw.indexOf(";", amp + 1);
    if (semi === -1 || semi - amp > 12) {
      out += "&";
      i = amp + 1;
      continue;
    }
    const entity = raw.slice(amp + 1, semi);
    if (entity.startsWith("#x") || entity.startsWith("#X")) {
      const code = Number.parseInt(entity.slice(2), 16);
      out += Number.isFinite(code) && code >= 0 && code <= 0x10ffff ? String.fromCodePoint(code) : raw.slice(amp, semi + 1);
    } else if (entity.startsWith("#")) {
      const code = Number.parseInt(entity.slice(1), 10);
      out += Number.isFinite(code) && code >= 0 && code <= 0x10ffff ? String.fromCodePoint(code) : raw.slice(amp, semi + 1);
    } else if (Object.hasOwn(NAMED_ENTITIES, entity)) {
      out += NAMED_ENTITIES[entity];
    } else {
      out += raw.slice(amp, semi + 1);
    }
    i = semi + 1;
  }
  return out;
}

function isWs(ch) {
  return ch === " " || ch === "\t" || ch === "\n" || ch === "\r" || ch === "\f";
}

function isNameChar(ch) {
  const c = ch.charCodeAt(0);
  return (
    (c >= 97 && c <= 122) || // a-z
    (c >= 65 && c <= 90) || // A-Z
    (c >= 48 && c <= 57) || // 0-9
    ch === "-" ||
    ch === "_" ||
    ch === ":" ||
    ch === "."
  );
}

/**
 * Parses an HTML attribute list starting just after the tag name until `>` or `/>`.
 * Returns `{ attrs, selfClosing, endIndex }`.
 */
function parseOpenTag(html, startPos) {
  let i = startPos;
  const len = html.length;
  const attrs = Object.create(null);
  let selfClosing = false;

  while (i < len) {
    while (i < len && isWs(html[i])) i++;
    if (i >= len) break;
    if (html[i] === ">") {
      return { attrs, selfClosing: false, endIndex: i + 1 };
    }
    if (html[i] === "/" && html[i + 1] === ">") {
      return { attrs, selfClosing: true, endIndex: i + 2 };
    }
    if (html[i] === "/") {
      i++;
      continue;
    }

    const nameStart = i;
    while (i < len && !isWs(html[i]) && html[i] !== "=" && html[i] !== ">" && html[i] !== "/") {
      i++;
    }
    const name = html.slice(nameStart, i).toLowerCase();
    if (!name) {
      i++;
      continue;
    }

    while (i < len && isWs(html[i])) i++;
    let value = "";
    if (i < len && html[i] === "=") {
      i++;
      while (i < len && isWs(html[i])) i++;
      if (i < len && (html[i] === '"' || html[i] === "'")) {
        const quote = html[i++];
        const valStart = i;
        while (i < len && html[i] !== quote) i++;
        value = decodeEntities(html.slice(valStart, i));
        if (i < len && html[i] === quote) i++;
      } else {
        const valStart = i;
        while (i < len && !isWs(html[i]) && html[i] !== ">") i++;
        value = decodeEntities(html.slice(valStart, i));
      }
    }
    if (!Object.hasOwn(attrs, name)) {
      attrs[name] = value;
    }
  }
  return { attrs, selfClosing, endIndex: len };
}

function findRawTextClose(html, tagName, startPos) {
  const target = `</${tagName}`;
  let i = startPos;
  const len = html.length;
  while (i < len) {
    const idx = html.indexOf("<", i);
    if (idx === -1) return null;
    if (
      html.slice(idx, idx + target.length).toLowerCase() === target &&
      idx + target.length < len
    ) {
      const next = html[idx + target.length];
      if (next === ">" || next === "/" || isWs(next)) {
        const closeGt = html.indexOf(">", idx + target.length);
        if (closeGt !== -1) {
          return { textEnd: idx, tagEnd: closeGt + 1 };
        }
      }
    }
    i = idx + 1;
  }
  return null;
}

/**
 * Tokenizes HTML into structured events and extracts SEO/structural metrics in one pass.
 */
function parseHtmlDocument(html) {
  const len = html.length;
  let i = 0;

  let inHead = false;
  let inMain = false;
  let mainDepth = 0;
  let mainAttrs = null;
  let mainHasAnimatePulse = false;
  let mainTextParts = [];

  let inH1 = false;
  let h1Depth = 0;
  let currentH1Parts = [];
  const h1s = [];

  let inBreadcrumbNav = false;
  let breadcrumbDepth = 0;
  const breadcrumbLinks = [];
  const breadcrumbItems = [];
  let inBreadcrumbLi = false;
  let currentLiParts = [];
  let currentLiHref = null;
  let currentLiAriaCurrent = null;

  let inAnchor = false;
  let currentAnchorHref = null;
  let currentAnchorParts = [];
  const links = [];

  let inScript = false;
  let inStyle = false;
  let inTitle = false;

  const titles = [];
  const metas = [];
  const headLinks = [];
  const jsonLdBlocks = [];
  const allScripts = [];
  const allIds = [];
  const duplicateIds = new Set();
  const seenIds = new Set();
  let rootAttrs = null;
  const visibleTextParts = [];

  const handleOpen = (tag, attrs, selfClosing) => {
    const isVoid = VOID_ELEMENTS.has(tag) || selfClosing;

    if (Object.hasOwn(attrs, "id") && attrs.id !== "") {
      const id = attrs.id;
      allIds.push(id);
      if (seenIds.has(id)) {
        duplicateIds.add(id);
      } else {
        seenIds.add(id);
      }
      if (id === "root") {
        rootAttrs = attrs;
      }
    }

    if (tag === "head" && !isVoid) inHead = true;

    if (inHead) {
      if (tag === "meta") metas.push(attrs);
      if (tag === "link") headLinks.push(attrs);
    }

    if (tag === "main" && !isVoid) {
      if (!inMain) {
        inMain = true;
        mainDepth = 1;
        mainAttrs = attrs;
      } else {
        mainDepth++;
      }
    } else if (inMain && tag === "main" && isVoid) {
      mainAttrs = mainAttrs ?? attrs;
    }

    if (inMain && Object.hasOwn(attrs, "class")) {
      const classes = attrs.class.split(/\s+/);
      if (classes.includes("animate-pulse")) {
        mainHasAnimatePulse = true;
      }
    }

    if (BLOCK_ELEMENTS.has(tag)) {
      if (!inScript && !inStyle && !inTitle && !inHead) visibleTextParts.push(" ");
      if (inMain && !inScript && !inStyle) mainTextParts.push(" ");
      if (inH1) currentH1Parts.push(" ");
      if (inBreadcrumbLi && !inScript && !inStyle) currentLiParts.push(" ");
      if (inAnchor) currentAnchorParts.push(" ");
    }

    if (tag === "h1" && !isVoid) {
      if (!inH1) {
        inH1 = true;
        h1Depth = 1;
        currentH1Parts = [];
      } else {
        h1Depth++;
      }
    }

    if (tag === "nav" && !isVoid) {
      const ariaLabel = attrs["aria-label"];
      if (!inBreadcrumbNav && ariaLabel && ariaLabel.toLowerCase() === "breadcrumb") {
        inBreadcrumbNav = true;
        breadcrumbDepth = 1;
      } else if (inBreadcrumbNav) {
        breadcrumbDepth++;
      }
    } else if (inBreadcrumbNav && tag === "nav" && isVoid) {
      // ignore void nav
    }

    if (inBreadcrumbNav) {
      if (tag === "li" && !isVoid) {
        inBreadcrumbLi = true;
        currentLiParts = [];
        currentLiHref = null;
        currentLiAriaCurrent = null;
      }
      if (tag === "a" && Object.hasOwn(attrs, "href")) {
        breadcrumbLinks.push(attrs.href);
        if (inBreadcrumbLi) currentLiHref = attrs.href;
      }
      if (inBreadcrumbLi && attrs["aria-current"]) {
        currentLiAriaCurrent = attrs["aria-current"];
      }
    }

    if (tag === "a" && Object.hasOwn(attrs, "href") && !isVoid) {
      inAnchor = true;
      currentAnchorHref = attrs.href;
      currentAnchorParts = [];
    } else if (tag === "a" && Object.hasOwn(attrs, "href") && isVoid) {
      links.push({ href: attrs.href, text: "" });
    }
  };

  const handleClose = (tag) => {
    if (BLOCK_ELEMENTS.has(tag)) {
      if (!inScript && !inStyle && !inTitle && !inHead) visibleTextParts.push(" ");
      if (inMain && !inScript && !inStyle) mainTextParts.push(" ");
      if (inH1) currentH1Parts.push(" ");
      if (inBreadcrumbLi && !inScript && !inStyle) currentLiParts.push(" ");
      if (inAnchor) currentAnchorParts.push(" ");
    }
    if (tag === "head") inHead = false;
    if (tag === "main" && inMain) {
      mainDepth--;
      if (mainDepth === 0) inMain = false;
    }
    if (tag === "h1" && inH1) {
      h1Depth--;
      if (h1Depth === 0) {
        inH1 = false;
        h1s.push(currentH1Parts.join("").replace(/\s+/g, " ").trim());
      }
    }
    if (tag === "li" && inBreadcrumbNav && inBreadcrumbLi) {
      inBreadcrumbLi = false;
      breadcrumbItems.push({
        href: currentLiHref,
        ariaCurrent: currentLiAriaCurrent,
        text: currentLiParts.join("").replace(/\s+/g, " ").trim(),
      });
    }
    if (tag === "nav" && inBreadcrumbNav) {
      breadcrumbDepth--;
      if (breadcrumbDepth === 0) inBreadcrumbNav = false;
    }
    if (tag === "a" && inAnchor) {
      inAnchor = false;
      links.push({
        href: currentAnchorHref,
        text: currentAnchorParts.join("").replace(/\s+/g, " ").trim(),
      });
      currentAnchorHref = null;
    }
  };

  const handleText = (rawText) => {
    const text = decodeEntities(rawText);
    if (!text) return;
    if (!inScript && !inStyle && !inTitle && !inHead) {
      visibleTextParts.push(text);
    }
    if (inMain && !inScript && !inStyle) {
      mainTextParts.push(text);
    }
    if (inH1) currentH1Parts.push(text);
    if (inBreadcrumbLi && !inScript && !inStyle) currentLiParts.push(text);
    if (inAnchor) currentAnchorParts.push(text);
  };

  while (i < len) {
    const lt = html.indexOf("<", i);
    if (lt === -1) {
      handleText(html.slice(i));
      break;
    }
    if (lt > i) {
      handleText(html.slice(i, lt));
    }
    if (lt + 1 >= len) break;

    // Comment
    if (html.startsWith("<!--", lt)) {
      const end = html.indexOf("-->", lt + 4);
      i = end === -1 ? len : end + 3;
      continue;
    }

    // Doctype / declaration / PI
    if (html[lt + 1] === "!" || html[lt + 1] === "?") {
      const end = html.indexOf(">", lt + 2);
      i = end === -1 ? len : end + 1;
      continue;
    }

    // Closing tag
    if (html[lt + 1] === "/") {
      let j = lt + 2;
      while (j < len && isWs(html[j])) j++;
      const nameStart = j;
      while (j < len && isNameChar(html[j])) j++;
      const tag = html.slice(nameStart, j).toLowerCase();
      const end = html.indexOf(">", j);
      if (tag) handleClose(tag);
      i = end === -1 ? len : end + 1;
      continue;
    }

    // Opening tag
    let j = lt + 1;
    if (!isNameChar(html[j])) {
      handleText("<");
      i = lt + 1;
      continue;
    }
    const nameStart = j;
    while (j < len && isNameChar(html[j])) j++;
    const tag = html.slice(nameStart, j).toLowerCase();
    const { attrs, selfClosing, endIndex } = parseOpenTag(html, j);
    i = endIndex;

    if (RAW_TEXT_ELEMENTS.has(tag) && !selfClosing) {
      const close = findRawTextClose(html, tag, i);
      const rawContent = close ? html.slice(i, close.textEnd) : html.slice(i);
      if (tag === "title" && inHead) {
        titles.push(decodeEntities(rawContent).trim());
      } else if (tag === "script") {
        if (Object.hasOwn(attrs, "id") && attrs.id !== "") {
          allIds.push(attrs.id);
          if (seenIds.has(attrs.id)) duplicateIds.add(attrs.id);
          else seenIds.add(attrs.id);
        }
        allScripts.push({ attrs, content: rawContent });
        if (inHead && (attrs.type ?? "").toLowerCase() === "application/ld+json") {
          jsonLdBlocks.push(rawContent);
        }
      }
      if (tag === "script") {
        inScript = false;
      } else if (tag === "style") {
        inStyle = false;
      } else if (tag === "title") {
        inTitle = false;
      }
      i = close ? close.tagEnd : len;
      continue;
    }

    handleOpen(tag, attrs, selfClosing);
  }

  return {
    titles,
    metas,
    headLinks,
    jsonLdBlocks,
    allScripts,
    mainAttrs,
    mainText: mainTextParts.join("").replace(/\s+/g, " ").trim(),
    mainHasAnimatePulse,
    h1s,
    breadcrumbLinks,
    breadcrumbItems,
    links,
    allIds,
    idSet: seenIds,
    duplicateIds: [...duplicateIds],
    rootAttrs,
    visibleText: visibleTextParts.join("").replace(/\s+/g, " ").trim(),
  };
}

// ---------------------------------------------------------------------------
// Strict XML parser for sitemap.xml (zero dependencies)
// ---------------------------------------------------------------------------

function parseSitemapXml(xml) {
  const errors = [];
  const trimmed = xml.trim();
  let i = 0;
  if (trimmed.startsWith("<?xml")) {
    const end = trimmed.indexOf("?>");
    if (end === -1) return { locs: [], unexpectedTags: [], errors: ["Unclosed XML declaration"] };
    i = end + 2;
  }

  const stack = [];
  const locs = [];
  const unexpectedTags = new Set();
  let inLoc = false;
  let locBuf = "";

  while (i < trimmed.length) {
    const lt = trimmed.indexOf("<", i);
    if (lt === -1) {
      if (inLoc) locBuf += trimmed.slice(i);
      break;
    }
    const text = trimmed.slice(i, lt);
    if (inLoc) locBuf += text;
    if (trimmed.startsWith("<!--", lt)) {
      const end = trimmed.indexOf("-->", lt + 4);
      if (end === -1) {
        errors.push("Unclosed XML comment");
        break;
      }
      i = end + 3;
      continue;
    }
    const gt = trimmed.indexOf(">", lt + 1);
    if (gt === -1) {
      errors.push(`Unclosed XML tag at offset ${lt}`);
      break;
    }
    const rawTag = trimmed.slice(lt + 1, gt).trim();
    if (rawTag.startsWith("/")) {
      const name = rawTag.slice(1).trim();
      const top = stack.pop();
      if (top !== name) {
        errors.push(`Mismatched XML closing tag </${name}> (expected </${top ?? "EOF"}>)`);
      }
      if (name === "loc" && inLoc) {
        locs.push(decodeEntities(locBuf.trim()));
        inLoc = false;
        locBuf = "";
      }
    } else {
      const selfClosing = rawTag.endsWith("/");
      const body = selfClosing ? rawTag.slice(0, -1).trim() : rawTag;
      const spaceIdx = body.search(/\s/);
      const name = spaceIdx === -1 ? body : body.slice(0, spaceIdx);
      if (name !== "urlset" && name !== "url" && name !== "loc") {
        unexpectedTags.add(name);
      }
      if (!selfClosing) {
        stack.push(name);
        if (name === "loc") {
          inLoc = true;
          locBuf = "";
        }
      }
    }
    i = gt + 1;
  }

  if (stack.length > 0) {
    errors.push(`Unclosed XML tags: ${stack.join(", ")}`);
  }
  return { locs, unexpectedTags: [...unexpectedTags], errors };
}

// ---------------------------------------------------------------------------
// Mock env.ASSETS backed by site/dist/ on disk
// ---------------------------------------------------------------------------

function createDiskAssetsEnv(overrideFn = null) {
  return {
    ASSETS: {
      async fetch(request) {
        const url = new URL(request.url);
        if (overrideFn) {
          const overridden = overrideFn(url.pathname, request);
          if (overridden) return overridden;
        }
        const safeRel = url.pathname.replace(/^\/+/, "");
        const resolved = path.resolve(distDir, safeRel);
        if (!resolved.startsWith(distDir + path.sep) && resolved !== distDir) {
          return new Response("Not Found", { status: 404 });
        }
        if (!fs.existsSync(resolved) || !fs.statSync(resolved).isFile()) {
          return new Response("Not Found", { status: 404 });
        }
        const ext = path.extname(resolved).toLowerCase();
        const contentType = MIME_BY_EXT[ext] ?? "application/octet-stream";
        const body = request.method === "HEAD" ? null : fs.readFileSync(resolved);
        return new Response(body, {
          status: 200,
          headers: {
            "content-type": contentType,
            "content-length": String(fs.statSync(resolved).size),
          },
        });
      },
    },
  };
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

function getMetaContent(doc, attrName, attrValue) {
  return doc.metas
    .filter((m) => (m[attrName] ?? "").toLowerCase() === attrValue.toLowerCase())
    .map((m) => m.content ?? "");
}

function getCanonicalLinks(doc) {
  return doc.headLinks
    .filter((l) => (l.rel ?? "").toLowerCase().split(/\s+/).includes("canonical"))
    .map((l) => l.href ?? "");
}

function extractJsonLdGraph(doc, contextLabel) {
  const nodes = [];
  for (const raw of doc.jsonLdBlocks) {
    let parsed;
    try {
      parsed = JSON.parse(raw);
    } catch (err) {
      throw new Error(`Invalid JSON-LD on ${contextLabel}: ${err.message}`);
    }
    if (Array.isArray(parsed?.["@graph"])) {
      nodes.push(...parsed["@graph"]);
    } else if (parsed && typeof parsed === "object") {
      nodes.push(parsed);
    }
  }
  return nodes;
}

function parseAppRouteFamilies(source) {
  const families = [];
  const re = /<Route\s+path="([^"]+)"/g;
  let m;
  while ((m = re.exec(source)) !== null) {
    const p = m[1];
    if (p === "*") continue;
    families.push(p);
  }
  return families;
}

async function run() {
  const startedAt = Date.now();
  const checkResults = {};
  const failures = [];

  async function check(id, name, fn) {
    try {
      const detail = await fn();
      checkResults[id] = { name, status: "PASS", detail: detail ?? null };
    } catch (err) {
      const message = err instanceof Error ? err.message : String(err);
      checkResults[id] = { name, status: "FAIL", error: message };
      failures.push(`${id} (${name}): ${message}`);
    }
  }

  const latestRelease = RELEASES[0].version;
  const latestSnapshot = RELEASE_SNAPSHOTS[0].version;
  const nestedStdMod = STD_MODULES.find((m) => m.slug.includes("/"));
  assert.ok(nestedStdMod, "Expected at least one nested std module in STD_MODULES");
  const env = createDiskAssetsEnv();

  // Cache parsed canonical HTML documents once for H01, H04, H05, C01
  const parsedPages = new Map();
  const pageBytes = new Map();
  for (const page of ROUTE_PAGES) {
    const filePath = path.join(pagesDir, `${page.fileKey}.html`);
    assert.ok(fs.existsSync(filePath), `Missing prerendered file: ${filePath}`);
    const html = fs.readFileSync(filePath, "utf8");
    pageBytes.set(page.path, Buffer.byteLength(html, "utf8"));
    parsedPages.set(page.path, parseHtmlDocument(html));
  }

  // R01: Determinism & inventory integrity
  await check("R01", "Determinism & inventory integrity", () => {
    const seen = new Set();
    const seenLower = new Set();
    for (let i = 0; i < ROUTE_PAGES.length; i++) {
      const p = ROUTE_PAGES[i];
      if (i > 0) {
        const prev = ROUTE_PAGES[i - 1];
        assert.ok(
          prev.path < p.path,
          `ROUTE_PAGES not sorted at index ${i}: ${prev.path} >= ${p.path}`,
        );
      }
      assert.ok(!seen.has(p.path), `Duplicate ROUTE_PAGES path: ${p.path}`);
      seen.add(p.path);
      const lower = p.path.toLowerCase();
      assert.ok(!seenLower.has(lower), `Case collision in ROUTE_PAGES: ${p.path}`);
      seenLower.add(lower);
    }
    for (const guide of ECOSYSTEM_GUIDES) {
      assert.ok(
        Object.hasOwn(ROUTE_BY_PATH, `/ecosystem/${guide.slug}`),
        `Missing ecosystem guide in ROUTE_PAGES: ${guide.slug}`,
      );
    }
    for (const rel of RELEASES) {
      const substantive =
        Boolean(rel.summary && rel.summary.trim().length > 0) &&
        Array.isArray(rel.highlights) &&
        rel.highlights.length > 0;
      if (substantive) {
        assert.ok(
          Object.hasOwn(ROUTE_BY_PATH, `/releases/${rel.version}`),
          `Missing substantive release in ROUTE_PAGES: ${rel.version}`,
        );
      }
    }
    return { routePageCount: ROUTE_PAGES.length, ecosystemGuides: ECOSYSTEM_GUIDES.length };
  });

  // R02: Route/Manifest/Worker parity
  await check("R02", "Route/Manifest/Worker parity", () => {
    const appSrc = fs.readFileSync(appTsxPath, "utf8");
    const routeFamilies = parseAppRouteFamilies(appSrc);
    assert.ok(routeFamilies.length >= 20, `Unexpectedly few App.tsx routes: ${routeFamilies.length}`);

    for (const fam of routeFamilies) {
      if (fam === "/manual" || fam === "/manual/:slug") {
        assert.equal(ROUTE_REDIRECTS["/manual"], "/docs", "/manual must redirect to /docs");
        continue;
      }
      if (fam === "/v/:version" || fam === "/v/:version/*") {
        const dec = resolveSiteRoute(`/v/${latestSnapshot}`);
        assert.equal(dec.status, 200, `/v/${latestSnapshot} must resolve to 200`);
        continue;
      }
      if (fam.includes(":")) {
        const prefix = fam.slice(0, fam.indexOf(":"));
        const match = ROUTE_PAGES.find((p) => p.path.startsWith(prefix) && p.path !== prefix.slice(0, -1));
        assert.ok(match, `No canonical ROUTE_PAGES entry matching dynamic route ${fam}`);
        const dec = resolveSiteRoute(match.path);
        assert.equal(dec.status, 200, `Expected 200 for ${match.path}, got ${dec.status}`);
        assert.notEqual(dec.fileKey, "home", `Dynamic route ${match.path} fell back to home`);
      } else if (fam.endsWith("/*")) {
        const base = fam.slice(0, -2);
        const match = ROUTE_PAGES.find((p) => p.path.startsWith(`${base}/`));
        assert.ok(match, `No canonical ROUTE_PAGES entry matching wildcard route ${fam}`);
        const dec = resolveSiteRoute(match.path);
        assert.equal(dec.status, 200, `Expected 200 for ${match.path}, got ${dec.status}`);
        assert.notEqual(dec.fileKey, "home", `Wildcard route ${match.path} fell back to home`);
      } else {
        assert.ok(Object.hasOwn(ROUTE_BY_PATH, fam), `Static App.tsx route missing from ROUTE_BY_PATH: ${fam}`);
        const dec = resolveSiteRoute(fam);
        assert.equal(dec.status, 200, `Expected 200 for ${fam}, got ${dec.status}`);
        if (fam !== "/") {
          assert.notEqual(dec.fileKey, "home", `Static route ${fam} fell back to home`);
        }
      }
    }

    for (const page of ROUTE_PAGES) {
      const dec = resolveSiteRoute(page.path);
      assert.equal(dec.status, 200, `Canonical ${page.path} resolved to ${dec.status}`);
      assert.equal(dec.fileKey, page.fileKey, `fileKey mismatch for ${page.path}`);
    }
    return { appRouteCount: routeFamilies.length, canonicalVerified: ROUTE_PAGES.length };
  });

  // R03: Redirects
  await check("R03", "Redirects (single-hop 301 & zero alias links)", async () => {
    const cases = [];
    for (const [alias, target] of Object.entries(LEGACY_EXAMPLE_ALIASES)) {
      cases.push([`https://agnilang.org/examples/${alias}`, `https://agnilang.org/examples/${target}`]);
    }
    cases.push(
      ["https://agnilang.org/manual", "https://agnilang.org/docs"],
      ["https://agnilang.org/manual/05-ownership", "https://agnilang.org/docs/05-ownership"],
      ["https://agnilang.org/errors/e0202", "https://agnilang.org/errors/E0202"],
      ["https://www.agnilang.org/why", "https://agnilang.org/why"],
      ["https://www.agnilang.org/examples/hello-world?ref=1", "https://agnilang.org/examples/basics-hello?ref=1"],
      ["https://agnilang.org/install/", "https://agnilang.org/install"],
      ["https://agnilang.org/index.html", "https://agnilang.org/"],
      ["https://agnilang.org/std/std::collection", "https://agnilang.org/std/collection"],
    );

    for (const [src, expectedLocation] of cases) {
      const res = await handleSiteRequest(new Request(src, { method: "GET" }), env);
      assert.equal(res.status, 301, `Expected 301 for ${src}, got ${res.status}`);
      assert.equal(res.headers.get("location"), expectedLocation, `Bad Location for ${src}`);
    }

    // Zero alias links in sitemap.xml
    const sitemapXml = fs.readFileSync(path.join(publicDir, "sitemap.xml"), "utf8");
    const parsedSitemap = parseSitemapXml(sitemapXml);
    for (const loc of parsedSitemap.locs) {
      const u = new URL(loc);
      assert.ok(
        !Object.hasOwn(ROUTE_REDIRECTS, u.pathname),
        `Sitemap contains redirect alias: ${loc}`,
      );
      assert.ok(!u.pathname.startsWith("/manual"), `Sitemap contains /manual URL: ${loc}`);
    }

    // Zero alias links in prerendered HTML <a href>
    const aliasHits = [];
    for (const page of ROUTE_PAGES) {
      const doc = parsedPages.get(page.path);
      for (const link of doc.links) {
        if (!link.href.startsWith("/") || link.href.startsWith("//")) continue;
        const u = new URL(link.href, SITE_ORIGIN);
        if (Object.hasOwn(ROUTE_REDIRECTS, u.pathname)) {
          aliasHits.push(`${page.path} -> ${link.href}`);
        }
      }
    }
    assert.equal(aliasHits.length, 0, `Prerendered HTML contains alias links: ${aliasHits.slice(0, 10).join(", ")}`);
    return { redirectCasesTested: cases.length };
  });

  // R04: Real 404s
  await check("R04", "Real 404s (GET & HEAD, noindex, no canonical, no schema)", async () => {
    const misses = [
      "/docs/99-nope",
      "/tour/99-nope",
      "/ecosystem/nope",
      "/std/nope/deep",
      "/examples/nope",
      "/releases/99.99.99",
      "/errors/E9999",
      "/manual/99-nope",
      "/nonexistent-page",
    ];
    for (const p of misses) {
      const getRes = await handleSiteRequest(new Request(`${SITE_ORIGIN}${p}`, { method: "GET" }), env);
      assert.equal(getRes.status, 404, `GET ${p} expected 404, got ${getRes.status}`);
      const html = await getRes.text();
      const doc = parseHtmlDocument(html);
      assert.equal(getCanonicalLinks(doc).length, 0, `404 ${p} must not emit canonical`);
      assert.equal(doc.jsonLdBlocks.length, 0, `404 ${p} must not emit JSON-LD`);
      const robots = getMetaContent(doc, "name", "robots").join(",").toLowerCase();
      assert.ok(robots.includes("noindex"), `404 ${p} must emit meta robots noindex`);
      if (p === "/errors/E9999") {
        assert.ok(!doc.visibleText.includes("E0202") || !doc.visibleText.includes("E0301"), "/errors/E9999 must not dump full error catalog");
      }

      const headRes = await handleSiteRequest(new Request(`${SITE_ORIGIN}${p}`, { method: "HEAD" }), env);
      assert.equal(headRes.status, 404, `HEAD ${p} expected 404, got ${headRes.status}`);
      assert.equal(headRes.body, null, `HEAD ${p} must have null body`);
    }
    return { missPathsTested: misses.length };
  });

  // R05: Safety & malformed paths
  await check("R05", "Safety & malformed paths (no 200 homepage or open redirect)", async () => {
    const badPaths = [
      "/docs/%E0%A4%A",
      "/docs/%2e%2e",
      "/docs/%2f%2fevil.com",
      "/docs//01-tour",
      "/docs/..",
      "/v/toString",
      "/docs/__proto__",
      "/examples/constructor",
      "/__pages/home.html",
    ];
    const normalizedByUrlParser = [];
    for (const rawPath of badPaths) {
      const pure = resolveSiteRoute(rawPath);
      assert.ok(
        pure.status === 400 || pure.status === 404,
        `Pure resolveSiteRoute(${rawPath}) returned ${pure.status}`,
      );
      const parsedUrl = new URL(`${SITE_ORIGIN}${rawPath}`);
      const res = await handleSiteRequest(new Request(`${SITE_ORIGIN}${rawPath}`, { method: "GET" }), env);
      assert.equal(res.headers.get("location"), null, `Unexpected redirect on ${rawPath}`);
      if (parsedUrl.pathname === "/" && (rawPath.includes("..") || rawPath.toLowerCase().includes("%2e%2e"))) {
        // WHATWG URL parser collapses dot segments before the Worker sees the request.
        normalizedByUrlParser.push(rawPath);
        assert.equal(res.status, 200, `URL-normalized ${rawPath} -> / expected 200, got ${res.status}`);
      } else {
        assert.ok(
          res.status === 400 || res.status === 404,
          `Worker GET ${rawPath} expected 400/404, got ${res.status}`,
        );
      }
    }
    return { badPathsTested: badPaths.length, normalizedByUrlParser };
  });

  // R06: /v Versioned routes
  await check("R06", "/v versioned wayfinding routes & sitemap exclusion", async () => {
    const vOk = [`/v/${latestSnapshot}`, `/v/${latestSnapshot}/docs/01-tour`];
    for (const p of vOk) {
      const res = await handleSiteRequest(new Request(`${SITE_ORIGIN}${p}`), env);
      assert.equal(res.status, 200, `Expected 200 for ${p}, got ${res.status}`);
      assert.ok(
        (res.headers.get("x-robots-tag") ?? "").toLowerCase().includes("noindex"),
        `Expected X-Robots-Tag: noindex on ${p}`,
      );
      const doc = parseHtmlDocument(await res.text());
      assert.ok(
        getMetaContent(doc, "name", "robots").join(",").toLowerCase().includes("noindex"),
        `Expected meta robots noindex on ${p}`,
      );
    }

    const vMiss = [
      `/v/${latestSnapshot}/docs/99-missing`,
      "/v/99.99.99",
      `/v/${latestSnapshot}/docs/01-tour/extra`,
    ];
    for (const p of vMiss) {
      const res = await handleSiteRequest(new Request(`${SITE_ORIGIN}${p}`), env);
      assert.equal(res.status, 404, `Expected 404 for ${p}, got ${res.status}`);
    }

    const sitemapXml = fs.readFileSync(path.join(publicDir, "sitemap.xml"), "utf8");
    const parsedSitemap = parseSitemapXml(sitemapXml);
    assert.ok(
      !parsedSitemap.locs.some((loc) => new URL(loc).pathname.startsWith("/v/")),
      "sitemap.xml must not contain any /v/ URLs",
    );
    return { latestSnapshot, okChecked: vOk.length, missChecked: vMiss.length };
  });

  // H01: Prerendered HTML quality across ALL canonical pages
  await check("H01", "Prerendered HTML quality (all canonical pages)", () => {
    const problems = [];
    for (const page of ROUTE_PAGES) {
      const doc = parsedPages.get(page.path);
      if (!doc.mainAttrs || doc.mainAttrs.id !== "main-content") {
        problems.push(`${page.path}: missing <main id="main-content">`);
      }
      if (!doc.mainText) {
        problems.push(`${page.path}: empty <main>`);
      }
      if (doc.h1s.length !== 1 || !doc.h1s[0]) {
        problems.push(`${page.path}: expected 1 non-empty <h1>, got ${doc.h1s.length}`);
      }
      if (doc.titles.length !== 1 || !doc.titles[0]) {
        problems.push(`${page.path}: expected 1 non-empty <title>, got ${doc.titles.length}`);
      } else if (/—\s*Agni\s*—\s*Agni/.test(doc.titles[0])) {
        problems.push(`${page.path}: doubled Agni suffix in title: ${doc.titles[0]}`);
      }
      const descs = getMetaContent(doc, "name", "description");
      if (descs.length !== 1 || !descs[0].trim()) {
        problems.push(`${page.path}: expected 1 non-empty meta description, got ${descs.length}`);
      }
      const expectedCanonical = `${SITE_ORIGIN}${page.path}`;
      const canonicals = getCanonicalLinks(doc);
      if (canonicals.length !== 1 || canonicals[0] !== expectedCanonical) {
        problems.push(`${page.path}: canonical mismatch (${JSON.stringify(canonicals)} !== ${expectedCanonical})`);
      }
      if (page.index) {
        const robots = getMetaContent(doc, "name", "robots").join(",").toLowerCase();
        if (robots.includes("noindex")) {
          problems.push(`${page.path}: indexable canonical has noindex`);
        }
      }
      if (doc.mainHasAnimatePulse) {
        problems.push(`${page.path}: <main> contains animate-pulse skeleton`);
      }
      if (doc.duplicateIds.length > 0) {
        problems.push(`${page.path}: duplicate id(s): ${doc.duplicateIds.join(", ")}`);
      }
    }
    assert.equal(
      problems.length,
      0,
      `${problems.length} H01 violations; first 10:\n${problems.slice(0, 10).join("\n")}`,
    );
    return { pagesChecked: ROUTE_PAGES.length };
  });

  // H02/H03: Escaping & XSS safety
  await check("H02/H03", "Escaping & XSS safety in head renderer", () => {
    const hostile = `Hostile "quote" 'apos' & <tag> </script><script>alert(1)</script> $& $' 🔥`;
    const head = buildPageHead({
      status: 200,
      page: {
        path: "/docs/xss-test",
        kind: "chapter",
        sourceKey: "test:xss",
        fileKey: "docs/xss-test",
        title: hostile,
        description: hostile,
        heading: hostile,
        parentPath: "/docs",
        index: true,
        breadcrumbs: [
          { label: "Agni", path: "/" },
          { label: "Docs", path: "/docs" },
          { label: hostile, path: "/docs/xss-test" },
        ],
      },
    });
    const rendered = `<!doctype html><html><head>${renderHeadHtml(head)}</head><body></body></html>`;
    const doc = parseHtmlDocument(rendered);
    assert.equal(doc.titles[0], hostile, "Title did not round-trip escaped HTML safely");
    assert.equal(getMetaContent(doc, "name", "description")[0], hostile, "Description did not round-trip safely");
    assert.equal(doc.allScripts.length, 1, `Expected exactly 1 <script> tag, got ${doc.allScripts.length}`);
    assert.equal(doc.jsonLdBlocks.length, 1, "Expected exactly 1 JSON-LD block");
    assert.ok(!/<\/script>/i.test(doc.jsonLdBlocks[0]), "JSON-LD contains unescaped </script>");
    const parsedLd = JSON.parse(doc.jsonLdBlocks[0]);
    const articleNode = parsedLd["@graph"].find((n) => n["@type"] === "TechArticle");
    assert.equal(articleNode.headline, hostile, "JSON-LD headline did not preserve hostile string");
    return { scriptsRendered: doc.allScripts.length };
  });

  // H04: Entity graph & Breadcrumbs
  await check("H04", "Entity graph & Breadcrumbs parity", () => {
    // Home entity graph
    const homeDoc = parsedPages.get("/");
    const homeNodes = extractJsonLdGraph(homeDoc, "/");
    const types = new Set(homeNodes.map((n) => n["@type"]));
    const webSite = homeNodes.find((n) => n["@type"] === "WebSite");
    assert.ok(webSite, "Home JSON-LD missing WebSite");
    assert.equal(webSite["@id"], `${SITE_ORIGIN}/#website`);
    assert.equal(webSite.name, "Agni");
    assert.equal(webSite.alternateName, "Agni Programming Language");
    assert.ok(types.has("ComputerLanguage"), "Home JSON-LD missing ComputerLanguage");
    assert.ok(types.has("SoftwareSourceCode"), "Home JSON-LD missing SoftwareSourceCode");
    assert.ok(!types.has("SoftwareApplication"), "Home JSON-LD must not contain SoftwareApplication");
    assert.ok(!types.has("Organization"), "Home JSON-LD must not contain Organization");

    // Detail pages: BreadcrumbList matches visible <nav aria-label="Breadcrumb">
    const detailPages = [
      "/docs/06-borrowing",
      "/tour/01-getting-started",
      "/errors/E0202",
      "/examples/basics-hello",
      "/ecosystem/weft",
      "/std/collection",
      `/releases/${latestRelease}`,
    ];
    for (const p of detailPages) {
      const doc = parsedPages.get(p);
      assert.ok(doc, `Missing parsed doc for ${p}`);
      const nodes = extractJsonLdGraph(doc, p);
      const bc = nodes.find((n) => n["@type"] === "BreadcrumbList");
      assert.ok(bc && Array.isArray(bc.itemListElement), `${p} missing BreadcrumbList`);
      assert.ok(
        bc.itemListElement.length >= 2,
        `${p} BreadcrumbList must have >= 2 items, got ${bc.itemListElement.length}`,
      );
      assert.ok(
        doc.breadcrumbItems.length >= 2,
        `${p} visible breadcrumb nav must have >= 2 items, got ${doc.breadcrumbItems.length}`,
      );
      assert.equal(
        doc.breadcrumbItems.length,
        bc.itemListElement.length,
        `${p} breadcrumb count mismatch: nav=${doc.breadcrumbItems.length}, jsonLd=${bc.itemListElement.length}`,
      );
      for (let i = 0; i < bc.itemListElement.length; i++) {
        const el = bc.itemListElement[i];
        assert.equal(el.position, i + 1, `${p} breadcrumb position out of order at ${i}`);
        assert.ok(
          typeof el.item === "string" && el.item.startsWith(`${SITE_ORIGIN}/`),
          `${p} breadcrumb item URL invalid: ${el.item}`,
        );
        const navItem = doc.breadcrumbItems[i];
        if (navItem.href) {
          assert.equal(
            `${SITE_ORIGIN}${navItem.href}`,
            el.item,
            `${p} breadcrumb href mismatch at position ${i + 1}`,
          );
        } else {
          assert.equal(
            el.item,
            `${SITE_ORIGIN}${p}`,
            `${p} final breadcrumb item should match canonical URL`,
          );
        }
      }
    }

    // Top-level pages: NO BreadcrumbList
    const topLevel = ["/", "/install", "/why", "/docs", "/tour", "/std", "/errors"];
    for (const p of topLevel) {
      const doc = parsedPages.get(p);
      const nodes = extractJsonLdGraph(doc, p);
      assert.ok(
        !nodes.some((n) => n["@type"] === "BreadcrumbList"),
        `Top-level page ${p} must not emit BreadcrumbList`,
      );
    }
    return { detailChecked: detailPages.length, topLevelChecked: topLevel.length };
  });

  // H05: Hydration & content invariants
  await check("H05", "Hydration markers & content invariants", () => {
    const homeDoc = parsedPages.get("/");
    assert.ok(homeDoc.visibleText.includes("The Agni Programming Language"), "Home missing 'The Agni Programming Language'");
    assert.ok(homeDoc.visibleText.includes("Systems programming, forged for clarity."), "Home missing tagline");
    assert.ok(homeDoc.visibleText.includes("install.ps1"), "Home missing install.ps1 command");
    assert.ok(homeDoc.visibleText.includes("install.sh"), "Home missing install.sh command");
    assert.equal(homeDoc.rootAttrs?.["data-agni-ssr"], "1", "Home missing data-agni-ssr=1");
    assert.equal(homeDoc.rootAttrs?.["data-agni-ssr-path"], "/", "Home missing data-agni-ssr-path=/");

    const installDoc = parsedPages.get("/install");
    assert.ok(
      installDoc.visibleText.includes("install.ps1") && /windows|powershell/i.test(installDoc.visibleText),
      "/install missing Windows PowerShell command",
    );
    assert.ok(
      installDoc.visibleText.includes("install.sh") && /linux/i.test(installDoc.visibleText),
      "/install missing Linux x64 install command",
    );

    const e0202Doc = parsedPages.get("/errors/E0202");
    const e0202IdCount = e0202Doc.allIds.filter((id) => id === "E0202").length;
    assert.equal(e0202IdCount, 1, `/errors/E0202 must contain id="E0202" once, got ${e0202IdCount}`);
    assert.ok(e0202Doc.visibleText.includes("agni explain E0202"), "/errors/E0202 missing 'agni explain E0202'");
    assert.ok(
      e0202Doc.links.some((l) => l.href === "/docs/06-borrowing" || l.href.startsWith("/docs/06-borrowing#")),
      "/errors/E0202 missing link to /docs/06-borrowing",
    );
    const otherErrIds = e0202Doc.allIds.filter((id) => /^[EWF]\d{4}$/.test(id) && id !== "E0202");
    assert.ok(otherErrIds.length < 5, `/errors/E0202 appears to dump catalog (${otherErrIds.length} other diagnostic IDs)`);

    const playDoc = parsedPages.get("/play");
    const playMetaText = [
      ...playDoc.titles,
      ...getMetaContent(playDoc, "name", "description"),
    ].join(" ");
    assert.ok(!/\bF2\b/.test(playDoc.visibleText), "/play visible text must not contain F2 milestone");
    assert.ok(!/\bF2\b/.test(playMetaText), "/play metadata must not contain F2 milestone");

    const whyDoc = parsedPages.get("/why");
    assert.ok(
      whyDoc.links.some((l) => l.href === "/examples/basics-hello" || l.href.startsWith("/examples/basics-hello#")),
      "/why missing link to /examples/basics-hello",
    );
    assert.ok(
      whyDoc.links.some((l) => l.href === "/tour" || l.href.startsWith("/tour/")),
      "/why missing link to /tour",
    );
    assert.ok(
      !whyDoc.links.some((l) => l.href.startsWith("/examples/hello-world")),
      "/why must not link to /examples/hello-world",
    );
    return { ok: true };
  });

  // C01: Full internal BFS crawl graph from / with JS disabled
  let crawlStats = null;
  await check("C01", "Full internal crawl graph from / (JS disabled)", () => {
    const queue = [{ path: "/", depth: 0 }];
    const visited = new Map([["/", 0]]);
    const brokenLinks = [];
    const redirectLinks = [];
    const brokenFragments = [];
    const versionedLinks = new Set();
    const externalUrls = new Set();

    // First verify all links on every canonical page (even before reachability)
    for (const page of ROUTE_PAGES) {
      const doc = parsedPages.get(page.path);
      for (const link of doc.links) {
        const href = link.href.trim();
        if (!href || href.startsWith("mailto:") || href.startsWith("tel:") || href.startsWith("javascript:") || href.startsWith("data:")) {
          continue;
        }
        if (href.startsWith("//")) {
          brokenLinks.push(`${page.path} -> ${href} (protocol-relative)`);
          continue;
        }
        if (href.startsWith("http://") || href.startsWith("https://")) {
          let u;
          try {
            u = new URL(href);
          } catch {
            brokenLinks.push(`${page.path} -> ${href} (invalid URL)`);
            continue;
          }
          if (u.origin !== SITE_ORIGIN) {
            externalUrls.add(u.origin);
            continue;
          }
          // Treat same-origin absolute URL as internal link
          const internalPath = u.pathname;
          const frag = u.hash ? decodeURIComponent(u.hash.slice(1)) : "";
          if (Object.hasOwn(ROUTE_REDIRECTS, internalPath)) {
            redirectLinks.push(`${page.path} -> ${href}`);
          } else if (Object.hasOwn(PUBLIC_STATIC_FILES, internalPath)) {
            // valid static file
          } else if (!Object.hasOwn(ROUTE_BY_PATH, internalPath)) {
            brokenLinks.push(`${page.path} -> ${href}`);
          } else if (frag && !parsedPages.get(internalPath).idSet.has(frag)) {
            brokenFragments.push(`${page.path} -> ${internalPath}#${frag}`);
          }
          continue;
        }

        if (href.startsWith("#")) {
          let frag;
          try {
            frag = decodeURIComponent(href.slice(1));
          } catch {
            brokenFragments.push(`${page.path} -> ${href} (bad encoding)`);
            continue;
          }
          if (frag && !doc.idSet.has(frag)) {
            brokenFragments.push(`${page.path} -> ${page.path}#${frag}`);
          }
          continue;
        }

        if (href.startsWith("/")) {
          let u;
          try {
            u = new URL(href, SITE_ORIGIN);
          } catch {
            brokenLinks.push(`${page.path} -> ${href} (invalid URL)`);
            continue;
          }
          const targetPath = u.pathname;
          let frag = "";
          if (u.hash) {
            try {
              frag = decodeURIComponent(u.hash.slice(1));
            } catch {
              brokenFragments.push(`${page.path} -> ${href} (bad encoding)`);
              continue;
            }
          }
          if (Object.hasOwn(ROUTE_REDIRECTS, targetPath)) {
            redirectLinks.push(`${page.path} -> ${href}`);
            continue;
          }
          if (Object.hasOwn(PUBLIC_STATIC_FILES, targetPath)) {
            continue;
          }
          if (targetPath.startsWith("/v/")) {
            const dec = resolveSiteRoute(targetPath);
            if (dec.status === 200) {
              versionedLinks.add(targetPath);
            } else {
              brokenLinks.push(`${page.path} -> ${href} (versioned ${dec.status})`);
            }
            continue;
          }
          if (!Object.hasOwn(ROUTE_BY_PATH, targetPath)) {
            brokenLinks.push(`${page.path} -> ${href}`);
            continue;
          }
          if (frag && !parsedPages.get(targetPath).idSet.has(frag)) {
            brokenFragments.push(`${page.path} -> ${targetPath}#${frag}`);
          }
        }
      }
    }

    // BFS from / across canonical routes
    while (queue.length > 0) {
      const { path: cur, depth } = queue.shift();
      const doc = parsedPages.get(cur);
      if (!doc) continue;
      for (const link of doc.links) {
        const href = link.href.trim();
        let targetPath = null;
        if (href.startsWith("/") && !href.startsWith("//")) {
          try {
            targetPath = new URL(href, SITE_ORIGIN).pathname;
          } catch {
            continue;
          }
        } else if (href.startsWith(SITE_ORIGIN)) {
          try {
            targetPath = new URL(href).pathname;
          } catch {
            continue;
          }
        }
        if (targetPath && Object.hasOwn(ROUTE_BY_PATH, targetPath) && !visited.has(targetPath)) {
          visited.set(targetPath, depth + 1);
          queue.push({ path: targetPath, depth: depth + 1 });
        }
      }
    }

    const orphans = ROUTE_PAGES.filter((p) => p.index && !visited.has(p.path)).map((p) => p.path);
    let maxDepth = 0;
    const byFamily = {};
    for (const p of ROUTE_PAGES) {
      const fam = p.path === "/" ? "/" : `/${p.path.split("/")[1]}`;
      if (!byFamily[fam]) {
        byFamily[fam] = { total: 0, reachable: 0, maxDepth: 0 };
      }
      byFamily[fam].total++;
      if (visited.has(p.path)) {
        const d = visited.get(p.path);
        byFamily[fam].reachable++;
        if (d > byFamily[fam].maxDepth) byFamily[fam].maxDepth = d;
        if (d > maxDepth) maxDepth = d;
      }
    }

    crawlStats = {
      reachableCount: visited.size,
      totalCanonical: ROUTE_PAGES.length,
      orphanCount: orphans.length,
      maxDepth,
      brokenLinkCount: brokenLinks.length,
      redirectLinkCount: redirectLinks.length,
      brokenFragmentCount: brokenFragments.length,
      versionedLinkCount: versionedLinks.size,
      externalOriginCount: externalUrls.size,
      byFamily,
    };

    assert.equal(brokenLinks.length, 0, `Broken internal links (${brokenLinks.length}): ${brokenLinks.slice(0, 10).join(", ")}`);
    assert.equal(redirectLinks.length, 0, `Internal redirect links (${redirectLinks.length}): ${redirectLinks.slice(0, 10).join(", ")}`);
    assert.equal(orphans.length, 0, `Orphan indexable pages (${orphans.length}): ${orphans.slice(0, 10).join(", ")}`);
    assert.equal(brokenFragments.length, 0, `Broken internal fragments (${brokenFragments.length}): ${brokenFragments.slice(0, 10).join(", ")}`);
    return crawlStats;
  });

  // C02: Sitemap & robots.txt
  await check("C02", "Sitemap & robots.txt contract", () => {
    const expectedUrls = ROUTE_PAGES.filter((p) => p.index).map((p) => `${SITE_ORIGIN}${p.path}`);
    const expectedSet = new Set(expectedUrls);

    for (const filePath of [path.join(publicDir, "sitemap.xml"), path.join(distDir, "sitemap.xml")]) {
      assert.ok(fs.existsSync(filePath), `Missing sitemap: ${filePath}`);
      const xml = fs.readFileSync(filePath, "utf8");
      const parsed = parseSitemapXml(xml);
      assert.equal(parsed.errors.length, 0, `XML errors in ${filePath}: ${parsed.errors.join("; ")}`);
      assert.equal(parsed.unexpectedTags.length, 0, `Disallowed tags in ${filePath}: ${parsed.unexpectedTags.join(", ")}`);
      const seen = new Set();
      for (const loc of parsed.locs) {
        assert.ok(!seen.has(loc), `Duplicate <loc> in ${filePath}: ${loc}`);
        seen.add(loc);
        assert.ok(expectedSet.has(loc), `Unexpected <loc> in ${filePath}: ${loc}`);
      }
      for (const exp of expectedUrls) {
        assert.ok(seen.has(exp), `Missing <loc> in ${filePath}: ${exp}`);
      }
    }

    const robotsTxt = fs.readFileSync(path.join(publicDir, "robots.txt"), "utf8");
    assert.match(robotsTxt, /User-agent:\s*\*/i, "robots.txt missing User-agent: *");
    assert.match(robotsTxt, /Allow:\s*\//i, "robots.txt missing Allow: /");
    assert.ok(
      robotsTxt.includes(`Sitemap: ${SITE_ORIGIN}/sitemap.xml`),
      "robots.txt missing canonical Sitemap directive",
    );
    return { sitemapUrls: expectedUrls.length };
  });

  // C03: Generated code & diagnostic explanation parity against compiler source
  let compilerCheckStatus = "delegated-to-compiler-job";
  await check("C03", "E0202 diagnostic explanation & fragment parity", () => {
    const diagIncPath = path.resolve(siteRoot, "..", "src", "diagnostic_index.inc");
    assert.ok(fs.existsSync(diagIncPath), `Missing compiler diagnostic index: ${diagIncPath}`);
    const diagInc = fs.readFileSync(diagIncPath, "utf8");
    const match = diagInc.match(/DIAGNOSTIC\(E0202,\s*"((?:\\.|[^"\\])*)"/);
    assert.ok(match, "Could not find DIAGNOSTIC(E0202, ...) in src/diagnostic_index.inc");
    const rawExplanation = match[1].replace(/\\"/g, '"').replace(/\\\\/g, "\\");
    const plainExplanation = rawExplanation
      .replace(/`([^`]*)`/g, "$1")
      .replace(/\s+/g, " ")
      .trim();

    const e0202Doc = parsedPages.get("/errors/E0202");
    assert.ok(e0202Doc, "Missing parsed /errors/E0202 document");
    const mainNorm = e0202Doc.mainText.replace(/\s+/g, " ").trim();

    const countOccurrences = (haystack, needle) => {
      let count = 0;
      let idx = 0;
      while ((idx = haystack.indexOf(needle, idx)) !== -1) {
        count++;
        idx += needle.length;
      }
      return count;
    };

    const explanationCount = countOccurrences(mainNorm, plainExplanation);
    assert.equal(
      explanationCount,
      1,
      `/errors/E0202 must contain exact E0202 explanation from diagnostic_index.inc once, got ${explanationCount}`,
    );

    const failingFrag = "let r = &x; x = 2; discard r;";
    const fixedFrag = "let r = &x; discard r; x = 2;";
    assert.ok(
      countOccurrences(mainNorm, failingFrag) >= 2,
      `/errors/E0202 must include failing fragment in explanation and fragment card: ${failingFrag}`,
    );
    assert.ok(
      countOccurrences(mainNorm, fixedFrag) >= 2,
      `/errors/E0202 must include fixed fragment in explanation and fragment card: ${fixedFrag}`,
    );
    assert.ok(mainNorm.includes("Rejected fragment"), "/errors/E0202 missing 'Rejected fragment' section");
    assert.ok(mainNorm.includes("Corrected fragment"), "/errors/E0202 missing 'Corrected fragment' section");

    const probe = spawnSync("agni", ["--version"], { stdio: "ignore", shell: false });
    compilerCheckStatus = "delegated-to-compiler-job";

    return {
      source: "src/diagnostic_index.inc",
      explanationMatched: explanationCount,
      failingFragmentOccurrences: countOccurrences(mainNorm, failingFrag),
      fixedFragmentOccurrences: countOccurrences(mainNorm, fixedFrag),
      agniBinaryAvailable: probe.status === 0,
      compilerCheck: compilerCheckStatus,
    };
  });

  // W01/W02/W03: Worker delivery, headers, static passthrough, preview noindex
  await check("W01/W02/W03", "Worker delivery, static passthrough, missing artifact & preview noindex", async () => {
    // W01: Representative fixtures across every family
    const fixtures = [
      "/",
      "/install",
      "/why",
      "/learn",
      "/support",
      "/play",
      "/docs",
      "/docs/01-tour",
      "/docs/06-borrowing",
      "/tour",
      "/tour/01-getting-started",
      "/std",
      "/std/collection",
      `/std/${nestedStdMod.slug}`,
      "/errors",
      "/errors/E0202",
      "/examples",
      "/examples/basics-hello",
      "/ecosystem",
      "/ecosystem/weft",
      "/releases",
      `/releases/${latestRelease}`,
    ];
    for (const p of fixtures) {
      const url = `${SITE_ORIGIN}${p}`;
      const r1 = await handleSiteRequest(new Request(url, { method: "GET" }), env);
      const r2 = await handleSiteRequest(
        new Request(url, { method: "GET", headers: { "Sec-Fetch-Mode": "navigate" } }),
        env,
      );
      const rh = await handleSiteRequest(new Request(url, { method: "HEAD" }), env);

      assert.equal(r1.status, 200, `GET ${p} status ${r1.status}`);
      assert.equal(r2.status, 200, `GET(nav) ${p} status ${r2.status}`);
      assert.equal(rh.status, 200, `HEAD ${p} status ${rh.status}`);

      const ct = r1.headers.get("content-type");
      assert.equal(ct, "text/html; charset=utf-8", `Bad content-type on ${p}: ${ct}`);
      assert.equal(r2.headers.get("content-type"), ct, `content-type mismatch GET vs nav on ${p}`);
      assert.equal(rh.headers.get("content-type"), ct, `content-type mismatch GET vs HEAD on ${p}`);
      assert.equal(rh.body, null, `HEAD ${p} must have null body`);

      const b1 = Buffer.from(await r1.arrayBuffer());
      const b2 = Buffer.from(await r2.arrayBuffer());
      assert.ok(b1.equals(b2), `GET vs GET(nav) bytes differ for ${p}`);
    }

    // W02: Static passthrough
    const staticChecks = [
      ["/install.sh", "text/plain"],
      ["/install.ps1", "text/plain"],
      ["/og-card.png", "image/png"],
      ["/agni-flame.svg", "image/svg+xml"],
      ["/theme-init.js", "text/javascript"],
      ["/robots.txt", "text/plain"],
      ["/sitemap.xml", "application/xml"],
    ];
    for (const [sp, expectedMimePrefix] of staticChecks) {
      const res = await handleSiteRequest(new Request(`${SITE_ORIGIN}${sp}`), env);
      assert.equal(res.status, 200, `Static ${sp} expected 200, got ${res.status}`);
      const ct = res.headers.get("content-type") ?? "";
      assert.ok(ct.startsWith(expectedMimePrefix), `Static ${sp} bad MIME: ${ct}`);
      const actual = Buffer.from(await res.arrayBuffer());
      const expected = fs.readFileSync(path.join(distDir, sp.slice(1)));
      assert.ok(actual.equals(expected), `Static ${sp} bytes mismatch disk artifact`);
    }

    for (const missingStatic of ["/missing.js", "/assets/missing.css"]) {
      const g = await handleSiteRequest(new Request(`${SITE_ORIGIN}${missingStatic}`), env);
      assert.equal(g.status, 404, `Missing static ${missingStatic} expected 404`);
      assert.ok((g.headers.get("content-type") ?? "").startsWith("text/plain"), `Missing static ${missingStatic} must be text/plain`);
      const h = await handleSiteRequest(new Request(`${SITE_ORIGIN}${missingStatic}`, { method: "HEAD" }), env);
      assert.equal(h.status, 404, `HEAD missing static ${missingStatic} expected 404`);
      assert.equal(h.body, null, `HEAD missing static ${missingStatic} must have null body`);
    }

    // Internal /__pages path must return 404
    const internalRes = await handleSiteRequest(new Request(`${SITE_ORIGIN}/__pages/home.html`), env);
    assert.equal(internalRes.status, 404, "/__pages/home.html must return 404");

    // Missing known artifact returns 503 with cache-control: no-store
    const brokenEnv = createDiskAssetsEnv((pathname) =>
      pathname === "/__pages/home.html" ? new Response("Not Found", { status: 404 }) : null,
    );
    const res503 = await handleSiteRequest(new Request(`${SITE_ORIGIN}/`), brokenEnv);
    assert.equal(res503.status, 503, `Missing artifact expected 503, got ${res503.status}`);
    assert.equal(res503.headers.get("cache-control"), "no-store", "503 must emit cache-control: no-store");

    // W03: Preview noindex vs production allowed
    const previewRes = await handleSiteRequest(new Request("https://agni-site.example.workers.dev/why"), env);
    assert.equal(previewRes.status, 200, "Preview /why expected 200");
    assert.ok(
      (previewRes.headers.get("x-robots-tag") ?? "").toLowerCase().includes("noindex"),
      "Preview host must emit X-Robots-Tag: noindex",
    );
    const prodRes = await handleSiteRequest(new Request(`${SITE_ORIGIN}/why`), env);
    assert.equal(prodRes.status, 200, "Prod /why expected 200");
    assert.ok(
      !(prodRes.headers.get("x-robots-tag") ?? "").toLowerCase().includes("noindex"),
      "Production host must NOT emit X-Robots-Tag: noindex",
    );

    return {
      fixturesChecked: fixtures.length,
      staticChecked: staticChecks.length,
    };
  });

  // Compute byte stats & write report
  const bytesArr = [...pageBytes.values()];
  const totalBytes = bytesArr.reduce((a, b) => a + b, 0);
  const maxEntry = [...pageBytes.entries()].sort((a, b) => b[1] - a[1])[0];

  const report = {
    generatedAt: new Date().toISOString(),
    elapsedMs: Date.now() - startedAt,
    canonicalPageCount: ROUTE_PAGES.length,
    indexablePageCount: ROUTE_PAGES.filter((p) => p.index).length,
    redirectCount: Object.keys(ROUTE_REDIRECTS).length,
    knownReleaseVersions: Object.keys(KNOWN_RELEASE_VERSIONS),
    byteStats: {
      totalBytes,
      avgBytes: bytesArr.length ? Math.round(totalBytes / bytesArr.length) : 0,
      maxPath: maxEntry ? maxEntry[0] : null,
      maxBytes: maxEntry ? maxEntry[1] : 0,
    },
    crawl: crawlStats,
    compilerCheck: compilerCheckStatus,
    checks: checkResults,
    passed: failures.length === 0,
    failureCount: failures.length,
  };

  fs.mkdirSync(reportDir, { recursive: true });
  fs.writeFileSync(path.join(reportDir, "seo-report.json"), JSON.stringify(report, null, 2), "utf8");

  if (failures.length > 0) {
    console.error(`SEO CHECK FAILED (${failures.length}):`);
    for (const f of failures) console.error(`  - ${f}`);
    process.exit(1);
  }

  console.log(
    `SEO: OK | pages=${report.canonicalPageCount} | maxDepth=${crawlStats?.maxDepth ?? "?"} | orphans=${crawlStats?.orphanCount ?? "?"} | broken=${crawlStats?.brokenLinkCount ?? "?"} | fragments=${crawlStats?.brokenFragmentCount ?? "?"} | ${report.elapsedMs}ms`,
  );
}

run().catch((err) => {
  console.error(err);
  process.exit(1);
});
