import fs from "node:fs";
import path from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";

import { ROUTE_PAGES } from "../src/generated/route-inventory.ts";
import { CURRENT_RELEASE_VERSION } from "../src/data/releases.ts";
import { buildPageHead, renderHeadHtml } from "../src/lib/seo.ts";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const siteRoot = path.resolve(__dirname, "..");
const distDir = path.join(siteRoot, "dist");
const pagesDir = path.join(distDir, "__pages");
const reportDir = path.join(siteRoot, "build-reports");
const ssrEntryPath = path.join(siteRoot, ".ssr-build", "entry-server.js");
const templatePath = path.join(distDir, "index.html");

const HEAD_START = "<!--AGNI_HEAD_START-->";
const HEAD_END = "<!--AGNI_HEAD_END-->";
const ROOT_PLACEHOLDER = '<div id="root"></div>';

function splitTemplate(template) {
  const startIdx = template.indexOf(HEAD_START);
  const endIdx = template.indexOf(HEAD_END);
  if (startIdx === -1 || endIdx === -1 || endIdx < startIdx) {
    throw new Error("dist/index.html is missing AGNI_HEAD_START / AGNI_HEAD_END markers.");
  }
  const rootIdx = template.indexOf(ROOT_PLACEHOLDER);
  if (rootIdx === -1) {
    throw new Error(`dist/index.html is missing ${ROOT_PLACEHOLDER}.`);
  }
  const bodyCloseIdx = template.lastIndexOf("</body>");
  if (bodyCloseIdx === -1) {
    throw new Error("dist/index.html is missing </body>.");
  }
  return {
    beforeHead: template.slice(0, startIdx),
    afterHeadBeforeRoot: template.slice(endIdx + HEAD_END.length, rootIdx),
    afterRootBeforeBodyClose: template.slice(rootIdx + ROOT_PLACEHOLDER.length, bodyCloseIdx),
    afterBodyClose: template.slice(bodyCloseIdx),
  };
}

function escapeAttr(value) {
  return String(value)
    .replace(/&/g, "&amp;")
    .replace(/"/g, "&quot;")
    .replace(/</g, "&lt;")
    .replace(/>/g, "&gt;");
}

function assembleHtml(parts, headHtml, appHtml, initialData, ssrPath) {
  const dataScript = initialData
    ? `\n    <script id="__AGNI_INITIAL_DATA__" type="application/json">${JSON.stringify(initialData).replace(/</g, "\\u003c")}</script>`
    : "";
  const rootOpen = ssrPath
    ? `<div id="root" data-agni-ssr="1" data-agni-ssr-path="${escapeAttr(ssrPath)}">`
    : '<div id="root">';
  return (
    parts.beforeHead +
    headHtml +
    parts.afterHeadBeforeRoot +
    `${rootOpen}${appHtml}</div>` +
    parts.afterRootBeforeBodyClose +
    dataScript +
    parts.afterBodyClose
  );
}

function requiresPreload(routePath) {
  return (
    routePath.startsWith("/docs/") ||
    routePath.startsWith("/tour/") ||
    routePath.startsWith("/std/")
  );
}

function mainContentSlice(html) {
  const m = /<main[\s\S]*?<\/main>/i.exec(html);
  return m ? m[0] : html;
}

async function main() {
  const startedAt = Date.now();
  if (!fs.existsSync(templatePath)) {
    throw new Error(`Missing built template: ${templatePath}`);
  }
  if (!fs.existsSync(ssrEntryPath)) {
    throw new Error(`Missing SSR bundle: ${ssrEntryPath}`);
  }

  const template = fs.readFileSync(templatePath, "utf8");
  const parts = splitTemplate(template);

  // Clean output directory completely so no stale HTML survives.
  fs.rmSync(pagesDir, { recursive: true, force: true });
  fs.mkdirSync(pagesDir, { recursive: true });
  fs.mkdirSync(reportDir, { recursive: true });

  const ssr = await import(pathToFileURL(ssrEntryPath).href);
  const { renderRoute, loadRouteDataForPrerender } = ssr;
  if (typeof renderRoute !== "function" || typeof loadRouteDataForPrerender !== "function") {
    throw new Error("SSR bundle must export renderRoute and loadRouteDataForPrerender.");
  }

  const fileStats = [];
  let totalBytes = 0;

  function writePage(fileKey, html) {
    const outPath = path.join(pagesDir, `${fileKey}.html`);
    fs.mkdirSync(path.dirname(outPath), { recursive: true });
    fs.writeFileSync(outPath, html, "utf8");
    const bytes = Buffer.byteLength(html, "utf8");
    totalBytes += bytes;
    fileStats.push({ fileKey, bytes });
  }

  for (const page of ROUTE_PAGES) {
    const initialData = await loadRouteDataForPrerender(page.path);
    if (requiresPreload(page.path) && !initialData) {
      throw new Error(`Failed to preload initial data for canonical route: ${page.path}`);
    }

    const appHtml = renderRoute(page.path, initialData);
    if (!appHtml || !appHtml.trim()) {
      throw new Error(`Empty SSR output for ${page.path}`);
    }
    if (!/<h1[\s>]/i.test(appHtml)) {
      throw new Error(`Missing <h1> in SSR output for ${page.path}`);
    }
    const mainHtml = mainContentSlice(appHtml);
    if (mainHtml.includes("animate-pulse")) {
      throw new Error(`Unresolved loading skeleton (animate-pulse) in <main> for ${page.path}`);
    }

    const head = buildPageHead({ status: 200, page });
    const html = assembleHtml(parts, renderHeadHtml(head), appHtml, initialData, page.path);
    writePage(page.fileKey, html);
  }

  // Render 404 fallback page (no data-agni-ssr so client uses createRoot at arbitrary miss URLs).
  {
    const appHtml = renderRoute("/__not_found__", null);
    if (!appHtml || !appHtml.trim()) {
      throw new Error("Empty SSR output for 404 page");
    }
    const head = buildPageHead({ status: 404, pathname: "/__not_found__" });
    const html = assembleHtml(parts, renderHeadHtml(head), appHtml, null, null);
    writePage("404", html);
  }

  // Render generic versioned wayfinding shell (no data-agni-ssr to avoid mismatch across /v/* paths).
  {
    const versionPath = `/v/${CURRENT_RELEASE_VERSION}`;
    const appHtml = renderRoute(versionPath, null);
    if (!appHtml || !appHtml.trim()) {
      throw new Error("Empty SSR output for versioned page");
    }
    const head = buildPageHead({
      status: 200,
      versioned: { pathname: versionPath, version: CURRENT_RELEASE_VERSION, subPath: "/" },
    });
    const html = assembleHtml(parts, renderHeadHtml(head), appHtml, null, null);
    writePage("versioned", html);
  }

  const elapsedMs = Date.now() - startedAt;
  const largestFiles = [...fileStats].sort((a, b) => b.bytes - a.bytes).slice(0, 10);

  const report = {
    elapsedMs,
    canonicalPageCount: ROUTE_PAGES.length,
    totalFileCount: fileStats.length,
    totalBytes,
    largestFiles,
  };
  fs.writeFileSync(
    path.join(reportDir, "prerender-report.json"),
    JSON.stringify(report, null, 2),
    "utf8",
  );

  console.log(
    `Prerendered ${fileStats.length} pages (${ROUTE_PAGES.length} canonical + 404 + versioned), ${(totalBytes / 1024 / 1024).toFixed(2)} MiB in ${elapsedMs} ms`,
  );
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
