import { env, SELF } from "cloudflare:test";
import { beforeEach, describe, expect, it } from "vitest";
import { writeSparseIndexCas } from "../src/index_gen.js";
import type { Env } from "../src/types.js";
import { buildPackageTarGz, seedUserAndToken, setupCleanDbAndStorage } from "./helpers.js";

describe("registry yank, owners, search, rate limit, and CAS index updates", () => {
  beforeEach(async () => {
    await setupCleanDbAndStorage();
  });

  it("handles yank/unyank preserving immutable R2 archive, owner rules, search, and info", async () => {
    const alice = await seedUserAndToken(2001, "alice", ["publish", "yank", "owner"]);
    const bob = await seedUserAndToken(2002, "bob", ["publish", "yank", "owner"]);

    const gz = await buildPackageTarGz([
      { name: "agni.toml", content: '[package]\nname = "loom"\nversion = "0.1.0"\ndescription = "DI host"\n' },
      { name: "src/lib.agni", content: "module lib;\n" },
    ]);
    const pub = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/loom/0.1.0", {
      method: "PUT",
      headers: { authorization: `Bearer ${alice.token}` },
      body: gz,
    });
    expect(pub.status).toBe(201);
    const { archive_sha256 } = (await pub.json()) as { archive_sha256: string };
    const archKey = `archives/loom/0.1.0/${archive_sha256}.tar.gz`;

    // Yank updates sparse index but keeps R2 archive intact.
    const yankResp = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/loom/0.1.0/yank", {
      method: "POST",
      headers: {
        authorization: `Bearer ${alice.token}`,
        "content-type": "application/json",
      },
      body: JSON.stringify({ reason: "CVE-2026-0001" }),
    });
    expect(yankResp.status).toBe(200);
    expect(await env.STATIC_BUCKET.head(archKey)).not.toBeNull();

    const yankedIdx = JSON.parse(
      (await (await env.STATIC_BUCKET.get("index/lo/om/loom"))!.text()).trim(),
    ) as { yanked: boolean };
    expect(yankedIdx.yanked).toBe(true);

    // Unyank restores yanked: false.
    const unyankResp = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/loom/0.1.0/unyank", {
      method: "POST",
      headers: { authorization: `Bearer ${alice.token}` },
    });
    expect(unyankResp.status).toBe(200);
    const unyankedIdx = JSON.parse(
      (await (await env.STATIC_BUCKET.get("index/lo/om/loom"))!.text()).trim(),
    ) as { yanked: boolean };
    expect(unyankedIdx.yanked).toBe(false);

    // Owner management: refuse removing last owner, allow adding + removing second owner.
    const delLast = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/loom/owners/alice", {
      method: "DELETE",
      headers: { authorization: `Bearer ${alice.token}` },
    });
    expect(delLast.status).toBe(400);

    const addBob = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/loom/owners", {
      method: "POST",
      headers: {
        authorization: `Bearer ${alice.token}`,
        "content-type": "application/json",
      },
      body: JSON.stringify({ github_login: "bob" }),
    });
    expect(addBob.status).toBe(201);

    const search = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages?q=loom");
    expect(search.status).toBe(200);
    expect(((await search.json()) as { packages: Array<{ name: string }> }).packages[0]!.name).toBe("loom");

    // Backslash in search query must be escaped rather than escaping the trailing LIKE wildcard.
    const slashSearch = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages?q=%5C");
    expect(slashSearch.status).toBe(200);
    expect(((await slashSearch.json()) as { packages: Array<{ name: string }> }).packages.length).toBe(0);

    const info = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/loom");
    expect(info.status).toBe(200);
    const infoJson = (await info.json()) as { owners: string[]; versions: Array<{ version: string }> };
    expect(infoJson.owners).toEqual(["alice", "bob"]);
    expect(infoJson.versions[0]!.version).toBe("0.1.0");

    const delAlice = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/loom/owners/alice", {
      method: "DELETE",
      headers: { authorization: `Bearer ${bob.token}` },
    });
    expect(delAlice.status).toBe(200);
  });

  it("enforces publish rate limit (429 with Retry-After) and retries R2 CAS precondition conflicts", async () => {
    const alice = await seedUserAndToken(2003, "rateuser", ["publish"]);

    // Seed package with 1.0.0 then test CAS retry on simulated concurrent R2 overwrite.
    const gz = await buildPackageTarGz([
      { name: "agni.toml", content: '[package]\nname = "cas_pkg"\nversion = "1.0.0"\n' },
      { name: "src/lib.agni", content: "module lib;\n" },
    ]);
    const p = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/cas_pkg/1.0.0", {
      method: "PUT",
      headers: { authorization: `Bearer ${alice.token}` },
      body: gz,
    });
    expect(p.status).toBe(201);

    // Simulate one ETag mismatch on first put() attempt via wrapper Bucket: CAS retries cleanly!
    const origBucket = env.STATIC_BUCKET;
    // Simulate concurrent cold ensureConfigJson race (head null -> put throws 412 after peer writes config.json).
    let configHeads = 0;
    const coldRaceBucket = {
      head: async (k: string) => {
        if (k === "config.json") {
          configHeads++;
          if (configHeads === 1) return null;
        }
        return origBucket.head(k);
      },
      put: async (k: string, val: unknown, opts?: R2PutOptions) => {
        if (k === "config.json") {
          throw new Error("PreconditionFailed: 412");
        }
        return origBucket.put(k, val as ReadableStream | ArrayBuffer | string, opts);
      },
    } as unknown as R2Bucket;
    await writeSparseIndexCas({ ...env, STATIC_BUCKET: coldRaceBucket } as Env, "cas_pkg");

    let putCalls = 0;
    const racingBucket = {
      head: (k: string) => origBucket.head(k),
      put: async (k: string, val: unknown, opts?: R2PutOptions) => {
        putCalls++;
        if (putCalls === 1 && k === "index/ca/s_/cas_pkg") {
          return null;
        }
        return origBucket.put(k, val as ReadableStream | ArrayBuffer | string, opts);
      },
    } as unknown as R2Bucket;
    await writeSparseIndexCas({ ...env, STATIC_BUCKET: racingBucket } as Env, "cas_pkg");
    expect(putCalls).toBe(2);

    // Trigger newpkg daily cap (3 new packages per 24h) -> 4th new package returns 429 + Retry-After.
    for (const pkgName of ["pkg_two", "pkg_three"]) {
      const g = await buildPackageTarGz([
        { name: "agni.toml", content: `[package]\nname = "${pkgName}"\nversion = "0.1.0"\n` },
        { name: "src/lib.agni", content: "module lib;\n" },
      ]);
      const r = await SELF.fetch(`https://pkg.agnilang.org/api/v1/packages/${pkgName}/0.1.0`, {
        method: "PUT",
        headers: { authorization: `Bearer ${alice.token}` },
        body: g,
      });
      expect(r.status).toBe(201);
    }

    const gz4 = await buildPackageTarGz([
      { name: "agni.toml", content: '[package]\nname = "pkg_four"\nversion = "0.1.0"\n' },
      { name: "src/lib.agni", content: "module lib;\n" },
    ]);
    const r4 = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/pkg_four/0.1.0", {
      method: "PUT",
      headers: { authorization: `Bearer ${alice.token}` },
      body: gz4,
    });
    expect(r4.status).toBe(429);
    expect(r4.headers.get("retry-after")).not.toBeNull();
  });
});
