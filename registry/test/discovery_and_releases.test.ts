import { env, SELF } from "cloudflare:test";
import { beforeEach, describe, expect, it } from "vitest";
import {
  applyCatalogCorrections,
  previewCatalogCorrections,
  rollbackCatalogCorrection,
} from "../src/catalog_correction.js";
import { importDownloadBuckets } from "../src/downloads.js";
import { handleRequest } from "../src/index.js";
import { invalidatePackageEdgeCache } from "../src/index_gen.js";
import { createDb, advisories, auditLogs, catalogCorrections, docBuilds } from "../src/schema.js";
import type { Env } from "../src/types.js";
import { buildPackageTarGz, seedUserAndToken, setupCleanDbAndStorage } from "./helpers.js";

async function publishPkg(
  token: string,
  name: string,
  version: string,
  opts: {
    description?: string;
    license?: string;
    repository?: string;
    homepage?: string;
    readme?: string;
    features?: Record<string, string[]>;
    deps?: Record<string, string>;
  } = {},
): Promise<{ archive_sha256: string; tree_blake3: string }> {
  const lines = ["[package]", `name = ${JSON.stringify(name)}`, `version = ${JSON.stringify(version)}`];
  if (opts.description !== undefined) lines.push(`description = ${JSON.stringify(opts.description)}`);
  if (opts.license !== undefined) lines.push(`license = ${JSON.stringify(opts.license)}`);
  if (opts.repository !== undefined) lines.push(`repository = ${JSON.stringify(opts.repository)}`);
  if (opts.homepage !== undefined) lines.push(`homepage = ${JSON.stringify(opts.homepage)}`);
  if (opts.deps && Object.keys(opts.deps).length > 0) {
    lines.push("", "[dependencies]");
    for (const [dk, dv] of Object.entries(opts.deps)) {
      lines.push(`${dk} = ${JSON.stringify(dv)}`);
    }
  }
  if (opts.features && Object.keys(opts.features).length > 0) {
    lines.push("", "[features]");
    for (const [fk, fv] of Object.entries(opts.features)) {
      lines.push(`${fk} = ${JSON.stringify(fv)}`);
    }
  }
  const entries: Array<{ name: string; content: string }> = [
    { name: "agni.toml", content: `${lines.join("\n")}\n` },
    { name: "src/lib.agni", content: "module lib;\n" },
  ];
  if (opts.readme !== undefined) {
    entries.push({ name: "README.md", content: opts.readme });
  }
  const gz = await buildPackageTarGz(entries);
  const resp = await SELF.fetch(`https://pkg.agnilang.org/api/v1/packages/${name}/${version}`, {
    method: "PUT",
    headers: { authorization: `Bearer ${token}` },
    body: gz,
  });
  expect(resp.status, `publish ${name}@${version}`).toBe(201);
  return (await resp.json()) as { archive_sha256: string; tree_blake3: string };
}

function createMockAssetsEnv(): Env {
  const mockAssets = {
    fetch: async () =>
      new Response(
        '<!doctype html><html><head><title>Agni</title><meta name="description" content="Default" /></head><body><div id="root"></div></body></html>',
        {
          status: 200,
          headers: { "content-type": "text/html; charset=utf-8" },
        },
      ),
  } as unknown as Fetcher;
  return { ...env, ASSETS: mockAssets };
}

describe("discovery, release policy, catalog corrections, downloads, and exact releases", () => {
  beforeEach(async () => {
    await setupCleanDbAndStorage();
  });

  it("A3: selects recommended stable/preview strictly by SemVer and derives matching README/metadata", async () => {
    const owner = await seedUserAndToken(0, "agni-official", ["publish", "yank", "owner"]);

    // Publish intentionally out of SemVer order: 1.9.0, 1.10.0, 2.0.0-rc.1, 1.8.1 (backport).
    await publishPkg(owner.token, "weft", "1.9.0", {
      description: "Weft 1.9 stable",
      license: "MIT",
      readme: "# Weft 1.9 README",
      features: { json: [] },
    });
    await publishPkg(owner.token, "weft", "1.10.0", {
      description: "Weft 1.10 stable",
      license: "Apache-2.0",
      readme: "# Weft 1.10 README",
      features: { json: [], tls: [] },
    });
    await publishPkg(owner.token, "weft", "2.0.0-rc.1", {
      description: "Weft 2.0 RC1 preview",
      license: "Apache-2.0",
      readme: "# Weft 2.0 RC1 README",
      features: { async: [] },
    });
    await publishPkg(owner.token, "weft", "1.8.1", {
      description: "Weft 1.8.1 backport",
      license: "MIT",
      readme: "# Weft 1.8.1 BACKPORT README",
      features: {},
    });

    const d1 = (await (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/weft")).json()) as {
      selected_version: string | null;
      recommended_stable: string | null;
      latest_preview: string | null;
      all_yanked: boolean;
      features: Record<string, string[]>;
      package: { description: string; license: string; readme_md: string; official: boolean };
    };
    expect(d1.selected_version).toBe("1.10.0");
    expect(d1.recommended_stable).toBe("1.10.0");
    expect(d1.latest_preview).toBe("2.0.0-rc.1");
    expect(d1.all_yanked).toBe(false);
    expect(d1.package.description).toBe("Weft 1.10 stable");
    expect(d1.package.license).toBe("Apache-2.0");
    expect(d1.package.readme_md).toBe("# Weft 1.10 README");
    expect(d1.features).toEqual({ json: [], tls: [] });
    expect(d1.package.official).toBe(true);

    // Yank 1.10.0 -> falls back to 1.9.0 and 1.9.0's README.
    const yank110 = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/weft/1.10.0/yank", {
      method: "POST",
      headers: { authorization: `Bearer ${owner.token}`, "content-type": "application/json" },
      body: JSON.stringify({ reason: "regression" }),
    });
    expect(yank110.status).toBe(200);

    const d2 = (await (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/weft")).json()) as typeof d1;
    expect(d2.selected_version).toBe("1.9.0");
    expect(d2.recommended_stable).toBe("1.9.0");
    expect(d2.latest_preview).toBe("2.0.0-rc.1");
    expect(d2.package.readme_md).toBe("# Weft 1.9 README");
    expect(d2.package.description).toBe("Weft 1.9 stable");
    expect(d2.package.license).toBe("MIT");

    // Restore 1.10.0 -> returns to 1.10.0 and its README.
    const restore = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/weft/1.10.0/unyank", {
      method: "POST",
      headers: { authorization: `Bearer ${owner.token}` },
    });
    expect(restore.status).toBe(200);

    const d3 = (await (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/weft")).json()) as typeof d1;
    expect(d3.selected_version).toBe("1.10.0");
    expect(d3.recommended_stable).toBe("1.10.0");
    expect(d3.package.readme_md).toBe("# Weft 1.10 README");

    // Prerelease-only package.
    await publishPkg(owner.token, "preview_only", "0.5.0-beta.2", {
      description: "Preview only",
      readme: "# Beta 2",
    });
    const dPre = (await (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/preview_only")).json()) as typeof d1;
    expect(dPre.recommended_stable).toBeNull();
    expect(dPre.latest_preview).toBe("0.5.0-beta.2");
    expect(dPre.selected_version).toBe("0.5.0-beta.2");
    expect(dPre.all_yanked).toBe(false);
    expect(dPre.package.readme_md).toBe("# Beta 2");

    // All-yanked package.
    await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/preview_only/0.5.0-beta.2/yank", {
      method: "POST",
      headers: { authorization: `Bearer ${owner.token}`, "content-type": "application/json" },
      body: JSON.stringify({ reason: "withdrawn" }),
    });
    const dAllYanked = (await (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/preview_only")).json()) as typeof d1;
    expect(dAllYanked.recommended_stable).toBeNull();
    expect(dAllYanked.latest_preview).toBeNull();
    expect(dAllYanked.selected_version).toBeNull();
    expect(dAllYanked.all_yanked).toBe(true);
  });

  it("A4: supports task-based search with enrichment, synonyms, wildcard escaping, filters, pagination, and catalog.json", async () => {
    const official = await seedUserAndToken(0, "agni-official", ["publish"]);
    const community = await seedUserAndToken(5001, "community-dev", ["publish"]);

    // Stage official packages even with minimal/blank descriptions to prove read-only enrichment works.
    await publishPkg(official.token, "weft", "1.0.0", { description: "" });
    await publishPkg(official.token, "warp", "0.4.0", { description: "" });
    await publishPkg(official.token, "sql-sqlite", "0.2.0", { description: "" });
    await publishPkg(official.token, "cord", "0.3.0", { description: "" });
    await publishPkg(official.token, "veyl", "0.2.0", { description: "" });
    await publishPkg(official.token, "seam", "0.2.0", { description: "" });
    await publishPkg(community.token, "weft_utils", "0.1.0", { description: "Helper utilities" });

    // Exact name ranks first.
    const exact = (await (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages?q=weft")).json()) as {
      packages: Array<{ name: string }>;
      total: number;
    };
    expect(exact.packages[0]?.name).toBe("weft");
    expect(exact.total).toBeGreaterThanOrEqual(2);

    // Task query: web framework -> finds weft.
    const webRes = (await (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages?q=web%20framework")).json()) as {
      packages: Array<{ name: string }>;
    };
    expect(webRes.packages.map((p) => p.name)).toContain("weft");
    expect(webRes.packages[0]?.name).toBe("weft");

    // Task query: SQL -> finds warp and sql-sqlite.
    const sqlRes = (await (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages?q=SQL")).json()) as {
      packages: Array<{ name: string }>;
    };
    const sqlNames = sqlRes.packages.map((p) => p.name);
    expect(sqlNames).toContain("warp");
    expect(sqlNames).toContain("sql-sqlite");

    // Task query: desktop UI -> finds seam and veyl.
    const uiRes = (await (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages?q=desktop%20UI")).json()) as {
      packages: Array<{ name: string }>;
    };
    const uiNames = uiRes.packages.map((p) => p.name);
    expect(uiNames).toContain("seam");
    expect(uiNames).toContain("veyl");

    // Task query: command line -> finds cord via phrase synonym + enrichment.
    const cliRes = (await (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages?q=command%20line")).json()) as {
      packages: Array<{ name: string }>;
    };
    expect(cliRes.packages.map((p) => p.name)).toContain("cord");

    // Wildcard escaping: '%' returns 0; '_' matches only literal underscore package (weft_utils), not weft!
    const pctRes = (await (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages?q=%25")).json()) as {
      packages: Array<{ name: string }>;
      total: number;
    };
    expect(pctRes.total).toBe(0);
    expect(pctRes.packages).toHaveLength(0);

    const underRes = (await (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages?q=_")).json()) as {
      packages: Array<{ name: string }>;
      total: number;
    };
    expect(underRes.total).toBe(1);
    expect(underRes.packages[0]?.name).toBe("weft_utils");

    // Category + official filters + pagination.
    const catRes = (await (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages?category=database&official=true&limit=1&offset=0")).json()) as {
      packages: Array<{ name: string; official: boolean }>;
      total: number;
      limit: number;
      offset: number;
    };
    expect(catRes.total).toBe(2);
    expect(catRes.limit).toBe(1);
    expect(catRes.packages).toHaveLength(1);
    expect(catRes.packages[0]?.official).toBe(true);

    const commRes = (await (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages?official=false")).json()) as {
      packages: Array<{ name: string }>;
      total: number;
    };
    expect(commRes.total).toBe(1);
    expect(commRes.packages[0]?.name).toBe("weft_utils");

    // Long query (>200 chars, >12 tokens) is safely capped without errors.
    const hugeQ = encodeURIComponent(Array.from({ length: 20 }, (_, i) => `weft_tok_${i}`).join(" "));
    const hugeRes = await SELF.fetch(`https://pkg.agnilang.org/api/v1/packages?q=${hugeQ}&limit=999`);
    expect(hugeRes.status).toBe(200);
    expect(((await hugeRes.json()) as { limit: number }).limit).toBe(100);

    // GET /api/v1/catalog.json with CORS * and cache-control.
    const catFeed = await SELF.fetch("https://pkg.agnilang.org/api/v1/catalog.json");
    expect(catFeed.status).toBe(200);
    expect(catFeed.headers.get("access-control-allow-origin")).toBe("*");
    expect(catFeed.headers.get("cache-control")).toBe("public, max-age=300");
    const feedJson = (await catFeed.json()) as {
      schema_version: number;
      generated_at: string;
      packages: Array<{
        id: string;
        name: string;
        version: string | null;
        category: string;
        description: string;
        recommended_stable: string | null;
        latest_preview: string | null;
        keywords: string[];
        categories: string[];
        official: boolean;
        url: string;
      }>;
    };
    expect(feedJson.schema_version).toBe(1);
    expect(feedJson.packages.length).toBe(7);
    const weftFeed = feedJson.packages.find((p) => p.name === "weft")!;
    expect(weftFeed.id).toBe("weft");
    expect(weftFeed.version).toBe("1.0.0");
    expect(weftFeed.category).toBe("web");
    expect(weftFeed.description.length).toBeGreaterThan(0);
    expect(weftFeed.recommended_stable).toBe("1.0.0");
    expect(weftFeed.official).toBe(true);
    expect(weftFeed.categories).toContain("web");
    expect(weftFeed.keywords).toContain("framework");
  });

  it("A1: preview/apply/re-apply/rollback catalog corrections idempotently and retire on release description", async () => {
    const official = await seedUserAndToken(0, "agni-official", ["publish"]);
    const pub1 = await publishPkg(official.token, "weft", "0.1.0", { description: "" });
    const archiveKey = `archives/weft/0.1.0/${pub1.archive_sha256}.tar.gz`;
    const archiveBefore = await env.STATIC_BUCKET.head(archiveKey);
    expect(archiveBefore).not.toBeNull();

    const db = createDb(env.DB);

    const preview = await previewCatalogCorrections(db);
    const weftPlan = preview.find((i) => i.package_name === "weft")!;
    expect(weftPlan.action).toBe("apply");

    const apply1 = await applyCatalogCorrections(db, { actor: "operator:ci", nowIso: "2026-12-01T00:00:00.000Z" });
    expect(apply1.applied).toContain("weft");
    expect(apply1.changes).toBe(1);

    // Re-run produces zero extra changes.
    const apply2 = await applyCatalogCorrections(db, { actor: "operator:ci", nowIso: "2026-12-01T01:00:00.000Z" });
    expect(apply2.changes).toBe(0);
    expect(apply2.applied).toEqual([]);
    expect(apply2.retired).toEqual([]);

    // Active correction surfaces in package detail and archive is untouched.
    const detailAfter = (await (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/weft")).json()) as {
      package: { description: string };
    };
    expect(detailAfter.package.description.length).toBeGreaterThan(10);
    const archiveAfter = await env.STATIC_BUCKET.head(archiveKey);
    expect(archiveAfter?.etag).toBe(archiveBefore?.etag);

    // Rollback restores blank description.
    const rb = await rollbackCatalogCorrection(db, "weft", { actor: "operator:ci" });
    expect(rb.rolled_back).toBe(true);
    expect(rb.previous_value).toBe("");
    await invalidatePackageEdgeCache(env, "weft");

    const detailRb = (await (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/weft")).json()) as {
      package: { description: string };
    };
    expect(detailRb.package.description).toBe("");

    // Apply again, then publish 0.2.0 supplying its own description -> retires active correction.
    await applyCatalogCorrections(db, { actor: "operator:ci" });
    await publishPkg(official.token, "weft", "0.2.0", { description: "Official manifest description" });
    const retireRes = await applyCatalogCorrections(db, { actor: "operator:ci" });
    expect(retireRes.retired).toContain("weft");

    const rows = await db.select().from(catalogCorrections).all();
    expect(rows.some((r) => r.status === "retired")).toBe(true);
    const detailRet = (await (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/weft")).json()) as {
      package: { description: string };
    };
    expect(detailRet.package.description).toBe("Official manifest description");
  });

  it("A5: imports UTC daily download buckets idempotently and excludes non-200/HEAD/range/probe hits", async () => {
    const owner = await seedUserAndToken(0, "agni-official", ["publish"]);
    const pub = await publishPkg(owner.token, "weft", "1.0.0", { description: "Web framework" });
    const db = createDb(env.DB);

    // Default downloads_status is "unavailable" when no verified buckets exist.
    const before = (await (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/weft")).json()) as {
      downloads_status: string;
      versions: Array<{ version: string; downloads: number }>;
    };
    expect(before.downloads_status).toBe("unavailable");
    expect(before.versions[0]?.downloads).toBe(0);

    // Download redirect endpoint must keep D1 free of counter writes (A5).
    const dlRedirect = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/weft/1.0.0/download", {
      redirect: "manual",
    });
    expect(dlRedirect.status).toBe(302);
    expect(dlRedirect.headers.get("location")).toContain(`/archives/weft/1.0.0/${pub.archive_sha256}.tar.gz`);
    const afterRedirect = (await (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/weft")).json()) as {
      downloads_status: string;
      package: { downloads: number };
      versions: Array<{ version: string; downloads: number }>;
    };
    expect(afterRedirect.downloads_status).toBe("unavailable");
    expect(afterRedirect.package.downloads).toBe(0);
    expect(afterRedirect.versions[0]?.downloads).toBe(0);
    const rawVerRow = await env.DB.prepare(
      "SELECT downloads FROM versions WHERE package_name = 'weft' AND version = '1.0.0'",
    ).first<{ downloads: number }>();
    expect(rawVerRow?.downloads).toBe(0);

    const validPath = `/archives/weft/1.0.0/${pub.archive_sha256}.tar.gz`;
    const records = [
      { timestamp: "2026-12-10T01:00:00Z", method: "GET", status: 200, path: validPath },
      { timestamp: "2026-12-10T02:00:00Z", method: "GET", status: 200, path: validPath },
      // Excluded records:
      { timestamp: "2026-12-10T03:00:00Z", method: "GET", status: 302, path: validPath },
      { timestamp: "2026-12-10T04:00:00Z", method: "GET", status: 304, path: validPath },
      { timestamp: "2026-12-10T05:00:00Z", method: "GET", status: 206, path: validPath },
      { timestamp: "2026-12-10T06:00:00Z", method: "GET", status: 200, path: validPath, range_header: "bytes=0-10" },
      { timestamp: "2026-12-10T07:00:00Z", method: "HEAD", status: 200, path: validPath },
      { timestamp: "2026-12-10T08:00:00Z", method: "GET", status: 404, path: validPath },
      { timestamp: "2026-12-10T09:00:00Z", method: "GET", status: 200, path: "/index/we/ft/weft" },
      { timestamp: "2026-12-10T10:00:00Z", method: "GET", status: 200, path: validPath, is_probe: true },
      { timestamp: "2026-12-10T11:00:00Z", method: "GET", status: 200, path: `/archives/weft/1.0.0/${"0".repeat(64)}.tar.gz` },
    ];

    const run1 = await importDownloadBuckets(db, records);
    expect(run1.accepted).toBe(2);
    expect(run1.excluded).toBe(9);
    expect(run1.buckets).toEqual([
      { bucket_date: "2026-12-10", package_name: "weft", version: "1.0.0", download_count: 2 },
    ]);

    // Rerun same window -> identical total.
    const run2 = await importDownloadBuckets(db, records);
    expect(run2.buckets[0]?.download_count).toBe(2);

    // Late complete window for same UTC day replaces prior total (does not sum 2 + 5 = 7).
    const lateRecords = [
      ...records.slice(0, 2),
      { timestamp: "2026-12-10T12:00:00Z", method: "GET", status: 200, path: validPath },
      { timestamp: "2026-12-10T13:00:00Z", method: "GET", status: 200, path: validPath },
      { timestamp: "2026-12-10T14:00:00Z", method: "GET", status: 200, path: validPath },
    ];
    const run3 = await importDownloadBuckets(db, lateRecords);
    expect(run3.buckets[0]?.download_count).toBe(5);
    await invalidatePackageEdgeCache(env, "weft");

    const after = (await (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/weft")).json()) as {
      downloads_status: string;
      package: { downloads: number };
      versions: Array<{ version: string; downloads: number }>;
    };
    expect(after.downloads_status).toBe("available");
    expect(after.package.downloads).toBe(5);
    expect(after.versions.find((v) => v.version === "1.0.0")?.downloads).toBe(5);
  });

  it("B1/B2/B4: serves exact-release JSON, docs states, advisories, owner deprecation+audit, SPA 404s, and private auth cache headers", async () => {
    const alice = await seedUserAndToken(6001, "alice", ["publish", "yank", "owner"]);
    const bob = await seedUserAndToken(6002, "bob", ["publish", "yank", "owner"]);

    const v1 = await publishPkg(alice.token, "loom", "1.0.0", {
      description: "Loom 1.0",
      license: "MIT",
      readme: "# Loom 1.0",
      features: { di: [] },
    });
    await publishPkg(alice.token, "loom", "1.1.0", {
      description: "Loom 1.1",
      license: "Apache-2.0",
      readme: "# Loom 1.1",
      features: { di: [], async: [] },
    });

    await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/loom/1.0.0/yank", {
      method: "POST",
      headers: { authorization: `Bearer ${alice.token}`, "content-type": "application/json" },
      body: JSON.stringify({ reason: "old release" }),
    });

    // Exact-release endpoint works for old & yanked version with whitelisted shape.
    const exactResp = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/loom/versions/1.0.0");
    expect(exactResp.status).toBe(200);
    expect(exactResp.headers.get("cache-control")).toBe("public, max-age=60");
    const exactJson = (await exactResp.json()) as Record<string, unknown>;
    expect(exactJson).toMatchObject({
      name: "loom",
      version: "1.0.0",
      recommended_stable: "1.1.0",
      latest_preview: null,
      all_yanked: false,
      yanked: true,
      yanked_reason: "old release",
      description: "Loom 1.0",
      license: "MIT",
      readme_md: "# Loom 1.0",
      archive_sha256: v1.archive_sha256,
      downloads_status: "unavailable",
      features: { di: [] },
    });
    expect(exactJson["manifest_json"]).toBeUndefined();
    expect(exactJson["published_by"]).toBeUndefined();

    // Unknown package/version -> 404, malformed -> 400.
    expect((await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/missing_pkg/versions/1.0.0")).status).toBe(404);
    expect((await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/loom/versions/9.9.9")).status).toBe(404);
    expect((await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/INVALID/versions/1.0.0")).status).toBe(400);
    expect((await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/loom/versions/not-semver")).status).toBe(400);

    // Docs endpoint default state + populated state + 404.
    const docsDefault = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/loom/versions/1.1.0/docs");
    expect(docsDefault.status).toBe(200);
    expect(await docsDefault.json()).toMatchObject({
      package_name: "loom",
      version: "1.1.0",
      state: "not_built",
      index_url: null,
    });
    expect((await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/loom/versions/9.9.9/docs")).status).toBe(404);

    const db = createDb(env.DB);
    await db.insert(docBuilds).values({
      packageName: "loom",
      version: "1.1.0",
      state: "ready",
      compilerVersion: "agni 0.9.0",
      generatorVersion: "agnidoc 0.1.0",
      indexUrl: "https://docs.agnilang.org/loom/1.1.0/index.html",
      summary: "Built 12 items",
      updatedAt: "2026-12-12T00:00:00.000Z",
    });
    const docsReady = (await (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/loom/versions/1.1.0/docs")).json()) as {
      state: string;
      index_url: string;
    };
    expect(docsReady.state).toBe("ready");
    expect(docsReady.index_url).toBe("https://docs.agnilang.org/loom/1.1.0/index.html");

    // Advisories endpoint exposes only published & withdrawn (never draft).
    await db.insert(advisories).values([
      {
        id: "AGNI-SA-2026-0001",
        packageName: "loom",
        affectedVersions: "<1.1.0",
        patchedVersions: ">=1.1.0",
        severity: "high",
        title: "Published advisory",
        summary: "Upgrade to 1.1.0",
        state: "published",
        publishedAt: "2026-12-10T00:00:00.000Z",
        updatedAt: "2026-12-10T00:00:00.000Z",
      },
      {
        id: "AGNI-SA-2026-0002",
        packageName: "loom",
        affectedVersions: "<1.0.0",
        severity: "low",
        title: "Withdrawn advisory",
        summary: "False positive",
        state: "withdrawn",
        withdrawnAt: "2026-12-11T00:00:00.000Z",
        updatedAt: "2026-12-11T00:00:00.000Z",
      },
      {
        id: "AGNI-SA-2026-0003",
        packageName: "loom",
        affectedVersions: "*",
        severity: "critical",
        title: "Secret draft",
        summary: "Embargoed",
        state: "draft",
        updatedAt: "2026-12-12T00:00:00.000Z",
      },
      {
        id: "AGNI-SA-2026-0004",
        packageName: "loom",
        affectedVersions: "*",
        severity: "medium",
        title: "Reported issue",
        summary: "Under triage",
        state: "reported",
        updatedAt: "2026-12-12T01:00:00.000Z",
      },
      {
        id: "AGNI-SA-2026-0005",
        packageName: "loom",
        affectedVersions: "*",
        severity: "high",
        title: "Reviewed issue",
        summary: "Pending publication",
        state: "reviewed",
        updatedAt: "2026-12-12T02:00:00.000Z",
      },
    ]);
    const advResp = await SELF.fetch("https://pkg.agnilang.org/api/v1/advisories");
    expect(advResp.status).toBe(200);
    const advJson = (await advResp.json()) as { advisories: Array<{ id: string; state: string }> };
    expect(advJson.advisories.map((a) => a.id).sort()).toEqual(["AGNI-SA-2026-0001", "AGNI-SA-2026-0002"]);

    // Owner deprecation & audit log (distinct from yank).
    const depForbid = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/loom/deprecation", {
      method: "PUT",
      headers: { authorization: `Bearer ${bob.token}`, "content-type": "application/json" },
      body: JSON.stringify({ reason: "nope" }),
    });
    expect(depForbid.status).toBe(403);

    const depOk = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/loom/deprecation", {
      method: "PUT",
      headers: { authorization: `Bearer ${alice.token}`, "content-type": "application/json" },
      body: JSON.stringify({ reason: "Use new_loom instead", replacement_package: "new_loom" }),
    });
    expect(depOk.status).toBe(200);
    expect(await depOk.json()).toMatchObject({
      name: "loom",
      deprecated: true,
      reason: "Use new_loom instead",
      replacement_package: "new_loom",
    });

    // Deprecation must NOT mark 1.1.0 yanked.
    const exact110 = (await (await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/loom/versions/1.1.0")).json()) as {
      yanked: boolean;
      deprecation: { reason: string; replacement_package: string } | null;
      advisories: Array<{ id: string }>;
    };
    expect(exact110.yanked).toBe(false);
    expect(exact110.deprecation?.reason).toBe("Use new_loom instead");
    expect(exact110.advisories.map((a) => a.id).sort()).toEqual(["AGNI-SA-2026-0001", "AGNI-SA-2026-0002"]);

    const depDel = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/loom/deprecation", {
      method: "DELETE",
      headers: { authorization: `Bearer ${alice.token}` },
    });
    expect(depDel.status).toBe(200);
    expect(await depDel.json()).toMatchObject({ name: "loom", deprecated: false });

    const depAudits = await db.select().from(auditLogs).all();
    expect(depAudits.map((a) => a.action)).toEqual(["pkg.deprecate", "pkg.undeprecate"]);

    // SPA HTML routes return 200 for valid packages/versions and real HTTP 404 for unknown ones.
    const spaEnv = createMockAssetsEnv();
    expect((await handleRequest(new Request("https://pkg.agnilang.org/packages/loom/1.1.0"), spaEnv)).status).toBe(200);
    expect((await handleRequest(new Request("https://pkg.agnilang.org/packages/loom/1.1.0/docs"), spaEnv)).status).toBe(200);
    expect((await handleRequest(new Request("https://pkg.agnilang.org/packages/loom/9.9.9"), spaEnv)).status).toBe(404);
    expect((await handleRequest(new Request("https://pkg.agnilang.org/packages/loom/9.9.9/docs"), spaEnv)).status).toBe(404);
    expect((await handleRequest(new Request("https://pkg.agnilang.org/packages/no_such_pkg"), spaEnv)).status).toBe(404);

    // Auth endpoints enforce Cache-Control: private, no-store.
    const whoami = await SELF.fetch("https://pkg.agnilang.org/api/v1/whoami", {
      headers: { authorization: `Bearer ${alice.token}` },
    });
    expect(whoami.status).toBe(200);
    expect(whoami.headers.get("cache-control")).toBe("private, no-store");

    const unauthMe = await SELF.fetch("https://pkg.agnilang.org/api/v1/me");
    expect(unauthMe.status).toBe(401);
    expect(unauthMe.headers.get("cache-control")).toBe("private, no-store");

    // SEO HTML injection does not expand `$` replacement patterns (e.g., `$&`, `$$`, `$1`).
    await publishPkg(alice.token, "dollar_pkg", "1.0.0", {
      description: "Costs $& or $$ or $1 literal",
    });
    const dollarHtml = await (
      await handleRequest(new Request("https://pkg.agnilang.org/packages/dollar_pkg"), spaEnv)
    ).text();
    expect(dollarHtml).toContain("Costs $&amp; or $$ or $1 literal");
  });
});
