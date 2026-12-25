import { env, SELF } from "cloudflare:test";
import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import {
  collectAllSitemapPackages,
  formatValidLastmod,
  handleRequest,
  SITEMAP_PAGE_SIZE,
} from "../src/index.js";
import { HTML_SEO_CACHE_QUERY } from "../src/index_gen.js";
import { createDb } from "../src/schema.js";
import {
  isIndexablePackageTab as isWorkerIndexablePackageTab,
  isPackageTab as isWorkerPackageTab,
  PACKAGE_TABS as WORKER_PACKAGE_TABS,
} from "../src/tabs.js";
import type { Env } from "../src/types.js";
import {
  isIndexablePackageTab as isWebIndexablePackageTab,
  isPackageTab as isWebPackageTab,
  PACKAGE_TABS as WEB_PACKAGE_TABS,
} from "../web/src/lib/tabs.js";
import {
  buildPackageTarGz,
  mockGitHubOAuth,
  seedUserAndToken,
  setupCleanDbAndStorage,
} from "./helpers.js";

function fetchSsrFallback(url: string): Promise<Response> | Response {
  const noAssetsEnv: Env = { ...env, ASSETS: undefined };
  return handleRequest(new Request(url), noAssetsEnv);
}

describe("registry web UI and static assets", () => {
  beforeEach(async () => {
    await setupCleanDbAndStorage();
  });

  afterEach(() => {
    vi.restoreAllMocks();
  });

  it("serves compact inline SVG fallback when R2 logo asset is absent, and R2 PNG when present", async () => {
    for (const path of ["/logo.png", "/favicon.ico"]) {
      const fallback = await SELF.fetch(`https://pkg.agnilang.org${path}`);
      expect(fallback.status).toBe(200);
      expect(fallback.headers.get("content-type")).toBe("image/svg+xml; charset=utf-8");
      expect(fallback.headers.get("content-security-policy")).toBe("sandbox");
      expect(fallback.headers.get("cache-control")).toBe("public, max-age=86400");
      const svg = await fallback.text();
      expect(svg).toContain("<svg");
      expect(svg).toContain('<linearGradient id="agni-fire"');
      expect(svg).toContain('fill="url(#agni-fire)"');
      expect(svg.match(/<path d=/g)).toHaveLength(2);
    }

    const pngSample = new Uint8Array([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 1, 2, 3, 4]);
    await env.STATIC_BUCKET.put("assets/agni-logo.png", pngSample, {
      httpMetadata: { contentType: "text/html" },
    });
    const defaultCache = (caches as unknown as { default?: Cache }).default;
    await defaultCache?.delete(new Request("https://pkg.agnilang.org/logo.png"));
    await defaultCache?.delete(new Request("https://pkg.agnilang.org/favicon.ico"));

    for (const path of ["/logo.png", "/favicon.ico"]) {
      const resp = await SELF.fetch(`https://pkg.agnilang.org${path}`);
      expect(resp.status).toBe(200);
      expect(resp.headers.get("content-type")).toBe("image/png");
      expect(resp.headers.get("cache-control")).toBe("public, max-age=86400");
      const bytes = new Uint8Array(await resp.arrayBuffer());
      expect(Array.from(bytes)).toEqual(Array.from(pngSample));
    }

    const appJs = await fetchSsrFallback("https://pkg.agnilang.org/app.js");
    expect(appJs.status).toBe(200);
    expect(appJs.headers.get("content-type")).toContain("application/javascript");
  });

  it("renders SSR fallback landing page, package detail with yanked badge + SHA-256, and 404 on unknown package", async () => {
    const alice = await seedUserAndToken(3001, "alice", ["publish", "yank"]);

    const gz1 = await buildPackageTarGz([
      {
        name: "agni.toml",
        content:
          '[package]\nname = "knot"\nversion = "0.1.0"\ndescription = "Fast auth crate"\nlicense = "MIT"\n',
      },
      { name: "src/lib.agni", content: "module lib;\n" },
    ]);
    const r1 = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/knot/0.1.0", {
      method: "PUT",
      headers: { authorization: `Bearer ${alice.token}` },
      body: gz1,
    });
    expect(r1.status).toBe(201);
    const { archive_sha256: sha1 } = (await r1.json()) as { archive_sha256: string };

    const gz2 = await buildPackageTarGz([
      {
        name: "agni.toml",
        content:
          '[package]\nname = "knot"\nversion = "0.2.0"\ndescription = "Fast auth crate"\nlicense = "MIT"\n',
      },
      { name: "src/lib.agni", content: "module lib;\n" },
    ]);
    const r2 = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/knot/0.2.0", {
      method: "PUT",
      headers: { authorization: `Bearer ${alice.token}` },
      body: gz2,
    });
    expect(r2.status).toBe(201);

    const yankResp = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/knot/0.1.0/yank", {
      method: "POST",
      headers: { authorization: `Bearer ${alice.token}`, "content-type": "application/json" },
      body: JSON.stringify({ reason: "superseded by 0.2.0" }),
    });
    expect(yankResp.status).toBe(200);

    const home = await fetchSsrFallback("https://pkg.agnilang.org/");
    expect(home.status).toBe(200);
    expect(home.headers.get("content-type")).toContain("text/html");
    expect(home.headers.get("content-security-policy")).toContain(
      "default-src 'self'; img-src 'self' data:; style-src 'unsafe-inline'",
    );
    const homeHtml = await home.text();
    expect(homeHtml).toContain("/logo.png");
    expect(homeHtml).toContain('id="pkg-search"');
    expect(homeHtml).toContain("agni add knot");

    const detail = await fetchSsrFallback("https://pkg.agnilang.org/packages/knot");
    expect(detail.status).toBe(200);
    expect(detail.headers.get("content-security-policy")).toContain(
      "default-src 'self'; img-src 'self' data:; style-src 'unsafe-inline'",
    );
    const detailHtml = await detail.text();
    expect(detailHtml).toContain("agni add knot");
    expect(detailHtml).toContain(sha1);
    expect(detailHtml).toContain("YANKED");
    expect(detailHtml).toContain("superseded by 0.2.0");
    expect(detailHtml).toContain("0.2.0");

    const notFound = await fetchSsrFallback("https://pkg.agnilang.org/packages/missing_pkg");
    expect(notFound.status).toBe(404);
    expect(await notFound.text()).toContain("Package not found");
  });

  it("strictly escapes HTML/XSS payloads in package descriptions, yank reasons, URLs, and queries", async () => {
    const alice = await seedUserAndToken(3002, "alice", ["publish", "yank"]);
    const xssPayload = `<script>alert('xss')</script><img src=x onerror="alert(1)"> & more`;
    const toml = `[package]
name = "xss_test"
version = "0.1.0"
description = ${JSON.stringify(xssPayload)}
repository = "https://example.com/xss_test"
license = "MIT<script>"
`;
    const gz = await buildPackageTarGz([
      { name: "agni.toml", content: toml },
      { name: "src/lib.agni", content: "module lib;\n" },
    ]);
    const pub = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/xss_test/0.1.0", {
      method: "PUT",
      headers: { authorization: `Bearer ${alice.token}` },
      body: gz,
    });
    expect(pub.status).toBe(201);

    const home = await fetchSsrFallback("https://pkg.agnilang.org/?q=%3Cscript%3Ebad()%3C/script%3E");
    const homeHtml = await home.text();
    expect(homeHtml).not.toContain("<script>bad()");
    expect(homeHtml).toContain("&lt;script&gt;bad()&lt;/script&gt;");

    const allHome = await fetchSsrFallback("https://pkg.agnilang.org/");
    const allHomeHtml = await allHome.text();
    expect(allHomeHtml).not.toContain("<script>alert");
    expect(allHomeHtml).not.toContain("onerror=\"alert");
    expect(allHomeHtml).toContain("&lt;script&gt;alert(&#39;xss&#39;)&lt;/script&gt;");
    expect(allHomeHtml).toContain("&quot;alert(1)&quot;");
    expect(allHomeHtml).toContain("&amp; more");

    const detail = await fetchSsrFallback("https://pkg.agnilang.org/packages/xss_test");
    const detailHtml = await detail.text();
    expect(detailHtml).not.toContain("<script>alert");
    expect(detailHtml).not.toContain("javascript:alert(1)");
    expect(detailHtml).toContain("&lt;script&gt;alert(&#39;xss&#39;)&lt;/script&gt;");
  });

  it("delegates SPA routes via ASSETS with strict CSP while keeping unknown /api routes JSON 404", async () => {
    const homeResp = await SELF.fetch("https://pkg.agnilang.org/");
    expect(homeResp.status).toBe(200);
    expect(homeResp.headers.get("content-type")).toContain("text/html");
    expect(homeResp.headers.get("x-frame-options")).toBe("DENY");
    expect(homeResp.headers.get("x-content-type-options")).toBe("nosniff");
    expect(homeResp.headers.get("content-security-policy")).toContain("script-src 'self'");
    const homeHtml = await homeResp.text();
    expect(homeHtml).toContain('<div id="root">');

    const dashResp = await SELF.fetch("https://pkg.agnilang.org/dashboard");
    expect(dashResp.status).toBe(200);
    expect(await dashResp.text()).toContain('<div id="root">');

    const apiMissing = await SELF.fetch("https://pkg.agnilang.org/api/v1/does-not-exist");
    expect(apiMissing.status).toBe(404);
    expect(apiMissing.headers.get("content-type")).toContain("application/json");
    expect(await apiMissing.json()).toMatchObject({ error: "not_found" });
  });

  it("supports /api/v1/me, /api/v1/me/packages, session yank/owners with CSRF, return_to, and logout", async () => {
    const alice = await seedUserAndToken(3003, "alice", ["publish"]);
    await seedUserAndToken(3004, "bob", ["publish"]);

    const gz = await buildPackageTarGz([
      {
        name: "agni.toml",
        content: '[package]\nname = "knot"\nversion = "0.1.0"\ndescription = "SPA package"\nlicense = "MIT"\n',
      },
      { name: "src/lib.agni", content: "module lib;\n" },
    ]);
    const pub = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/knot/0.1.0", {
      method: "PUT",
      headers: { authorization: `Bearer ${alice.token}` },
      body: gz,
    });
    expect(pub.status).toBe(201);

    // Search API reports total, registry stats, and latest_version.
    const searchResp = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages?sort=recent");
    expect(searchResp.status).toBe(200);
    const searchJson = (await searchResp.json()) as {
      total: number;
      packages_total: number;
      versions_total: number;
      packages: Array<{ name: string; latest_version?: string }>;
    };
    expect(searchJson.total).toBe(1);
    expect(searchJson.packages_total).toBe(1);
    expect(searchJson.versions_total).toBe(1);
    expect(searchJson.packages[0]?.latest_version).toBe("0.1.0");

    // Unauthenticated /api/v1/me -> 401.
    const unauthMe = await SELF.fetch("https://pkg.agnilang.org/api/v1/me");
    expect(unauthMe.status).toBe(401);

    // Unsafe external redirect in return_to must NOT set redirect cookie.
    const evilStart = await SELF.fetch("https://pkg.agnilang.org/auth/github/start?return_to=//evil.example", {
      redirect: "manual",
    });
    expect(evilStart.headers.getSetCookie().some((c) => c.startsWith("agni_oauth_next="))).toBe(false);

    // Valid relative return_to redirects back to /dashboard after callback.
    const startResp = await SELF.fetch("https://pkg.agnilang.org/auth/github/start?return_to=%2Fdashboard", {
      redirect: "manual",
    });
    const state = new URL(startResp.headers.get("location")!).searchParams.get("state")!;
    const returnCookie = startResp.headers
      .getSetCookie()
      .find((c) => c.startsWith("agni_oauth_next="))!
      .split(";")[0]!;

    mockGitHubOAuth(3003, "alice");
    const cbResp = await SELF.fetch(
      `https://pkg.agnilang.org/auth/github/callback?code=gh_spa_1&state=${encodeURIComponent(state)}`,
      { redirect: "manual", headers: { cookie: returnCookie } },
    );
    expect(cbResp.status).toBe(302);
    expect(cbResp.headers.get("location")).toBe("https://pkg.agnilang.org/dashboard");

    const cookies = cbResp.headers.getSetCookie();
    const sessionPair = cookies.find((c) => c.startsWith("agni_session="))!.split(";")[0]!;
    const csrfPair = cookies.find((c) => c.startsWith("agni_csrf="))!.split(";")[0]!;
    const csrfVal = csrfPair.slice("agni_csrf=".length);
    const cookieHdr = `${sessionPair}; ${csrfPair}`;

    // /api/v1/me & /api/v1/me/packages work with session cookie.
    const meResp = await SELF.fetch("https://pkg.agnilang.org/api/v1/me", {
      headers: { cookie: cookieHdr },
    });
    expect(meResp.status).toBe(200);
    expect(await meResp.json()).toMatchObject({ github_login: "alice", csrf_token: csrfVal });

    const myPkgs = await SELF.fetch("https://pkg.agnilang.org/api/v1/me/packages", {
      headers: { cookie: cookieHdr },
    });
    expect(myPkgs.status).toBe(200);
    const myPkgsJson = (await myPkgs.json()) as { packages: Array<{ name: string; latest_version?: string }> };
    expect(myPkgsJson.packages).toHaveLength(1);
    expect(myPkgsJson.packages[0]?.name).toBe("knot");
    expect(myPkgsJson.packages[0]?.latest_version).toBe("0.1.0");

    // Session yank requires X-CSRF-Token.
    const yankNoCsrf = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/knot/0.1.0/yank", {
      method: "POST",
      headers: { cookie: cookieHdr, "content-type": "application/json" },
      body: JSON.stringify({ reason: "bad" }),
    });
    expect(yankNoCsrf.status).toBe(403);

    const yankOk = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/knot/0.1.0/yank", {
      method: "POST",
      headers: { cookie: cookieHdr, "x-csrf-token": csrfVal, "content-type": "application/json" },
      body: JSON.stringify({ reason: "bad" }),
    });
    expect(yankOk.status).toBe(200);

    // Session add/remove owner with CSRF.
    const addOwner = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/knot/owners", {
      method: "POST",
      headers: { cookie: cookieHdr, "x-csrf-token": csrfVal, "content-type": "application/json" },
      body: JSON.stringify({ github_login: "bob" }),
    });
    expect(addOwner.status).toBe(201);

    const rmOwner = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/knot/owners/bob", {
      method: "DELETE",
      headers: { cookie: cookieHdr, "x-csrf-token": csrfVal },
    });
    expect(rmOwner.status).toBe(200);

    // /api/v1/me/packages handles >100 owned packages without exceeding D1 bind limit.
    const nowIso = "2026-12-13T00:00:00.000Z";
    const batchStmts: D1PreparedStatement[] = [];
    for (let i = 0; i < 105; i++) {
      const pkgName = `bulk_${String(i).padStart(3, "0")}`;
      batchStmts.push(
        env.DB.prepare(
          "INSERT INTO packages (name, canonical_name, description, repository, license, homepage, created_by, created_at, updated_at) VALUES (?, ?, '', '', 'MIT', '', ?, ?, ?)",
        ).bind(pkgName, pkgName, alice.userId, nowIso, nowIso),
        env.DB.prepare(
          "INSERT INTO owners (package_name, user_id, role, added_by, added_at) VALUES (?, ?, 'owner', ?, ?)",
        ).bind(pkgName, alice.userId, alice.userId, nowIso),
        env.DB.prepare(
          "INSERT INTO versions (package_name, version, archive_sha256, tree_blake3, size_bytes, manifest_json, deps_json, features_json, yanked, yanked_reason, published_by, published_at) VALUES (?, '0.1.0', ?, ?, 10, '{}', '{}', '{}', 0, '', ?, ?)",
        ).bind(pkgName, "a".repeat(64), "b".repeat(64), alice.userId, nowIso),
      );
    }
    await env.DB.batch(batchStmts);
    const bulkMyPkgs = await SELF.fetch("https://pkg.agnilang.org/api/v1/me/packages", {
      headers: { cookie: cookieHdr },
    });
    expect(bulkMyPkgs.status).toBe(200);
    const bulkJson = (await bulkMyPkgs.json()) as {
      packages: Array<{ name: string; latest_version?: string }>;
    };
    expect(bulkJson.packages).toHaveLength(106);
    expect(bulkJson.packages.find((p) => p.name === "bulk_104")?.latest_version).toBe("0.1.0");

    // Logout clears session cookie.
    const logoutResp = await SELF.fetch("https://pkg.agnilang.org/api/v1/auth/logout", {
      method: "POST",
      headers: { cookie: cookieHdr, "x-csrf-token": csrfVal },
    });
    expect(logoutResp.status).toBe(200);
    expect(
      logoutResp.headers.getSetCookie().some((c) => c.startsWith("agni_session=;") && c.includes("Max-Age=0")),
    ).toBe(true);
  });

  it("keeps worker and web tab allowlists in exact parity and rejects prototype/traversal tabs", () => {
    expect(WEB_PACKAGE_TABS).toEqual(WORKER_PACKAGE_TABS);
    for (const tab of WORKER_PACKAGE_TABS) {
      expect(isWorkerPackageTab(tab)).toBe(true);
      expect(isWebPackageTab(tab)).toBe(true);
      expect(isWebIndexablePackageTab(tab)).toBe(isWorkerIndexablePackageTab(tab));
    }
    expect(isWorkerIndexablePackageTab("overview")).toBe(true);
    expect(isWorkerIndexablePackageTab(undefined)).toBe(true);
    for (const utilTab of ["docs", "features", "dependencies", "dependents", "versions", "source"] as const) {
      expect(isWorkerIndexablePackageTab(utilTab)).toBe(false);
    }
    for (const bad of ["bogus-tab", "security", "../x", "toString", "__proto__", "constructor", "", undefined]) {
      expect(isWorkerPackageTab(bad)).toBe(false);
      expect(isWebPackageTab(bad)).toBe(false);
    }
  });

  it("P01: serves SEO HTML summaries, canonical consolidation, utility noindex, tab 404s, escaping, and ugc rel", async () => {
    const official = await seedUserAndToken(0, "agni-official", ["publish"]);
    const alice = await seedUserAndToken(3010, "alice_seo", ["publish", "yank"]);

    // Official package with v1.0.0 (default) and v0.9.0 (yanked)
    const off1 = await buildPackageTarGz([
      {
        name: "agni.toml",
        content: [
          "[package]",
          'name = "weft_seo"',
          'version = "0.9.0"',
          'description = "Old weft release"',
          'repository = "https://github.com/willramanand/agni-packages"',
          'license = "MIT"',
          "",
        ].join("\n"),
      },
      { name: "src/lib.agni", content: "module lib;\n" },
    ]);
    expect(
      (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/weft_seo/0.9.0", {
        method: "PUT",
        headers: { authorization: `Bearer ${official.token}` },
        body: off1,
      })).status,
    ).toBe(201);
    const off2 = await buildPackageTarGz([
      {
        name: "agni.toml",
        content: [
          "[package]",
          'name = "weft_seo"',
          'version = "1.0.0"',
          'description = "Official HTTP framework for Agni"',
          'repository = "https://github.com/willramanand/agni-packages"',
          'license = "Apache-2.0"',
          "",
        ].join("\n"),
      },
      { name: "src/lib.agni", content: "module lib;\n" },
    ]);
    expect(
      (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/weft_seo/1.0.0", {
        method: "PUT",
        headers: { authorization: `Bearer ${official.token}` },
        body: off2,
      })).status,
    ).toBe(201);
    expect(
      (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/weft_seo/0.9.0/yank", {
        method: "POST",
        headers: { authorization: `Bearer ${alice.token}`, "content-type": "application/json" },
        body: JSON.stringify({ reason: "outdated" }),
      })).status,
    ).toBe(403);
    // Use DB directly to mark 0.9.0 yanked for official package fixture.
    await env.DB.prepare(
      "UPDATE versions SET yanked = 1, yanked_reason = 'superseded' WHERE package_name = 'weft_seo' AND version = '0.9.0'",
    ).run();

    // Non-official package with XSS/dollar patterns + safe https repo
    const xssDesc = `Cost $& $' </script><img src=x onerror="alert(1)"> & more`;
    const ugcGz = await buildPackageTarGz([
      {
        name: "agni.toml",
        content: [
          "[package]",
          'name = "ugc_pkg"',
          'version = "0.1.0-alpha.1"',
          `description = ${JSON.stringify(xssDesc)}`,
          'repository = "https://example.org/ugc_pkg"',
          'license = "MIT"',
          "",
        ].join("\n"),
      },
      { name: "src/lib.agni", content: "module lib;\n" },
    ]);
    expect(
      (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/ugc_pkg/0.1.0-alpha.1", {
        method: "PUT",
        headers: { authorization: `Bearer ${alice.token}` },
        body: ugcGz,
      })).status,
    ).toBe(201);
    // Force an unsafe repository URL in DB to verify Worker drops javascript:/data: schemes.
    await env.DB.prepare(
      "UPDATE packages SET repository = 'javascript:alert(1)', homepage = 'data:text/html,hi' WHERE name = 'ugc_pkg'",
    ).run();
    const badManifest = JSON.stringify({
      package: {
        name: "ugc_pkg",
        version: "0.1.0-alpha.1",
        description: xssDesc,
        repository: "javascript:alert(1)",
        homepage: "data:text/html,hi",
        license: "MIT",
      },
    });
    await env.DB.prepare(
      "UPDATE versions SET manifest_json = ? WHERE package_name = 'ugc_pkg' AND version = '0.1.0-alpha.1'",
    ).bind(badManifest).run();

    // All-yanked package
    const yankedGz = await buildPackageTarGz([
      {
        name: "agni.toml",
        content: '[package]\nname = "dead_pkg"\nversion = "0.1.0"\ndescription = "Retired"\nlicense = "MIT"\n',
      },
      { name: "src/lib.agni", content: "module lib;\n" },
    ]);
    expect(
      (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/dead_pkg/0.1.0", {
        method: "PUT",
        headers: { authorization: `Bearer ${alice.token}` },
        body: yankedGz,
      })).status,
    ).toBe(201);
    expect(
      (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/dead_pkg/0.1.0/yank", {
        method: "POST",
        headers: { authorization: `Bearer ${alice.token}`, "content-type": "application/json" },
        body: JSON.stringify({ reason: "withdrawn" }),
      })).status,
    ).toBe(200);

    // Home
    const homeResp = await SELF.fetch("https://pkg.agnilang.org/");
    expect(homeResp.status).toBe(200);
    const homeHtml = await homeResp.text();
    expect(homeHtml).toContain('<link rel="canonical" href="https://pkg.agnilang.org/" />');
    expect(homeHtml).toContain('"@type":"WebSite"');
    expect(homeHtml).toContain("<h1>Agni Package Registry</h1>");
    expect(homeHtml).toContain('href="/packages"');
    expect(homeHtml).toContain('href="/docs/publishing"');
    expect(homeHtml).toContain('href="https://agnilang.org/"');

    // Catalog bare & sort-only are canonical; ?q= and filters are noindex without canonical
    const catResp = await SELF.fetch("https://pkg.agnilang.org/packages");
    expect(catResp.status).toBe(200);
    const catHtml = await catResp.text();
    expect(catHtml).toContain("<title>Packages — Agni Package Registry</title>");
    expect(catHtml).toContain('<link rel="canonical" href="https://pkg.agnilang.org/packages" />');
    expect(catHtml).toContain('"@type":"CollectionPage"');
    expect(catHtml).toContain('href="/packages/weft_seo"');

    const catSort = await SELF.fetch("https://pkg.agnilang.org/packages?sort=name");
    expect(catSort.status).toBe(200);
    expect(await catSort.text()).toContain('<link rel="canonical" href="https://pkg.agnilang.org/packages" />');

    const catSearch = await SELF.fetch("https://pkg.agnilang.org/packages?q=weft");
    expect(catSearch.status).toBe(200);
    const catSearchHtml = await catSearch.text();
    expect(catSearchHtml).toContain('<meta name="robots" content="noindex" />');
    expect(catSearchHtml).not.toContain('rel="canonical"');
    expect(catSearchHtml).not.toContain("application/ld+json");

    // Docs publishing
    const docsResp = await SELF.fetch("https://pkg.agnilang.org/docs/publishing");
    expect(docsResp.status).toBe(200);
    const docsHtml = await docsResp.text();
    expect(docsHtml).toContain('<link rel="canonical" href="https://pkg.agnilang.org/docs/publishing" />');
    expect(docsHtml).toContain('"@type":"TechArticle"');
    expect(docsHtml).toContain("agni login");
    expect(docsHtml).toContain("agni.toml");
    expect(docsHtml).toContain("agni publish");

    // Official package root: canonical, no ugc on official repo link, selected default 1.0.0
    const offResp = await SELF.fetch("https://pkg.agnilang.org/packages/weft_seo");
    expect(offResp.status).toBe(200);
    const offHtml = await offResp.text();
    expect(offHtml).toContain("<h1>weft_seo</h1>");
    expect(offHtml).toContain("agni add weft_seo@1.0.0");
    expect(offHtml).toContain('<link rel="canonical" href="https://pkg.agnilang.org/packages/weft_seo" />');
    expect(offHtml).toContain('rel="noopener noreferrer"');
    expect(offHtml).not.toContain('rel="ugc noopener noreferrer"');

    // Default version consolidates canonical to /packages/:name
    const defVerResp = await SELF.fetch("https://pkg.agnilang.org/packages/weft_seo/1.0.0");
    expect(defVerResp.status).toBe(200);
    expect(await defVerResp.text()).toContain(
      '<link rel="canonical" href="https://pkg.agnilang.org/packages/weft_seo" />',
    );
    const defOverviewResp = await SELF.fetch("https://pkg.agnilang.org/packages/weft_seo/1.0.0/overview");
    expect(defOverviewResp.status).toBe(200);
    expect(await defOverviewResp.text()).toContain(
      '<link rel="canonical" href="https://pkg.agnilang.org/packages/weft_seo" />',
    );

    // Non-default yanked version self-canonicalizes and shows yanked warning
    const oldVerResp = await SELF.fetch("https://pkg.agnilang.org/packages/weft_seo/0.9.0");
    expect(oldVerResp.status).toBe(200);
    const oldVerHtml = await oldVerResp.text();
    expect(oldVerHtml).toContain(
      '<link rel="canonical" href="https://pkg.agnilang.org/packages/weft_seo/0.9.0" />',
    );
    expect(oldVerHtml).toContain("Version v0.9.0 has been yanked.");
    expect(oldVerHtml).not.toContain("agni add weft_seo@0.9.0");

    // Utility tabs return 200 with noindex, NO canonical, NO jsonLd
    for (const tab of ["docs", "features", "dependencies", "dependents", "versions", "source"]) {
      const tabResp = await SELF.fetch(`https://pkg.agnilang.org/packages/weft_seo/1.0.0/${tab}`);
      expect(tabResp.status).toBe(200);
      const tabHtml = await tabResp.text();
      expect(tabHtml).toContain('<meta name="robots" content="noindex" />');
      expect(tabHtml).not.toContain('rel="canonical"');
      expect(tabHtml).not.toContain("application/ld+json");
    }

    // Invalid tabs return 404 with noindex, NO canonical, NO jsonLd
    for (const badTab of ["bogus-tab", "security", "toString"]) {
      const badResp = await SELF.fetch(`https://pkg.agnilang.org/packages/weft_seo/1.0.0/${badTab}`);
      expect(badResp.status).toBe(404);
      const badHtml = await badResp.text();
      expect(badHtml).toContain('<meta name="robots" content="noindex" />');
      expect(badHtml).not.toContain('rel="canonical"');
      expect(badHtml).not.toContain("application/ld+json");
    }

    // Unsafe URLs dropped, XSS/dollar patterns safely escaped
    const ugcResp = await SELF.fetch("https://pkg.agnilang.org/packages/ugc_pkg");
    expect(ugcResp.status).toBe(200);
    const ugcHtml = await ugcResp.text();
    expect(ugcHtml).not.toContain("javascript:alert");
    expect(ugcHtml).not.toContain("data:text/html");
    expect(ugcHtml).not.toContain("<img src=x");
    expect(ugcHtml).toContain("\\u003c/script>");
    expect(ugcHtml).toContain("$&amp; $&#39;");

    // Re-seed safe https repo for non-official pkg and verify rel="ugc noopener noreferrer"
    const ugcSafeManifest = JSON.stringify({
      package: {
        name: "ugc_pkg",
        version: "0.1.0-alpha.1",
        description: "Safe community pkg",
        repository: "https://example.org/community/ugc_pkg",
        license: "MIT",
      },
    });
    await env.DB.prepare(
      "UPDATE versions SET manifest_json = ? WHERE package_name = 'ugc_pkg' AND version = '0.1.0-alpha.1'",
    ).bind(ugcSafeManifest).run();
    const ugcSafeResp = await SELF.fetch("https://pkg.agnilang.org/packages/ugc_pkg/0.1.0-alpha.1");
    expect(ugcSafeResp.status).toBe(200);
    const ugcSafeHtml = await ugcSafeResp.text();
    expect(ugcSafeHtml).toContain('href="https://example.org/community/ugc_pkg" rel="ugc noopener noreferrer"');

    // All-yanked package shows warning and omits install command
    const deadResp = await SELF.fetch("https://pkg.agnilang.org/packages/dead_pkg");
    expect(deadResp.status).toBe(200);
    const deadHtml = await deadResp.text();
    expect(deadHtml).toContain("All versions of this package are yanked.");
    expect(deadHtml).not.toContain("agni add dead_pkg");

    // Missing package & version return 404 with noindex, NO canonical, NO jsonLd
    for (const url of [
      "https://pkg.agnilang.org/packages/does_not_exist",
      "https://pkg.agnilang.org/packages/weft_seo/9.9.9",
      "https://pkg.agnilang.org/packages/INVALID!!",
      "https://pkg.agnilang.org/nonexistent-page",
    ]) {
      const r = await SELF.fetch(url);
      expect(r.status).toBe(404);
      const html = await r.text();
      expect(html).toContain('<meta name="robots" content="noindex" />');
      expect(html).not.toContain('rel="canonical"');
      expect(html).not.toContain("application/ld+json");
      expect(html).toContain('href="/packages"');
    }

    // Missing static asset returns 404 plain text, never SPA HTML
    const missingAsset = await SELF.fetch("https://pkg.agnilang.org/assets/missing-bundle.js");
    expect(missingAsset.status).toBe(404);
    expect(missingAsset.headers.get("content-type")).toContain("text/plain");
    expect(await missingAsset.text()).toBe("Not Found");

    // Missing /index.html asset returns 503 with no-store (never masked as 200)
    const brokenAssetsEnv: Env = {
      ...env,
      ASSETS: {
        fetch: async () => new Response("Not Found", { status: 404 }),
      } as unknown as Fetcher,
    };
    const brokenHome = await handleRequest(new Request("https://pkg.agnilang.org/"), brokenAssetsEnv);
    expect(brokenHome.status).toBe(503);
    expect(brokenHome.headers.get("cache-control")).toBe("no-store");
    const brokenHead = await handleRequest(
      new Request("https://pkg.agnilang.org/", { method: "HEAD" }),
      brokenAssetsEnv,
    );
    expect(brokenHead.status).toBe(503);
    expect(await brokenHead.text()).toBe("");

    // Invalid :tab returns 404 even in no-ASSETS fallback mode
    const noAssetsBadTab = await fetchSsrFallback("https://pkg.agnilang.org/packages/weft_seo/1.0.0/bogus-tab");
    expect(noAssetsBadTab.status).toBe(404);

    // HEAD returns empty body with matching status
    const headPkg = await SELF.fetch("https://pkg.agnilang.org/packages/weft_seo", { method: "HEAD" });
    expect(headPkg.status).toBe(200);
    expect(await headPkg.text()).toBe("");
    const headMissing = await SELF.fetch("https://pkg.agnilang.org/nonexistent-page", { method: "HEAD" });
    expect(headMissing.status).toBe(404);
    expect(await headMissing.text()).toBe("");
  });

  it("P02: isolates public HTML/cache/sitemap from authenticated state in both orders", async () => {
    const alice = await seedUserAndToken(3020, "private_alice_login", ["publish"]);
    const gz = await buildPackageTarGz([
      {
        name: "agni.toml",
        content: '[package]\nname = "pub_pkg"\nversion = "0.1.0"\ndescription = "Public library"\nlicense = "MIT"\n',
      },
      { name: "src/lib.agni", content: "module lib;\n" },
    ]);
    expect(
      (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/pub_pkg/0.1.0", {
        method: "PUT",
        headers: { authorization: `Bearer ${alice.token}` },
        body: gz,
      })).status,
    ).toBe(201);

    const startResp = await SELF.fetch("https://pkg.agnilang.org/auth/github/start?return_to=%2Fdashboard", {
      redirect: "manual",
    });
    const state = new URL(startResp.headers.get("location")!).searchParams.get("state")!;
    const returnCookie = startResp.headers
      .getSetCookie()
      .find((c) => c.startsWith("agni_oauth_next="))!
      .split(";")[0]!;
    mockGitHubOAuth(3020, "private_alice_login");
    const cbResp = await SELF.fetch(
      `https://pkg.agnilang.org/auth/github/callback?code=gh_p02&state=${encodeURIComponent(state)}`,
      { redirect: "manual", headers: { cookie: returnCookie } },
    );
    const cookies = cbResp.headers.getSetCookie();
    const sessionPair = cookies.find((c) => c.startsWith("agni_session="))!.split(";")[0]!;
    const csrfPair = cookies.find((c) => c.startsWith("agni_csrf="))!.split(";")[0]!;
    const authHeaders = {
      cookie: `${sessionPair}; ${csrfPair}`,
      authorization: `Bearer ${alice.token}`,
    };

    // Private routes must be noindex, private, no-store, no canonical, no jsonLd, no account data
    for (const privPath of ["/dashboard", "/dashboard/tokens", "/login", "/tokens", "/account", "/invitations/tok123"]) {
      const resp = await SELF.fetch(`https://pkg.agnilang.org${privPath}`, { headers: authHeaders });
      expect(resp.status).toBe(200);
      expect(resp.headers.get("cache-control")).toBe("private, no-store");
      const html = await resp.text();
      expect(html).toContain('<meta name="robots" content="noindex" />');
      expect(html).not.toContain('rel="canonical"');
      expect(html).not.toContain("application/ld+json");
      expect(html).not.toContain("private_alice_login");
      expect(html).not.toContain(alice.token);
    }

    // Authenticated request BEFORE public request must not pollute public HTML/cache/sitemap
    const authPkgHtml = await (await SELF.fetch("https://pkg.agnilang.org/packages/pub_pkg", { headers: authHeaders })).text();
    const pubPkgHtml = await (await SELF.fetch("https://pkg.agnilang.org/packages/pub_pkg")).text();
    expect(authPkgHtml).not.toContain("private_alice_login");
    expect(authPkgHtml).not.toContain(alice.token);
    expect(pubPkgHtml).not.toContain("private_alice_login");
    expect(pubPkgHtml).not.toContain(alice.token);

    // Public request BEFORE authenticated request
    const pubHomeHtml = await (await SELF.fetch("https://pkg.agnilang.org/")).text();
    const authHomeHtml = await (await SELF.fetch("https://pkg.agnilang.org/", { headers: authHeaders })).text();
    expect(pubHomeHtml).not.toContain("private_alice_login");
    expect(authHomeHtml).not.toContain("private_alice_login");

    const sitemapXml = await (await SELF.fetch("https://pkg.agnilang.org/sitemap.xml", { headers: authHeaders })).text();
    expect(sitemapXml).not.toContain("dashboard");
    expect(sitemapXml).not.toContain("tokens");
    expect(sitemapXml).not.toContain("login");
    expect(sitemapXml).not.toContain("account");
    expect(sitemapXml).not.toContain("invitations");
    expect(sitemapXml).not.toContain("private_alice_login");
  });

  it("C02: serves matching robots.txt, honest sitemap lastmod, and paginates >5000 equal-timestamp packages without duplicates", async () => {
    const robots = await SELF.fetch("https://pkg.agnilang.org/robots.txt");
    expect(robots.status).toBe(200);
    const workerRobotsText = await robots.text();
    expect(workerRobotsText).toBe("User-agent: *\nAllow: /\nSitemap: https://pkg.agnilang.org/sitemap.xml\n");
    if (env.ASSETS) {
      const staticRobots = await env.ASSETS.fetch(new Request("https://pkg.agnilang.org/robots.txt"));
      expect(staticRobots.status).toBe(200);
      expect(await staticRobots.text()).toBe(workerRobotsText);
    }

    const robotsHead = await SELF.fetch("https://pkg.agnilang.org/robots.txt", { method: "HEAD" });
    expect(robotsHead.status).toBe(200);
    expect(await robotsHead.text()).toBe("");

    expect(formatValidLastmod("", "2026-12-25")).toBeNull();
    expect(formatValidLastmod("not-a-date", "2026-12-25")).toBeNull();
    expect(formatValidLastmod("2026-02-31T00:00:00.000Z", "2026-12-25")).toBeNull();
    expect(formatValidLastmod("2099-01-01T00:00:00.000Z", "2026-12-25")).toBeNull();
    expect(formatValidLastmod("2026-12-20T12:34:56.000Z", "2026-12-25")).toBe("2026-12-20");

    const owner = await seedUserAndToken(3030, "sitemap_owner", ["publish"]);
    const sharedTs = "2026-12-15T00:00:00.000Z";
    const totalPackages = 5010;
    const chunkSize = 100;
    for (let start = 0; start < totalPackages; start += chunkSize) {
      const stmts: D1PreparedStatement[] = [];
      const end = Math.min(totalPackages, start + chunkSize);
      for (let i = start; i < end; i++) {
        const name = `sm_${String(i).padStart(4, "0")}`;
        const updatedAt = i === 0 ? "" : i === 1 ? "2099-05-05T00:00:00.000Z" : sharedTs;
        stmts.push(
          env.DB.prepare(
            "INSERT INTO packages (name, canonical_name, description, repository, license, homepage, created_by, created_at, updated_at) VALUES (?, ?, '', '', 'MIT', '', ?, ?, ?)",
          ).bind(name, name, owner.userId, sharedTs, updatedAt),
        );
      }
      await env.DB.batch(stmts);
    }

    expect(SITEMAP_PAGE_SIZE).toBe(1000);
    const collected = await collectAllSitemapPackages(createDb(env.DB), 1000);
    expect(collected).toHaveLength(totalPackages);
    expect(new Set(collected.map((r) => r.name)).size).toBe(totalPackages);

    const defaultCache = (caches as unknown as { default?: Cache }).default;
    await defaultCache?.delete(new Request(`https://pkg.agnilang.org/sitemap.xml${HTML_SEO_CACHE_QUERY}`));

    const smResp = await SELF.fetch("https://pkg.agnilang.org/sitemap.xml");
    expect(smResp.status).toBe(200);
    expect(smResp.headers.get("content-type")).toBe("application/xml; charset=utf-8");
    const smEtag = smResp.headers.get("etag");
    expect(smEtag).toBeTruthy();
    const xml = await smResp.text();

    // Conditional 304 Not Modified on matching If-None-Match ETag
    const sm304 = await SELF.fetch("https://pkg.agnilang.org/sitemap.xml", {
      headers: { "if-none-match": smEtag! },
    });
    expect(sm304.status).toBe(304);
    expect(await sm304.text()).toBe("");

    // Hubs included with NO fabricated lastmod
    expect(xml).toContain("<url><loc>https://pkg.agnilang.org/</loc></url>");
    expect(xml).toContain("<url><loc>https://pkg.agnilang.org/packages</loc></url>");
    expect(xml).toContain("<url><loc>https://pkg.agnilang.org/docs/publishing</loc></url>");

    // Missing & future dates omit lastmod; valid date keeps exact YYYY-MM-DD
    expect(xml).toContain("<url><loc>https://pkg.agnilang.org/packages/sm_0000</loc></url>");
    expect(xml).toContain("<url><loc>https://pkg.agnilang.org/packages/sm_0001</loc></url>");
    expect(xml).toContain("<url><loc>https://pkg.agnilang.org/packages/sm_0002</loc><lastmod>2026-12-15</lastmod></url>");

    const locs = [...xml.matchAll(/<loc>([^<]+)<\/loc>/g)].map((m) => m[1]!);
    expect(locs).toHaveLength(3 + totalPackages);
    expect(new Set(locs).size).toBe(3 + totalPackages);

    // HEAD /sitemap.xml returns empty body with matching ETag
    const smHead = await SELF.fetch("https://pkg.agnilang.org/sitemap.xml", { method: "HEAD" });
    expect(smHead.status).toBe(200);
    expect(smHead.headers.get("etag")).toBe(smEtag);
    expect(await smHead.text()).toBe("");
  });

  it("invalidates versioned SEO cache keys for /packages/:name and /sitemap.xml on publish and yank", async () => {
    const publisher = await seedUserAndToken(3040, "cache_pub", ["publish", "yank"]);
    const gz1 = await buildPackageTarGz([
      {
        name: "agni.toml",
        content: '[package]\nname = "cache_pkg"\nversion = "0.1.0"\ndescription = "Initial release"\nlicense = "MIT"\n',
      },
      { name: "src/lib.agni", content: "module lib;\n" },
    ]);
    expect(
      (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/cache_pkg/0.1.0", {
        method: "PUT",
        headers: { authorization: `Bearer ${publisher.token}` },
        body: gz1,
      })).status,
    ).toBe(201);

    // Prime edge cache for both package HTML and sitemap
    const html1 = await (await SELF.fetch("https://pkg.agnilang.org/packages/cache_pkg")).text();
    expect(html1).toContain("agni add cache_pkg@0.1.0");
    const sm1 = await (await SELF.fetch("https://pkg.agnilang.org/sitemap.xml")).text();
    expect(sm1).toContain("https://pkg.agnilang.org/packages/cache_pkg");

    // Publish 0.2.0 -> must invalidate versioned cache entries
    const gz2 = await buildPackageTarGz([
      {
        name: "agni.toml",
        content: '[package]\nname = "cache_pkg"\nversion = "0.2.0"\ndescription = "Updated release"\nlicense = "MIT"\n',
      },
      { name: "src/lib.agni", content: "module lib;\n" },
    ]);
    expect(
      (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/cache_pkg/0.2.0", {
        method: "PUT",
        headers: { authorization: `Bearer ${publisher.token}` },
        body: gz2,
      })).status,
    ).toBe(201);
    const html2 = await (await SELF.fetch("https://pkg.agnilang.org/packages/cache_pkg")).text();
    expect(html2).toContain("agni add cache_pkg@0.2.0");

    // Yank 0.2.0 -> must invalidate versioned cache entries back to 0.1.0
    expect(
      (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/cache_pkg/0.2.0/yank", {
        method: "POST",
        headers: { authorization: `Bearer ${publisher.token}`, "content-type": "application/json" },
        body: JSON.stringify({ reason: "regression" }),
      })).status,
    ).toBe(200);
    const html3 = await (await SELF.fetch("https://pkg.agnilang.org/packages/cache_pkg")).text();
    expect(html3).toContain("agni add cache_pkg@0.1.0");
    expect(html3).not.toContain("agni add cache_pkg@0.2.0");

    const smAfter = await (await SELF.fetch("https://pkg.agnilang.org/sitemap.xml")).text();
    expect(smAfter).toContain("https://pkg.agnilang.org/packages/cache_pkg");
    const defaultCache = (caches as unknown as { default?: Cache }).default;
    const cachedSm = await defaultCache?.match(
      new Request(`https://pkg.agnilang.org/sitemap.xml${HTML_SEO_CACHE_QUERY}`, { method: "GET" }),
    );
    expect(cachedSm).toBeDefined();

    // Publish second package -> sitemap cache must be invalidated and include new package
    const gzOther = await buildPackageTarGz([
      {
        name: "agni.toml",
        content: '[package]\nname = "cache_pkg_2"\nversion = "0.1.0"\ndescription = "Second"\nlicense = "MIT"\n',
      },
      { name: "src/lib.agni", content: "module lib;\n" },
    ]);
    expect(
      (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/cache_pkg_2/0.1.0", {
        method: "PUT",
        headers: { authorization: `Bearer ${publisher.token}` },
        body: gzOther,
      })).status,
    ).toBe(201);
    const sm2 = await (await SELF.fetch("https://pkg.agnilang.org/sitemap.xml")).text();
    expect(sm2).toContain("https://pkg.agnilang.org/packages/cache_pkg_2");
  });
});
