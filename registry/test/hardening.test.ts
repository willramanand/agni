import { utf8ToBytes } from "@noble/hashes/utils.js";
import { env, SELF } from "cloudflare:test";
import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import { treeChecksumHex } from "../src/blake3.js";
import { flushPendingDownloads } from "../src/publish.js";
import { enforceRateLimit, pruneExpiredState } from "../src/rate_limit.js";
import { createDb } from "../src/schema.js";
import { MAX_ENTRIES, streamParseValidateAndHashTarGz } from "../src/tar.js";
import {
  buildPackageTarGz,
  buildRawTar,
  gzipBytes,
  mockGitHubOAuth,
  seedUserAndToken,
  setupCleanDbAndStorage,
} from "./helpers.js";

const LIB_AGNI = "module lib;\npub fn ok(): i32 { return 1; }\n";

describe("registry Phase 3 & 4 hardening regressions", () => {
  beforeEach(async () => {
    await setupCleanDbAndStorage();
  });

  afterEach(() => {
    vi.restoreAllMocks();
  });

  it("serves /config.json with ETag, Cache-Control, 304 If-None-Match, and zero R2 get() calls", async () => {
    const getSpy = vi.spyOn(env.STATIC_BUCKET, "get");

    const resp = await SELF.fetch("https://pkg.agnilang.org/config.json");
    expect(resp.status).toBe(200);
    expect(resp.headers.get("cache-control")).toBe("public, max-age=300, stale-while-revalidate=3600");
    const etag = resp.headers.get("etag");
    expect(etag).not.toBeNull();
    expect(getSpy).toHaveBeenCalledTimes(0);

    const cond = await SELF.fetch("https://pkg.agnilang.org/config.json", {
      headers: { "if-none-match": etag! },
    });
    expect(cond.status).toBe(304);
    expect(cond.headers.get("etag")).toBe(etag);
    expect(getSpy).toHaveBeenCalledTimes(0);
  });

  it("fast-fails unowned (403) and duplicate version (409) publishes before gunzip/tar parsing", async () => {
    const alice = await seedUserAndToken(4001, "alice_ff", ["publish"]);
    const bob = await seedUserAndToken(4002, "bob_ff", ["publish"]);

    const gz = await buildPackageTarGz([
      {
        name: "agni.toml",
        content: '[package]\nname = "ff_pkg"\nversion = "0.1.0"\nentry = "src/lib.agni"\n',
      },
      { name: "src/lib.agni", content: LIB_AGNI },
    ]);
    const ok = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/ff_pkg/0.1.0", {
      method: "PUT",
      headers: { authorization: `Bearer ${alice.token}` },
      body: gz,
    });
    expect(ok.status).toBe(201);

    // Invalid non-gzip garbage body MUST still return 403 for non-owner and 409 for duplicate version.
    const garbage = utf8ToBytes("NOT_A_GZIP_ARCHIVE");
    const unowned = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/ff_pkg/0.2.0", {
      method: "PUT",
      headers: { authorization: `Bearer ${bob.token}` },
      body: garbage,
    });
    expect(unowned.status).toBe(403);

    const dup = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/ff_pkg/0.1.0", {
      method: "PUT",
      headers: { authorization: `Bearer ${alice.token}` },
      body: garbage,
    });
    expect(dup.status).toBe(409);
  });

  it("rejects PAX 'x' flood exceeding MAX_ENTRIES and truncated/dangling-PAX tar archives", async () => {
    const alice = await seedUserAndToken(4003, "alice_tar", ["publish"]);

    // 1. PAX 'x' flood exceeding MAX_ENTRIES (4096 headers + 1 file).
    const validPax = "6 a=1\n";
    const paxFloodEntries = [
      ...Array.from({ length: MAX_ENTRIES + 1 }, (_, i) => ({
        name: `PaxHeader/p${i}`,
        typeflag: "x",
        content: validPax,
      })),
      {
        name: "agni.toml",
        content: '[package]\nname = "pax_flood"\nversion = "0.1.0"\n',
      },
    ];
    const floodGz = await buildPackageTarGz(paxFloodEntries);
    const floodResp = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/pax_flood/0.1.0", {
      method: "PUT",
      headers: { authorization: `Bearer ${alice.token}` },
      body: floodGz,
    });
    expect(floodResp.status).toBe(400);
    expect(((await floodResp.json()) as { message: string }).message).toContain(String(MAX_ENTRIES));

    // 2. Truncated tar missing EOF zero blocks.
    const rawFull = buildRawTar([
      {
        name: "agni.toml",
        content: '[package]\nname = "trunc_pkg"\nversion = "0.1.0"\n',
      },
      { name: "src/lib.agni", content: LIB_AGNI },
    ]);
    const truncatedRaw = rawFull.subarray(0, rawFull.byteLength - 1024);
    const truncGz = await gzipBytes(truncatedRaw);
    const truncResp = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/trunc_pkg/0.1.0", {
      method: "PUT",
      headers: { authorization: `Bearer ${alice.token}` },
      body: truncGz,
    });
    expect(truncResp.status).toBe(400);

    // 3. Dangling PAX extended header with no following entry.
    const danglingGz = await buildPackageTarGz([
      {
        name: "agni.toml",
        content: '[package]\nname = "dangle_pkg"\nversion = "0.1.0"\n',
      },
      { name: "src/lib.agni", content: LIB_AGNI },
      { name: "PaxHeader/orphan", typeflag: "x", content: validPax },
    ]);
    const dangleResp = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/dangle_pkg/0.1.0", {
      method: "PUT",
      headers: { authorization: `Bearer ${alice.token}` },
      body: danglingGz,
    });
    expect(dangleResp.status).toBe(400);
  });

  it("matches exact agni-git-tree-1 hash in bounded-memory fallback for unsorted archives > 8 MiB", async () => {
    const manifest = '[package]\nname = "big_unsorted"\nversion = "0.1.0"\nentry = "src/lib.agni"\n';
    const bigA = new Uint8Array(5 * 1024 * 1024);
    bigA.fill(0x41);
    const bigZ = new Uint8Array(4 * 1024 * 1024);
    bigZ.fill(0x5a);
    const lib = utf8ToBytes(LIB_AGNI);

    // Reverse/unsorted order exceeding 8 MiB pass-1 retention budget forces batched re-stream path.
    const gz = await buildPackageTarGz([
      { name: "src/z_big.bin", content: bigZ },
      { name: "src/lib.agni", content: lib },
      { name: "src/a_big.bin", content: bigA },
      { name: "agni.toml", content: manifest },
    ]);
    const expected = treeChecksumHex([
      { path: "agni.toml", bytes: utf8ToBytes(manifest) },
      { path: "src/a_big.bin", bytes: bigA },
      { path: "src/lib.agni", bytes: lib },
      { path: "src/z_big.bin", bytes: bigZ },
    ]);
    const res = await streamParseValidateAndHashTarGz(gz);
    expect(res.treeBlake3).toBe(expected);
    expect(res.filePaths.has("src/lib.agni")).toBe(true);
    expect(res.manifestBytes).not.toBeNull();
  });

  it("rejects >64 dependencies, non-https repository/homepage, missing .agni entry, and new GitHub accounts", async () => {
    const alice = await seedUserAndToken(4004, "alice_val", ["publish"]);

    // >64 dependencies rejected with 400.
    const manyDeps = Array.from({ length: 65 }, (_, i) => `dep_${i} = "^1.0.0"`).join("\n");
    const depsGz = await buildPackageTarGz([
      {
        name: "agni.toml",
        content: `[package]\nname = "many_deps"\nversion = "0.1.0"\n\n[dependencies]\n${manyDeps}\n`,
      },
      { name: "src/lib.agni", content: LIB_AGNI },
    ]);
    const depsResp = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/many_deps/0.1.0", {
      method: "PUT",
      headers: { authorization: `Bearer ${alice.token}` },
      body: depsGz,
    });
    expect(depsResp.status).toBe(400);

    // Non-https repository & homepage rejected with 400.
    for (const [label, extra] of [
      ["javascript repository", 'repository = "javascript:alert(1)"'],
      ["http repository", 'repository = "http://example.com/repo"'],
      ["http homepage", 'homepage = "http://example.com"'],
    ] as const) {
      await env.DB.exec("DELETE FROM rate_limits");
      const urlGz = await buildPackageTarGz([
        {
          name: "agni.toml",
          content: `[package]\nname = "bad_url"\nversion = "0.1.0"\n${extra}\n`,
        },
        { name: "src/lib.agni", content: LIB_AGNI },
      ]);
      const resp = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/bad_url/0.1.0", {
        method: "PUT",
        headers: { authorization: `Bearer ${alice.token}` },
        body: urlGz,
      });
      expect(resp.status, label).toBe(400);
    }

    // Missing .agni file rejected with 400.
    const noAgniGz = await buildPackageTarGz([
      {
        name: "agni.toml",
        content: '[package]\nname = "no_agni"\nversion = "0.1.0"\n',
      },
      { name: "README.md", content: "# Hello\n" },
    ]);
    const noAgniResp = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/no_agni/0.1.0", {
      method: "PUT",
      headers: { authorization: `Bearer ${alice.token}` },
      body: noAgniGz,
    });
    expect(noAgniResp.status).toBe(400);

    // Missing declared entry path rejected with 400.
    const badEntryGz = await buildPackageTarGz([
      {
        name: "agni.toml",
        content: '[package]\nname = "bad_entry"\nversion = "0.1.0"\nentry = "src/missing.agni"\n',
      },
      { name: "src/lib.agni", content: LIB_AGNI },
    ]);
    const badEntryResp = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/bad_entry/0.1.0", {
      method: "PUT",
      headers: { authorization: `Bearer ${alice.token}` },
      body: badEntryGz,
    });
    expect(badEntryResp.status).toBe(400);

    // GitHub account younger than 7 days rejected with 403 account_too_new.
    const recentIso = new Date(Date.now() - 2 * 24 * 60 * 60 * 1000).toISOString();
    const newbie = await seedUserAndToken(4005, "newbie", ["publish"], recentIso);
    const okGz = await buildPackageTarGz([
      { name: "agni.toml", content: '[package]\nname = "newbie_pkg"\nversion = "0.1.0"\n' },
      { name: "src/lib.agni", content: LIB_AGNI },
    ]);
    const newAcctResp = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/newbie_pkg/0.1.0", {
      method: "PUT",
      headers: { authorization: `Bearer ${newbie.token}` },
      body: okGz,
    });
    expect(newAcctResp.status).toBe(403);
    expect(((await newAcctResp.json()) as { error: string }).error).toBe("account_too_new");
  });

  it("populates reverse_deps on publish, deduplicates unchanged version readme_md, and serves cached ETags", async () => {
    const alice = await seedUserAndToken(4006, "alice_rev", ["publish"]);

    const baseReadme = "# Base Pkg\nDocumentation.\n";
    const baseGz1 = await buildPackageTarGz([
      { name: "agni.toml", content: '[package]\nname = "rev_base"\nversion = "0.1.0"\n' },
      { name: "src/lib.agni", content: LIB_AGNI },
      { name: "README.md", content: baseReadme },
    ]);
    expect(
      (
        await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/rev_base/0.1.0", {
          method: "PUT",
          headers: { authorization: `Bearer ${alice.token}` },
          body: baseGz1,
        })
      ).status,
    ).toBe(201);

    // Publish 0.2.0 with identical README -> versions.readme_md deduplicated to "".
    const baseGz2 = await buildPackageTarGz([
      { name: "agni.toml", content: '[package]\nname = "rev_base"\nversion = "0.2.0"\n' },
      { name: "src/lib.agni", content: LIB_AGNI },
      { name: "README.md", content: baseReadme },
    ]);
    expect(
      (
        await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/rev_base/0.2.0", {
          method: "PUT",
          headers: { authorization: `Bearer ${alice.token}` },
          body: baseGz2,
        })
      ).status,
    ).toBe(201);
    const v2Row = await env.DB.prepare(
      "SELECT readme_md FROM versions WHERE package_name = 'rev_base' AND version = '0.2.0'",
    ).first<{ readme_md: string }>();
    expect(v2Row?.readme_md).toBe("");

    // Publish consumer depending on rev_base (with duplicate alias + self/external exclusion).
    const appGz = await buildPackageTarGz([
      {
        name: "agni.toml",
        content: `[package]
name = "rev_app"
version = "1.0.0"
description = "Depends on rev_base"

[dependencies]
rev_base = "^0.1.0"
base_alias = { package = "rev_base", version = "^0.1.0" }
ext_dep = { version = "^1.0.0", registry = "https://other.example/index" }
`,
      },
      { name: "src/lib.agni", content: LIB_AGNI },
    ]);
    expect(
      (
        await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/rev_app/1.0.0", {
          method: "PUT",
          headers: { authorization: `Bearer ${alice.token}` },
          body: appGz,
        })
      ).status,
    ).toBe(201);

    const revRows = await env.DB.prepare(
      "SELECT dep_name, package_name, version FROM reverse_deps WHERE package_name = 'rev_app'",
    ).all<{ dep_name: string; package_name: string; version: string }>();
    expect(revRows.results).toEqual([{ dep_name: "rev_base", package_name: "rev_app", version: "1.0.0" }]);

    const infoResp = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/rev_base");
    expect(infoResp.status).toBe(200);
    expect(infoResp.headers.get("cache-control")).toBe("public, max-age=60");
    const infoEtag = infoResp.headers.get("etag");
    expect(infoEtag).not.toBeNull();
    const infoJson = (await infoResp.json()) as {
      package: { readme_md: string };
      dependents: Array<{ name: string; latest_version: string; req: string }>;
    };
    expect(infoJson.package.readme_md).toBe(baseReadme);
    expect(infoJson.dependents).toEqual([
      {
        name: "rev_app",
        latest_version: "1.0.0",
        req: "^0.1.0",
        description: "Depends on rev_base",
      },
    ]);

    const info304 = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/rev_base", {
      headers: { "if-none-match": infoEtag! },
    });
    expect(info304.status).toBe(304);

    // List endpoint returns ETag + 304 on If-None-Match.
    const listResp = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages");
    expect(listResp.status).toBe(200);
    expect(listResp.headers.get("cache-control")).toBe("public, max-age=60");
    const listEtag = listResp.headers.get("etag");
    expect(listEtag).not.toBeNull();
    const list304 = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages", {
      headers: { "if-none-match": listEtag! },
    });
    expect(list304.status).toBe(304);
  });

  it("throttles whoami last_used_at writes, enforces 25-token cap, zero-write RL rejection, and prunes expired state", async () => {
    const user = await seedUserAndToken(4007, "alice_auth", ["publish"]);

    // 1. whoami throttles tokens.last_used_at writes to at most once per hour.
    expect(
      (
        await SELF.fetch("https://pkg.agnilang.org/api/v1/whoami", {
          headers: { authorization: `Bearer ${user.token}` },
        })
      ).status,
    ).toBe(200);
    const first = await env.DB.prepare("SELECT last_used_at FROM tokens WHERE id = ?1")
      .bind(user.tokenId)
      .first<{ last_used_at: string | null }>();
    expect(first?.last_used_at).not.toBeNull();

    // Wait briefly so timestamp would differ if rewritten.
    await new Promise((r) => setTimeout(r, 15));
    expect(
      (
        await SELF.fetch("https://pkg.agnilang.org/api/v1/whoami", {
          headers: { authorization: `Bearer ${user.token}` },
        })
      ).status,
    ).toBe(200);
    const second = await env.DB.prepare("SELECT last_used_at FROM tokens WHERE id = ?1")
      .bind(user.tokenId)
      .first<{ last_used_at: string | null }>();
    expect(second?.last_used_at).toBe(first?.last_used_at);

    // 2. POST /api/v1/tokens enforces 25 active tokens per user.
    const startResp = await SELF.fetch("https://pkg.agnilang.org/auth/github/start", { redirect: "manual" });
    const state = new URL(startResp.headers.get("location")!).searchParams.get("state")!;
    mockGitHubOAuth(4007, "alice_auth");
    const cbResp = await SELF.fetch(
      `https://pkg.agnilang.org/auth/github/callback?code=gh_cap&state=${encodeURIComponent(state)}`,
      { redirect: "manual" },
    );
    const cookies = cbResp.headers.getSetCookie();
    const sessionPair = cookies.find((c) => c.startsWith("agni_session="))!.split(";")[0]!;
    const csrfPair = cookies.find((c) => c.startsWith("agni_csrf="))!.split(";")[0]!;
    const csrfVal = csrfPair.slice("agni_csrf=".length);

    // User already has 1 seeded active token; seed 22 more in D1, then mint 2 via API (reaching 25)
    // so RL_AUTH (20/60s) is not tripped before testing the 25-token cap.
    const nowIso = new Date().toISOString();
    for (let i = 0; i < 22; i++) {
      await env.DB.prepare(
        "INSERT INTO tokens (user_id, name, token_prefix, token_hash, scopes, created_at) VALUES (?, ?, ?, ?, ?, ?)",
      )
        .bind(user.userId, `seed_tok_${i}`, `agni_s${i}`, `seedhash_${user.userId}_${i}`, "publish", nowIso)
        .run();
    }
    for (let i = 0; i < 2; i++) {
      const r = await SELF.fetch("https://pkg.agnilang.org/api/v1/tokens", {
        method: "POST",
        headers: {
          cookie: `${sessionPair}; ${csrfPair}`,
          "x-csrf-token": csrfVal,
          "content-type": "application/json",
        },
        body: JSON.stringify({ name: `tok_${i}`, scopes: ["publish"], ttl_days: 7 }),
      });
      expect(r.status).toBe(201);
    }
    const overCap = await SELF.fetch("https://pkg.agnilang.org/api/v1/tokens", {
      method: "POST",
      headers: {
        cookie: `${sessionPair}; ${csrfPair}`,
        "x-csrf-token": csrfVal,
        "content-type": "application/json",
      },
      body: JSON.stringify({ name: "tok_25", scopes: ["publish"], ttl_days: 7 }),
    });
    expect(overCap.status).toBe(403);
    expect(((await overCap.json()) as { error: string }).error).toBe("token_limit_exceeded");

    // 3. Over-limit enforceRateLimit performs 0 extra D1 writes.
    const db = createDb(env.DB);
    await enforceRateLimit(db, "test:rl", 60, 1);
    const beforeRow = await env.DB.prepare("SELECT count FROM rate_limits WHERE bucket_key = 'test:rl'")
      .first<{ count: number }>();
    expect(beforeRow?.count).toBe(1);
    await expect(enforceRateLimit(db, "test:rl", 60, 1)).rejects.toMatchObject({ status: 429 });
    const afterRow = await env.DB.prepare("SELECT count FROM rate_limits WHERE bucket_key = 'test:rl'")
      .first<{ count: number }>();
    expect(afterRow?.count).toBe(1);

    // 4. pruneExpiredState removes expired oauth_states, oauth_codes, device_flows, and stale rate_limits.
    const nowSec = Math.floor(Date.now() / 1000);
    await env.DB.batch([
      env.DB.prepare(
        "INSERT INTO oauth_states (state_hash, pkce_challenge, expires_at) VALUES ('s_exp', 'c', ?1), ('s_live', 'c', ?2)",
      ).bind(nowSec - 10, nowSec + 600),
      env.DB.prepare(
        "INSERT INTO oauth_codes (code_hash, user_id, pkce_challenge, loopback_port, expires_at) VALUES ('c_exp', ?1, 'c', 45123, ?2), ('c_live', ?1, 'c', 45123, ?3)",
      ).bind(user.userId, nowSec - 10, nowSec + 600),
      env.DB.prepare(
        "INSERT INTO device_flows (flow_hash, github_device_code, token_name, scopes, expires_at) VALUES ('f_exp', 'gd', 'cli', 'publish', ?1), ('f_live', 'gd', 'cli', 'publish', ?2)",
      ).bind(nowSec - 10, nowSec + 600),
      env.DB.prepare(
        "INSERT INTO rate_limits (bucket_key, window_start, count) VALUES ('rl_old', ?1, 5), ('rl_new', ?2, 1)",
      ).bind(nowSec - 49 * 3600, nowSec),
      env.DB.prepare(
        "INSERT INTO oidc_nonces (jti_hash, expires_at, consumed_at) VALUES ('n_exp', ?1, ?2), ('n_live', ?3, ?2)",
      ).bind(nowSec - 10, nowSec - 60, nowSec + 600),
    ]);
    const pruned = await pruneExpiredState(db, nowSec);
    expect(pruned).toEqual({
      deletedStates: 1,
      deletedCodes: 1,
      deletedFlows: 1,
      deletedLimits: 1,
      deletedNonces: 1,
    });
  });

  it("caches GET /download 302 redirect and buffers download counts instead of 2 D1 writes per GET", async () => {
    const alice = await seedUserAndToken(4008, "alice_dl", ["publish"]);
    const gz = await buildPackageTarGz([
      { name: "agni.toml", content: '[package]\nname = "dl_pkg"\nversion = "0.1.0"\n' },
      { name: "src/lib.agni", content: LIB_AGNI },
    ]);
    expect(
      (
        await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/dl_pkg/0.1.0", {
          method: "PUT",
          headers: { authorization: `Bearer ${alice.token}` },
          body: gz,
        })
      ).status,
    ).toBe(201);

    const r1 = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/dl_pkg/0.1.0/download", {
      redirect: "manual",
    });
    expect(r1.status).toBe(302);
    expect(r1.headers.get("cache-control")).toBe("public, max-age=60");
    expect(r1.headers.get("location")).toContain("/archives/dl_pkg/0.1.0/");

    const r2 = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/dl_pkg/0.1.0/download", {
      redirect: "manual",
    });
    expect(r2.status).toBe(302);
    expect(r2.headers.get("location")).toBe(r1.headers.get("location"));

    // Counts are buffered in-memory (not written to D1 on every unauth GET).
    const beforeFlush = await env.DB.prepare("SELECT downloads FROM packages WHERE name = 'dl_pkg'").first<{
      downloads: number;
    }>();
    expect(beforeFlush?.downloads).toBe(0);

    // Explicit flush persists all buffered hits accurately in a single batch.
    const flushed = await flushPendingDownloads(createDb(env.DB));
    expect(flushed).toBe(2);

    const afterPkg = await env.DB.prepare("SELECT downloads FROM packages WHERE name = 'dl_pkg'").first<{
      downloads: number;
    }>();
    const afterVer = await env.DB.prepare(
      "SELECT downloads FROM versions WHERE package_name = 'dl_pkg' AND version = '0.1.0'",
    ).first<{ downloads: number }>();
    expect(afterPkg?.downloads).toBe(2);
    expect(afterVer?.downloads).toBe(2);
  });
});
