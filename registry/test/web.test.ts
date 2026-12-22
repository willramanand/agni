import { env, SELF } from "cloudflare:test";
import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import { handleRequest } from "../src/index.js";
import type { Env } from "../src/types.js";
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
});
