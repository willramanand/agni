import assert from "node:assert/strict";
import fs from "node:fs";
import path from "node:path";
import { describe, test } from "node:test";
import { fileURLToPath } from "node:url";

import {
  createCatalogLoader,
  groupSearchHits,
  isSafeExternalRegistryUrl,
  isSafeUrl,
  searchAll,
  validateCatalog,
} from "../src/lib/search.ts";
import {
  MAX_PLAYGROUND_SOURCE_BYTES,
  PlaygroundError,
  cancelPlaygroundJob,
  createPlaygroundJob,
} from "../src/lib/playground.ts";
import {
  RELEASE_SNAPSHOTS,
  RELEASE_SNAPSHOT_BY_VERSION,
  checkVersionedPath,
  getReleaseSnapshot,
} from "../src/generated/release-snapshots.ts";
import { ROUTE_REDIRECTS } from "../src/generated/route-inventory.ts";
import { ROUTE_META } from "../src/generated/route-meta.ts";
import { PUBLIC_BENCHMARKS } from "../src/generated/benchmarks-data.ts";
import {
  isDatasetStale,
  scanBenchmarksForLeaks,
  validateBenchmarkPayload,
} from "../src/lib/benchmarks-validation.ts";
import { TOUR_MANIFEST } from "../src/generated/tour-manifest.ts";
import { REPO_EXAMPLES, REPO_EXAMPLE_CATEGORIES } from "../src/generated/repo-examples.ts";
import { CURATED_EXAMPLES, EXAMPLE_BY_SLUG, resolveExample } from "../src/data/examples.ts";
import { RELEASES, getReleaseEntry } from "../src/data/releases.ts";
import { isKnownSpaRoute, sanitizeInternalSubPath } from "../worker/routes.ts";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const siteRoot = path.resolve(__dirname, "..");
const catalogJson = JSON.parse(
  fs.readFileSync(path.join(siteRoot, "src", "data", "registry-catalog.json"), "utf8"),
);

const REQUIRED_PACKAGES = [
  "weft",
  "warp",
  "sql-sqlite",
  "cord",
  "rhift",
  "veyl",
  "seam",
  "validate",
  "knot",
  "skein",
  "jobs",
  "loom",
  "spool",
  "tally",
  "syn",
  "http3",
  "quic",
  "http-conditional",
  "smtp",
  "s3",
  "redis",
  "yaml",
  "sql-wire",
  "sql-odbc",
  "sql-table",
];

const sampleInputs = {
  packages: catalogJson.packages,
  ecosystem: [
    {
      slug: "weft",
      name: "Weft",
      tagline: "Async HTTP web framework",
      description: "Weft provides typed HTTP routing.",
      keywords: ["web framework", "http"],
    },
    {
      slug: "warp",
      name: "Warp",
      tagline: "Typed SQL & query layer",
      description: "Warp sits above SQL drivers.",
      keywords: ["sql", "database"],
    },
    {
      slug: "seam",
      name: "Seam",
      tagline: "Desktop windowing shell",
      description: "Native windows and input.",
      keywords: ["desktop ui", "window"],
    },
    {
      slug: "veyl",
      name: "Veyl",
      tagline: "External typed UIX package",
      description: "Typed UIX interfaces.",
      keywords: ["desktop ui", "uix"],
    },
    {
      slug: "cord",
      name: "Cord",
      tagline: "CLI parser",
      description: "Subcommands and flags.",
      keywords: ["command line", "cli"],
    },
  ],
  examples: [
    {
      slug: "web-api-weft",
      title: "Web API with Weft",
      goal: "Build a web API with Weft.",
      verificationStatus: "local-only",
      keywords: ["web", "weft"],
    },
    {
      slug: "sqlite-warp",
      title: "SQLite with Warp",
      goal: "Use SQLite via Warp.",
      verificationStatus: "local-only",
      keywords: ["sql", "sqlite", "warp"],
    },
    {
      slug: "cli-cord",
      title: "CLI with Cord",
      goal: "Build a command line tool.",
      verificationStatus: "local-only",
      keywords: ["cli", "cord"],
    },
  ],
  docs: [
    {
      slug: "05-ownership",
      num: "05",
      title: "Ownership",
      summary: "Move semantics and scoped borrowing.",
      toc: [{ text: "Borrowing conflicts", id: "borrowing-conflicts" }],
      searchText: "Ownership rules for moving values, borrowing, and sql-free memory safety.",
    },
    {
      slug: "02-toolchain",
      num: "02",
      title: "Toolchain",
      summary: "CLI commands and optional Veyl UIX projects.",
      toc: [{ text: "Optional Veyl UIX projects", id: "optional-veyl-uix-projects" }],
      searchText: "Install and run agni commands for web framework demos.",
    },
  ],
  stdModules: [
    {
      slug: "collection",
      modulePath: "std::collection",
      summary: "Growable lists, maps, and sets.",
    },
  ],
  stdSymbols: [
    {
      name: "ArrayList",
      kind: "struct",
      modulePath: "std::collection",
      slug: "collection",
      itemId: "struct.ArrayList",
      signature: "pub struct ArrayList<T>",
      summary: "Growable heap-backed array list.",
    },
  ],
  errors: [
    {
      code: "E0202",
      severity: "error",
      explanation: "Conflicting loan while a borrow is active.",
      chapters: [{ num: "06" }],
    },
    {
      code: "E0204",
      severity: "error",
      explanation: "Borrowed value escapes its owner.",
      chapters: [{ num: "06" }],
    },
  ],
};

describe("registry catalog fixture", () => {
  test("schema_version is 1 and includes all 25 official packages", () => {
    const validated = validateCatalog(catalogJson);
    assert.ok(validated, "catalog must pass schema validation");
    assert.equal(validated.schema_version, 1);
    const names = new Set(validated.packages.map((p) => p.name));
    assert.equal(validated.packages.length, 25);
    for (const pkg of REQUIRED_PACKAGES) {
      assert.ok(names.has(pkg), `missing official package: ${pkg}`);
    }
    for (const pkg of validated.packages) {
      assert.equal(pkg.official, true);
      assert.equal(pkg.url, `https://pkg.agnilang.org/packages/${pkg.name}`);
      assert.ok(isSafeUrl(pkg.url));
    }
  });
});

describe("search ranking & safety", () => {
  test("exact package name 'weft' ranks weft package first", () => {
    const hits = searchAll("weft", "all", sampleInputs);
    assert.ok(hits.length > 0);
    assert.equal(hits[0].category, "packages");
    assert.equal(hits[0].title, "weft");
  });

  test("synonym 'web framework' ranks Weft at top", () => {
    const hits = searchAll("web framework", "all", sampleInputs);
    assert.ok(hits.length > 0);
    assert.equal(hits[0].title, "weft");
    assert.equal(hits[0].category, "packages");
  });

  test("synonym 'SQL' ranks Warp and sql-sqlite at top", () => {
    const hits = searchAll("SQL", "all", sampleInputs);
    const topPkgNames = hits.filter((h) => h.category === "packages").slice(0, 2).map((h) => h.title);
    assert.deepEqual(topPkgNames, ["warp", "sql-sqlite"]);
  });

  test("synonym 'desktop UI' ranks Seam and Veyl at top", () => {
    const hits = searchAll("desktop UI", "all", sampleInputs);
    const topPkgNames = hits.filter((h) => h.category === "packages").slice(0, 2).map((h) => h.title);
    assert.deepEqual(topPkgNames, ["seam", "veyl"]);
  });

  test("synonym 'command line' ranks Cord at top", () => {
    const hits = searchAll("command line", "all", sampleInputs);
    assert.ok(hits.length > 0);
    assert.equal(hits[0].title, "cord");
    assert.equal(hits[0].category, "packages");
  });

  test("exact error code 'E0202' ranks E0202 diagnostic first", () => {
    const hits = searchAll("E0202", "all", sampleInputs);
    assert.ok(hits.length > 0);
    assert.equal(hits[0].category, "errors");
    assert.equal(hits[0].badge, "E0202");
  });

  test("exact qualified std symbol 'std::collection::ArrayList' ranks ArrayList first", () => {
    const hits = searchAll("std::collection::ArrayList", "all", sampleInputs);
    assert.ok(hits.length > 0);
    assert.equal(hits[0].category, "stdlib");
    assert.equal(hits[0].title, "ArrayList");
    assert.equal(hits[0].subtitle, "std::collection");
  });

  test("rejects unsafe external URLs and allows only internal / or https://pkg.agnilang.org", () => {
    assert.equal(isSafeUrl("/docs/01-tour"), true);
    assert.equal(isSafeUrl("https://pkg.agnilang.org/packages/weft"), true);
    assert.equal(isSafeUrl("//evil.example/path"), false);
    assert.equal(isSafeUrl("javascript:alert(1)"), false);
    assert.equal(isSafeUrl("data:text/html,<script>alert(1)</script>"), false);
    assert.equal(isSafeUrl("http://pkg.agnilang.org/packages/weft"), false);
    assert.equal(isSafeUrl("https://evil.example/packages/weft"), false);
    assert.equal(isSafeUrl("https://user:pass@pkg.agnilang.org/packages/weft"), false);

    const badCatalog = {
      schema_version: 1,
      packages: [
        {
          name: "evil",
          version: "0.1.0",
          description: "Bad URL test",
          category: "web",
          keywords: [],
          official: false,
          url: "https://evil.example/packages/evil",
        },
      ],
    };
    assert.equal(validateCatalog(badCatalog), null);

    const hits = searchAll("evil", "all", {
      ...sampleInputs,
      packages: [
        {
          name: "evil",
          version: "0.1.0",
          description: "Unsafe link should be dropped",
          category: "web",
          keywords: ["evil"],
          official: false,
          url: "javascript:alert(1)",
        },
      ],
    });
    assert.equal(hits.some((h) => h.title === "evil"), false);
  });

  test("registry refresh failure preserves pinned catalog and marks refreshFailed", async () => {
    const loader = createCatalogLoader({
      fallback: catalogJson,
      fetchImpl: async () => {
        throw new Error("network down");
      },
    });
    const state = await loader.refresh();
    assert.equal(state.refreshFailed, true);
    assert.equal(state.source, "pinned");
    assert.equal(state.catalog.packages.length, 25);

    const hits = searchAll("weft", "all", {
      ...sampleInputs,
      packages: state.catalog.packages,
    });
    assert.equal(hits[0].title, "weft");
    const groups = groupSearchHits(hits);
    assert.ok(groups.some((g) => g.category === "packages"));
  });

  test("invalid live catalog response keeps last-known-good catalog", async () => {
    const loader = createCatalogLoader({
      fallback: catalogJson,
      fetchImpl: async () => new Response(JSON.stringify({ schema_version: 99 }), { status: 200 }),
    });
    const state = await loader.refresh();
    assert.equal(state.refreshFailed, true);
    assert.equal(state.catalog.packages.length, 25);
  });

  test("rejects control chars in URLs and internal paths in external package catalog", () => {
    assert.equal(isSafeUrl("/\t/evil.com"), false);
    assert.equal(isSafeUrl("/\n/evil.com"), false);
    assert.equal(isSafeUrl("/\r/evil.com"), false);
    assert.equal(isSafeUrl("https://pkg.agnilang.org/packages/weft\t"), false);
    assert.equal(isSafeExternalRegistryUrl("/packages/weft"), false);
    assert.equal(isSafeExternalRegistryUrl("https://pkg.agnilang.org/packages/weft"), true);

    const internalPkgCatalog = {
      schema_version: 1,
      packages: [
        {
          name: "weft",
          version: "0.3.0",
          description: "Internal path should be rejected",
          category: "web",
          keywords: [],
          official: true,
          url: "/packages/weft",
        },
      ],
    };
    assert.equal(validateCatalog(internalPkgCatalog), null);
  });

  test("refresh rejects empty packages and stale generated_at snapshots", async () => {
    const emptyLoader = createCatalogLoader({
      fallback: catalogJson,
      fetchImpl: async () =>
        new Response(
          JSON.stringify({ schema_version: 1, generated_at: "2027-01-01", packages: [] }),
          { status: 200 },
        ),
    });
    const emptyState = await emptyLoader.refresh();
    assert.equal(emptyState.refreshFailed, true);
    assert.equal(emptyState.catalog.packages.length, 25);

    const staleLoader = createCatalogLoader({
      fallback: catalogJson,
      fetchImpl: async () =>
        new Response(
          JSON.stringify({
            schema_version: 1,
            generated_at: "2020-01-01",
            packages: [catalogJson.packages[0]],
          }),
          { status: 200 },
        ),
    });
    const staleState = await staleLoader.refresh();
    assert.equal(staleState.refreshFailed, true);
    assert.equal(staleState.catalog.packages.length, 25);
  });

  test("SearchModal splits stdSymbols load effect from open-reset effect", () => {
    const src = fs.readFileSync(
      path.join(siteRoot, "src", "components", "SearchModal.tsx"),
      "utf8",
    );
    assert.match(src, /setQuery\(""\);[\s\S]*?\}, \[open\]\);/);
    assert.match(src, /if \(!open \|\| stdSymbols\) return;\s*void loadStdSymbols\(\)/);
  });
});

describe("worker route matcher", () => {
  test("returns true for valid SPA routes and controlled redirects", () => {
    const latestRelease = RELEASES[0].version;
    const snapLatest = RELEASE_SNAPSHOTS[0].version;
    const snapPrev = RELEASE_SNAPSHOTS[1]?.version ?? snapLatest;
    const snapPrevStd = RELEASE_SNAPSHOTS[1]?.stdModules?.[0] ?? "collection";
    const valid = [
      "/",
      "/install",
      "/install/",
      "/tour",
      "/tour/01-getting-started",
      "/docs",
      "/docs/01-tour",
      "/docs/02-toolchain",
      "/manual",
      "/manual/05-ownership",
      "/std",
      "/std/collection",
      "/errors",
      "/errors/E0202",
      "/ecosystem",
      "/ecosystem/weft",
      "/examples",
      "/examples/basics-hello",
      "/examples/hello-world",
      "/releases",
      `/releases/${latestRelease}`,
      "/support",
      "/learn",
      "/play",
      "/why",
      `/v/${snapLatest}`,
      `/v/${snapLatest}/docs/01-tour`,
      `/v/${snapPrev}/std/${snapPrevStd}`,
    ];
    for (const route of valid) {
      assert.equal(isKnownSpaRoute(route), true, `expected valid route: ${route}`);
    }
  });

  test("returns false for unknown paths, nonexistent slugs, and bypass attempts", () => {
    const latestRelease = RELEASES[0].version;
    const invalid = [
      "/nonexistent",
      "/foo/bar",
      "/docs/a/b",
      "/docs/nonexistent-chapter",
      "/tour/a/b",
      "/tour/99-nonexistent",
      "/manual/a/b",
      "/manual/99-nonexistent",
      "/install/extra",
      "/std/nonexistent/deep",
      "/errors/a/b",
      "/errors/E9999",
      "/ecosystem/nonexistent",
      "/ecosystem/weft/extra",
      "/examples/nonexistent",
      "/examples/a/b",
      "/releases/99.99.99",
      `/releases/${latestRelease}/extra`,
      "/v/",
      "/v/99.99.99",
      "/v/toString",
      "/v/../secret",
      "/v/%2e%2e/secret",
      `/v/${latestRelease}/%2fevil.com`,
      "/docs/__proto__",
      "/examples/constructor",
      "/__pages/home.html",
      "/docs/%2e%2e",
      "/docs/%2f%2fevil.com",
      "//docs/01-tour",
      "/docs//01-tour",
      "/docs/%E0%A4%A",
      "/docs/..",
      "/api/v1/catalog.json",
    ];
    for (const route of invalid) {
      assert.equal(isKnownSpaRoute(route), false, `expected 404 route: ${route}`);
    }
  });

  test("sanitizeInternalSubPath blocks encoded/protocol-relative redirects", () => {
    assert.equal(sanitizeInternalSubPath("docs/01-tour"), "/docs/01-tour");
    assert.equal(sanitizeInternalSubPath("%2fevil.com"), "/");
    assert.equal(sanitizeInternalSubPath("/evil.com"), "/");
    assert.equal(sanitizeInternalSubPath("../secret"), "/");
    assert.equal(sanitizeInternalSubPath("%2e%2e/secret"), "/");
    assert.equal(sanitizeInternalSubPath("docs//01-tour"), "/");
    assert.equal(sanitizeInternalSubPath("docs/\tevil"), "/");
    assert.equal(sanitizeInternalSubPath(undefined), "/");
  });
});

describe("F1/F2 playground execution contract", () => {
  test("rejects source exceeding 64 KiB UTF-8 byte cap", async () => {
    const oversized = "a".repeat(MAX_PLAYGROUND_SOURCE_BYTES + 1);
    await assert.rejects(
      () =>
        createPlaygroundJob({
          action: "check",
          compilerId: "v0.9.0",
          source: oversized,
        }),
      (err) => err instanceof PlaygroundError && err.code === "source_too_large",
    );

    const multibyteOversized = "🔥".repeat(Math.floor(MAX_PLAYGROUND_SOURCE_BYTES / 4) + 1);
    await assert.rejects(
      () =>
        createPlaygroundJob({
          action: "run",
          compilerId: "v0.9.0",
          source: multibyteOversized,
        }),
      (err) => err instanceof PlaygroundError && err.code === "source_too_large",
    );
  });

  test("returns honest unavailable status with isLiveExecution=false when runner disabled", async () => {
    const status = await createPlaygroundJob({
      action: "run",
      compilerId: "v0.9.0",
      sampleId: "hello",
      source: 'fn main(): i32 { return 0; }',
    });
    assert.equal(status.state, "unavailable");
    assert.equal(status.isLiveExecution, false);
    assert.equal(status.stdout, "");
    assert.equal(status.exitCode, null);
    assert.equal(status.compilerId, "v0.9.0");
    assert.match(status.stderr, /disabled/i);
  });

  test("supports AbortSignal cancellation and cancelPlaygroundJob", async () => {
    const controller = new AbortController();
    controller.abort();
    const status = await createPlaygroundJob(
      {
        action: "check",
        compilerId: "v0.9.0",
        source: "fn main(): i32 { return 0; }",
      },
      { signal: controller.signal },
    );
    assert.equal(status.state, "cancelled");
    assert.equal(status.isLiveExecution, false);

    const cancelled = await cancelPlaygroundJob("job-test-1");
    assert.equal(cancelled.jobId, "job-test-1");
    assert.equal(cancelled.state, "cancelled");
    assert.equal(cancelled.isLiveExecution, false);
  });
});

describe("D1 real multi-release snapshots", () => {
  test("contains real latest two release tags with valid commit SHAs", () => {
    assert.ok(RELEASE_SNAPSHOTS.length >= 2);
    const latestTwo = [RELEASE_SNAPSHOTS[0], RELEASE_SNAPSHOTS[1]];
    for (const entry of latestTwo) {
      assert.ok(entry);
      const snap = RELEASE_SNAPSHOT_BY_VERSION[entry.version];
      assert.ok(snap, `missing release snapshot for ${entry.version}`);
      assert.equal(snap.tag, `v${entry.version}`);
      assert.match(snap.commit, /^[0-9a-f]{40}$/);
      if (snap.date !== "unknown") {
        assert.match(snap.date, /^\d{4}-\d{2}-\d{2}$/);
        assert.ok(snap.manualSlugs.length > 0);
        assert.ok(snap.stdModules.length > 0);
        assert.ok(snap.errorCodes.length > 0);
      }
    }
  });

  test("accurately reports chapter and stdlib module presence/absence across versions", () => {
    assert.ok(RELEASE_SNAPSHOTS.length >= 2);
    const latest = RELEASE_SNAPSHOTS[0];
    const previous = RELEASE_SNAPSHOTS[1];

    const present = checkVersionedPath(latest.version, "/docs/01-tour");
    assert.equal(present.status, latest.manualSlugs.length > 0 ? "present" : "index");

    const absentChapter = checkVersionedPath(previous.version, "/docs/99-nonexistent");
    if (previous.manualSlugs.length > 0) {
      assert.equal(absentChapter.status, "absent");
      assert.equal(absentChapter.nearestIndex, "/docs");
      assert.equal(absentChapter.introducedIn, null);
    } else {
      assert.equal(absentChapter.status, "index");
      assert.equal(absentChapter.nearestIndex, "/docs");
    }

    // Check module introduction if one exists only in latest among indexed snapshots
    const oldest = RELEASE_SNAPSHOTS[RELEASE_SNAPSHOTS.length - 1];
    const addedModule = latest.stdModules.find((m) => !oldest.stdModules.includes(m));
    if (addedModule) {
      assert.equal(checkVersionedPath(latest.version, `/std/${addedModule}`).status, "present");
      const absentInOldest = checkVersionedPath(oldest.version, `/std/${addedModule}`);
      if (oldest.stdModules.length > 0) {
        assert.equal(absentInOldest.status, "absent");
        assert.equal(absentInOldest.nearestIndex, "/std");
        assert.ok(absentInOldest.introducedIn);
        assert.notEqual(absentInOldest.introducedIn, oldest.version);
      } else {
        assert.equal(absentInOldest.status, "index");
        assert.equal(absentInOldest.nearestIndex, "/std");
      }
    }
  });

  test("rejects prototype keys and multi-segment docs/errors suffixes", () => {
    assert.ok(RELEASE_SNAPSHOTS.length >= 1);
    const latest = RELEASE_SNAPSHOTS[0];
    for (const protoKey of ["toString", "constructor", "__proto__", "valueOf"]) {
      assert.equal(getReleaseSnapshot(protoKey), undefined);
      assert.equal(getReleaseEntry(protoKey), undefined);
      assert.equal(checkVersionedPath(protoKey, "/docs/01-tour").status, "unknown-version");
    }
    assert.equal(
      checkVersionedPath(latest.version, "/docs/01-tour/extra").status,
      latest.manualSlugs.length > 0 ? "absent" : "index",
    );
    assert.equal(
      checkVersionedPath(latest.version, "/errors/E0001/extra").status,
      latest.errorCodes.length > 0 ? "absent" : "index",
    );
  });

  test("PlayPage validates diagnostic codes and guards stale job updates", () => {
    const src = fs.readFileSync(
      path.join(siteRoot, "src", "pages", "PlayPage.tsx"),
      "utf8",
    );
    assert.match(src, /const DIAGNOSTIC_CODE_RE = \/\^\[A-Z\]\\d\{4\}\$\/;/);
    assert.match(src, /DIAGNOSTIC_CODE_RE\.test\(d\.code\)/);
    assert.match(src, /if \(abortRef\.current === controller\)\s*\{\s*setJob\(result\);/);
    assert.match(src, /if \(abortRef\.current === controller\)\s*\{\s*abortRef\.current = null;\s*setBusyAction\(null\);/);
  });

  test("gen-release-snapshots returns index when snapshot lists are unindexed", () => {
    const genSrc = fs.readFileSync(
      path.join(siteRoot, "scripts", "gen-release-snapshots.mjs"),
      "utf8",
    );
    assert.match(genSrc, /if \(snap\.manualSlugs\.length === 0\) \{\s*return \{ status: "index"/);
    assert.match(genSrc, /if \(snap\.stdModules\.length === 0\) \{\s*return \{ status: "index"/);
    assert.match(genSrc, /if \(snap\.errorCodes\.length === 0\) \{\s*return \{ status: "index"/);
  });

  test("/play route is registered in routeMeta and sitemap.xml", () => {
    assert.ok(ROUTE_META["/play"], "missing /play in ROUTE_META");
    const sitemap = fs.readFileSync(path.join(siteRoot, "public", "sitemap.xml"), "utf8");
    assert.ok(sitemap.includes("<loc>https://agnilang.org/play</loc>"));
  });
});

describe("Language Tour, Manual alias & repo-backed concise examples", () => {
  test("TOUR_MANIFEST contains 12 lessons and is registered in ROUTE_META and sitemap.xml", () => {
    assert.equal(TOUR_MANIFEST.length, 12);
    assert.equal(TOUR_MANIFEST[0].slug, "01-getting-started");
    assert.equal(TOUR_MANIFEST[11].slug, "12-cleanup-and-concurrency");
    assert.ok(ROUTE_META["/tour"], "missing /tour in ROUTE_META");
    assert.equal(ROUTE_REDIRECTS["/manual"], "/docs", "missing /manual -> /docs in ROUTE_REDIRECTS");
    assert.ok(
      ROUTE_META["/tour/01-getting-started"],
      "missing /tour/01-getting-started in ROUTE_META",
    );
    const sitemap = fs.readFileSync(path.join(siteRoot, "public", "sitemap.xml"), "utf8");
    assert.ok(sitemap.includes("<loc>https://agnilang.org/tour</loc>"));
    assert.ok(sitemap.includes("<loc>https://agnilang.org/tour/01-getting-started</loc>"));
    for (const lesson of TOUR_MANIFEST) {
      assert.ok(lesson.title.length > 0);
      assert.ok(!/^\d+\.\s/.test(lesson.title), `unexpected numeric prefix in ${lesson.title}`);
      assert.ok(ROUTE_META[`/tour/${lesson.slug}`], `missing ROUTE_META for /tour/${lesson.slug}`);
    }
  });

  test("REPO_EXAMPLES includes all 31 concise samples across 6 categories and preserves legacy aliases", () => {
    assert.equal(REPO_EXAMPLE_CATEGORIES.length, 6);
    assert.deepEqual(
      REPO_EXAMPLE_CATEGORIES.map((c) => c.id),
      ["basics", "data", "errors", "memory", "abstractions", "systems"],
    );
    assert.equal(REPO_EXAMPLES.length, 31);
    assert.equal(CURATED_EXAMPLES.length, 34);
    for (const ex of REPO_EXAMPLES) {
      assert.ok(ex.title.length > 0);
      assert.ok(ex.summary.length > 0);
      assert.ok(ex.code.includes("module "));
      assert.ok(ex.command.startsWith("agni "));
      assert.ok(ROUTE_META[`/examples/${ex.slug}`], `missing ROUTE_META for /examples/${ex.slug}`);
    }
    const sitemap = fs.readFileSync(path.join(siteRoot, "public", "sitemap.xml"), "utf8");
    assert.ok(sitemap.includes("<loc>https://agnilang.org/examples/basics-hello</loc>"));
    for (const showcase of ["web-api-weft", "sqlite-warp", "cli-cord"]) {
      assert.ok(EXAMPLE_BY_SLUG[showcase], `missing showcase slug: ${showcase}`);
      assert.equal(EXAMPLE_BY_SLUG[showcase].category, "packages");
    }
    for (const legacy of [
      "hello-world",
      "values-inference",
      "structs-interfaces",
      "ownership",
      "error-handling",
    ]) {
      assert.ok(resolveExample(legacy), `missing legacy example alias: ${legacy}`);
    }
    assert.equal(resolveExample("toString"), undefined);
    assert.equal(resolveExample("__proto__"), undefined);
  });

  test("searchAll indexes Tour lessons and concise repo examples by category and title", () => {
    const inputs = {
      ...sampleInputs,
      tour: TOUR_MANIFEST,
      examples: CURATED_EXAMPLES.map((ex) => ({
        slug: ex.slug,
        title: ex.title,
        goal: ex.goal,
        category: ex.category,
        filename: ex.filename,
        verificationStatus: ex.verificationStatus,
        keywords: ex.keywords,
      })),
    };
    const tourHits = searchAll("getting started", "tour", inputs);
    assert.ok(tourHits.length > 0);
    assert.equal(tourHits[0].category, "tour");
    assert.equal(tourHits[0].to, "/tour/01-getting-started");

    const allTourHits = searchAll("borrowing", "all", inputs);
    assert.ok(allTourHits.some((h) => h.category === "tour" && h.to === "/tour/09-borrowing"));

    const exampleHits = searchAll("linear types", "examples", inputs);
    assert.ok(exampleHits.length > 0);
    assert.equal(exampleHits[0].to, "/examples/memory-linear-types");

    const catHits = searchAll("memory", "examples", inputs, 40);
    assert.ok(catHits.some((h) => h.to === "/examples/memory-ownership-move"));
    assert.ok(catHits.some((h) => h.to === "/examples/memory-borrowing-from"));
    assert.ok(catHits.some((h) => h.to === "/examples/memory-defer-drop"));
  });

  test("DocMarkdown supports basePath and cross-rewrites between tour and manual", () => {
    const src = fs.readFileSync(
      path.join(siteRoot, "src", "components", "DocMarkdown.tsx"),
      "utf8",
    );
    assert.match(src, /basePath\s*=\s*"\/docs"/);
    assert.match(src, /\\\.\\\.\\\/manual/);
    assert.match(src, /\\\.\\\.\\\/tour/);
    const tourSrc = fs.readFileSync(path.join(siteRoot, "src", "pages", "TourPage.tsx"), "utf8");
    assert.match(tourSrc, /basePath="\/tour"/);
  });
});

describe("I09 public benchmarks manifest & redaction gates", () => {
  test("generated PUBLIC_BENCHMARKS passes schema, leak scan, and route inventory checks", () => {
    assert.deepEqual(validateBenchmarkPayload(PUBLIC_BENCHMARKS), []);
    assert.deepEqual(scanBenchmarksForLeaks(PUBLIC_BENCHMARKS), []);
    assert.ok(ROUTE_META["/benchmarks"], "missing /benchmarks route meta");
    assert.ok(ROUTE_META["/benchmarks/methodology"], "missing /benchmarks/methodology route meta");
    for (const run of PUBLIC_BENCHMARKS.runs) {
      assert.ok(ROUTE_META[`/benchmarks/runs/${run.id}`], `missing route meta for run ${run.id}`);
    }
  });

  test("rejects corrupted schema, duplicate run IDs, unsupported profile, and private-path canary", () => {
    const cloned = structuredClone(PUBLIC_BENCHMARKS);
    cloned.schema = "broken/0";
    assert.ok(validateBenchmarkPayload(cloned).some((e) => e.includes("unsupported schema")));

    const dup = structuredClone(PUBLIC_BENCHMARKS);
    dup.runs.push(structuredClone(dup.runs[0]));
    assert.ok(validateBenchmarkPayload(dup).some((e) => e.includes("duplicate run id")));

    const badProfile = structuredClone(PUBLIC_BENCHMARKS);
    badProfile.runs[0].groups[0].profile = "O99-invalid";
    assert.ok(validateBenchmarkPayload(badProfile).some((e) => e.includes("unsupported profile")));

    const canary = structuredClone(PUBLIC_BENCHMARKS);
    canary.runs[0].notes = "leaked C:\\Users\\secretuser\\private\\repo";
    assert.ok(validateBenchmarkPayload(canary).some((e) => e.includes("private absolute user path")));

    const xss = structuredClone(PUBLIC_BENCHMARKS);
    xss.runs[0].notes = "<script>alert(1)</script>";
    assert.ok(validateBenchmarkPayload(xss).some((e) => e.includes("unsafe HTML/script")));
  });

  test("flags datasets older than 90 days as stale", () => {
    const now = new Date("2027-06-01T00:00:00Z");
    assert.equal(isDatasetStale("2026-12-28T00:00:00Z", now), true);
    assert.equal(isDatasetStale("2027-05-01T00:00:00Z", now), false);
  });
});
