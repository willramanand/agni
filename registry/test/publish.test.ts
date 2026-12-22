import { blake3 } from "@noble/hashes/blake3.js";
import { bytesToHex, utf8ToBytes } from "@noble/hashes/utils.js";
import { env, SELF } from "cloudflare:test";
import { beforeEach, describe, expect, it } from "vitest";
import { buildPackageTarGz, buildRawTar, gzipBytes, seedUserAndToken, setupCleanDbAndStorage } from "./helpers.js";

const VALID_TOML_010 = `[package]
name = "knot"
version = "0.1.0"
description = "Auth toolkit"
license = "MIT"
entry = "src/lib.agni"
`;

const LIB_CX = `module lib;
pub fn ping(): i32 { return 1; }
`;

describe("registry publish, SemVer sparse index, and archive security", () => {
  beforeEach(async () => {
    await setupCleanDbAndStorage();
  });

  it("publishes valid archive, verifies exact agni-git-tree-1 blake3 checksum, and sorts sparse index SemVer-first", async () => {
    const alice = await seedUserAndToken(1001, "alice", ["publish", "yank", "owner"]);
    const gz = await buildPackageTarGz([
      { name: "src/lib.agni", content: LIB_CX },
      { name: "agni.toml", content: VALID_TOML_010 },
    ]);

    // Expected BLAKE3 matching src/package/git/Process.cpp (`"agni-git-tree-1\n"` + sorted `name\0size\0bytes`).
    const tBytes = utf8ToBytes(VALID_TOML_010);
    const lBytes = utf8ToBytes(LIB_CX);
    const expectedTree = bytesToHex(
      blake3
        .create({})
        .update(utf8ToBytes("agni-git-tree-1\n"))
        .update(utf8ToBytes(`agni.toml\0${tBytes.byteLength}\0`))
        .update(tBytes)
        .update(utf8ToBytes(`src/lib.agni\0${lBytes.byteLength}\0`))
        .update(lBytes)
        .digest(),
    );

    const put1 = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/knot/0.1.0", {
      method: "PUT",
      headers: { authorization: `Bearer ${alice.token}` },
      body: gz,
    });
    expect(put1.status).toBe(201);
    const p1Json = (await put1.json()) as {
      tree_blake3: string;
      archive_sha256: string;
      index_key: string;
    };
    expect(p1Json.tree_blake3).toBe(expectedTree);
    expect(p1Json.index_key).toBe("index/kn/ot/knot");

    // Duplicate publish MUST fail 409 immutable.
    const dup = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/knot/0.1.0", {
      method: "PUT",
      headers: { authorization: `Bearer ${alice.token}` },
      body: gz,
    });
    expect(dup.status).toBe(409);

    // Publish pre-release 0.1.0-alpha.1 AFTER 0.1.0; sparse index MUST order 0.1.0-alpha.1 BEFORE 0.1.0!
    const preToml = `[package]
name = "knot"
version = "0.1.0-alpha.1"
entry = "src/lib.agni"
`;
    const gzPre = await buildPackageTarGz([
      { name: "agni.toml", content: preToml },
      { name: "src/lib.agni", content: LIB_CX },
    ]);
    const putPre = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/knot/0.1.0-alpha.1", {
      method: "PUT",
      headers: { authorization: `Bearer ${alice.token}` },
      body: gzPre,
    });
    expect(putPre.status).toBe(201);

    const idxObj = await env.STATIC_BUCKET.get("index/kn/ot/knot");
    expect(idxObj).not.toBeNull();
    const lines = (await idxObj!.text()).trim().split("\n").map((l: string) => JSON.parse(l) as { vers: string });
    expect(lines.map((l: { vers: string }) => l.vers)).toEqual(["0.1.0-alpha.1", "0.1.0"]);

    const cfgObj = await env.STATIC_BUCKET.get("config.json");
    expect(cfgObj).not.toBeNull();
    expect(((await cfgObj!.json()) as { dl: string }).dl).toBe("https://static.pkg.agnilang.org/archives");
  });

  it("prevents foo-bar / foo_bar canonical squatting and non-owner publishes", async () => {
    const alice = await seedUserAndToken(1001, "alice", ["publish"]);
    const bob = await seedUserAndToken(1002, "bob", ["publish"]);

    const gz1 = await buildPackageTarGz([
      { name: "agni.toml", content: '[package]\nname = "foo-bar"\nversion = "0.1.0"\n' },
      { name: "src/lib.agni", content: LIB_CX },
    ]);
    const ok1 = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/foo-bar/0.1.0", {
      method: "PUT",
      headers: { authorization: `Bearer ${alice.token}` },
      body: gz1,
    });
    expect(ok1.status).toBe(201);

    const gzSquat = await buildPackageTarGz([
      { name: "agni.toml", content: '[package]\nname = "foo_bar"\nversion = "0.1.0"\n' },
      { name: "src/lib.agni", content: LIB_CX },
    ]);
    const squatResp = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/foo_bar/0.1.0", {
      method: "PUT",
      headers: { authorization: `Bearer ${bob.token}` },
      body: gzSquat,
    });
    expect(squatResp.status).toBe(409);
    const leaked = await env.STATIC_BUCKET.list({ prefix: "archives/foo_bar/" });
    expect(leaked.objects.length).toBe(0);

    const gzOtherOwner = await buildPackageTarGz([
      { name: "agni.toml", content: '[package]\nname = "foo-bar"\nversion = "0.2.0"\n' },
      { name: "src/lib.agni", content: LIB_CX },
    ]);
    const forbidResp = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/foo-bar/0.2.0", {
      method: "PUT",
      headers: { authorization: `Bearer ${bob.token}` },
      body: gzOtherOwner,
    });
    expect(forbidResp.status).toBe(403);
  });

  it("rejects tar attacks, Windows reserved names, zip bombs, and path/git deps", async () => {
    const alice = await seedUserAndToken(1001, "alice", ["publish"]);

    const badArchives: Array<{ label: string; gz: () => Promise<Uint8Array<ArrayBuffer>>; expected: number }> = [
      {
        label: "symlink entry",
        gz: () =>
          buildPackageTarGz([
            { name: "agni.toml", content: VALID_TOML_010 },
            { name: "src/evil", typeflag: "2", content: "/etc/passwd" },
          ]),
        expected: 400,
      },
      {
        label: "path traversal",
        gz: () =>
          buildPackageTarGz([
            { name: "agni.toml", content: VALID_TOML_010 },
            { name: "../escape.agni", content: "x" },
          ]),
        expected: 400,
      },
      {
        label: "Windows reserved CON device",
        gz: () =>
          buildPackageTarGz([
            { name: "agni.toml", content: VALID_TOML_010 },
            { name: "src/CON.agni", content: "x" },
          ]),
        expected: 400,
      },
      {
        label: "trailing dot filename",
        gz: () =>
          buildPackageTarGz([
            { name: "agni.toml", content: VALID_TOML_010 },
            { name: "src/foo.", content: "x" },
          ]),
        expected: 400,
      },
      {
        label: "case collision",
        gz: () =>
          buildPackageTarGz([
            { name: "agni.toml", content: VALID_TOML_010 },
            { name: "src/Lib.agni", content: "a" },
            { name: "src/lib.agni", content: "b" },
          ]),
        expected: 400,
      },
      {
        label: ".git directory",
        gz: () =>
          buildPackageTarGz([
            { name: "agni.toml", content: VALID_TOML_010 },
            { name: ".git/config", content: "evil" },
          ]),
        expected: 400,
      },
      {
        label: "path dependency in manifest",
        gz: () =>
          buildPackageTarGz([
            {
              name: "agni.toml",
              content: `${VALID_TOML_010}\n[dependencies]\nlocal = { path = "../local" }\n`,
            },
          ]),
        expected: 400,
      },
      {
        label: "git dependency in manifest",
        gz: () =>
          buildPackageTarGz([
            {
              name: "agni.toml",
              content: `${VALID_TOML_010}\n[dependencies]\ng = { git = "https://example.com/a.git", tag = "v1" }\n`,
            },
          ]),
        expected: 400,
      },
    ];

    for (const tc of badArchives) {
      await env.DB.exec("DELETE FROM rate_limits");
      const body = await tc.gz();
      const resp = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/knot/0.1.0", {
        method: "PUT",
        headers: { authorization: `Bearer ${alice.token}` },
        body,
      });
      expect(resp.status, `case ${tc.label}`).toBe(tc.expected);
    }
  });

  it("rejects invalid UTF-8 tar headers, trailing smuggled tar blocks, and gzip bombs", async () => {
    const bob = await seedUserAndToken(1002, "bob", ["publish"]);
    const cases: Array<{ label: string; gz: () => Promise<Uint8Array<ArrayBuffer>>; expected: number }> = [
      {
        label: "invalid UTF-8 bytes in tar header",
        gz: () =>
          buildPackageTarGz([
            { name: "agni.toml", content: VALID_TOML_010 },
            { name: "src/bad.agni", nameBytes: new Uint8Array([0x73, 0x72, 0x63, 0x2f, 0xff, 0xfe, 0x2e, 0x61, 0x67, 0x6e, 0x69]), content: "x" },
          ]),
        expected: 400,
      },
      {
        label: "trailing smuggled tar entry after EOF zero blocks",
        gz: async () => {
          const validRaw = buildRawTar([{ name: "agni.toml", content: VALID_TOML_010 }]);
          const smuggledRaw = buildRawTar([{ name: "src/smuggled.agni", content: "pub fn evil(): i32 { return 1; }\n" }]);
          const combined = new Uint8Array(validRaw.byteLength + smuggledRaw.byteLength);
          combined.set(validRaw, 0);
          combined.set(smuggledRaw, validRaw.byteLength);
          return gzipBytes(combined);
        },
        expected: 400,
      },
      {
        label: "gzip decompression bomb > 64 MiB",
        gz: async () => gzipBytes(new Uint8Array(65 * 1024 * 1024)),
        expected: 413,
      },
    ];

    for (const tc of cases) {
      const body = await tc.gz();
      const resp = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/knot/0.1.0", {
        method: "PUT",
        headers: { authorization: `Bearer ${bob.token}` },
        body,
      });
      expect(resp.status, `case ${tc.label}`).toBe(tc.expected);
    }
  });

  it("parses multibyte UTF-8 PAX records by byte length and verifies tree_blake3", async () => {
    const alice = await seedUserAndToken(1001, "alice", ["publish"]);
    const utf8Path = `src/café_α_${"x".repeat(95)}.agni`;
    const paxRec = (k: string, v: string): Uint8Array => {
      const rest = utf8ToBytes(` ${k}=${v}\n`);
      let len = rest.byteLength + 1;
      while (`${len}`.length + rest.byteLength !== len) {
        len = `${len}`.length + rest.byteLength;
      }
      return utf8ToBytes(`${len} ${k}=${v}\n`);
    };
    const r1 = paxRec("path", utf8Path);
    const lBytes = utf8ToBytes(LIB_CX);
    const r2 = paxRec("size", String(lBytes.byteLength));
    const paxPayload = new Uint8Array(r1.byteLength + r2.byteLength);
    paxPayload.set(r1, 0);
    paxPayload.set(r2, r1.byteLength);

    const gz = await buildPackageTarGz([
      { name: "agni.toml", content: VALID_TOML_010 },
      { name: "src/lib.agni", content: lBytes },
      { name: "PaxHeader/file", typeflag: "x", content: paxPayload },
      { name: "src/placeholder.agni", content: lBytes },
    ]);

    const tBytes = utf8ToBytes(VALID_TOML_010);
    const expectedTree = bytesToHex(
      blake3
        .create({})
        .update(utf8ToBytes("agni-git-tree-1\n"))
        .update(utf8ToBytes(`agni.toml\0${tBytes.byteLength}\0`))
        .update(tBytes)
        .update(utf8ToBytes(`${utf8Path}\0${lBytes.byteLength}\0`))
        .update(lBytes)
        .update(utf8ToBytes(`src/lib.agni\0${lBytes.byteLength}\0`))
        .update(lBytes)
        .digest(),
    );

    const putResp = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/knot/0.1.0", {
      method: "PUT",
      headers: { authorization: `Bearer ${alice.token}` },
      body: gz,
    });
    expect(putResp.status).toBe(201);
    const json = (await putResp.json()) as { tree_blake3: string };
    expect(json.tree_blake3).toBe(expectedTree);
  });
});
