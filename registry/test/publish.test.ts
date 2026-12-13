import { blake3 } from "@noble/hashes/blake3.js";
import { bytesToHex, utf8ToBytes } from "@noble/hashes/utils.js";
import { env, SELF } from "cloudflare:test";
import { beforeEach, describe, expect, it } from "vitest";
import { buildPackageTarGz, gzipBytes, seedUserAndToken, setupCleanDbAndStorage } from "./helpers.js";

const VALID_TOML_010 = `[package]
name = "knot"
version = "0.1.0"
description = "Auth toolkit"
license = "MIT"
entry = "src/lib.cx"
`;

const LIB_CX = `module lib;
pub fn ping(): i32 { return 1; }
`;

describe("registry publish, SemVer sparse index, and archive security", () => {
  beforeEach(async () => {
    await setupCleanDbAndStorage();
  });

  it("publishes valid archive, verifies exact crux-git-tree-1 blake3 checksum, and sorts sparse index SemVer-first", async () => {
    const alice = await seedUserAndToken(1001, "alice", ["publish", "yank", "owner"]);
    const gz = await buildPackageTarGz([
      { name: "src/lib.cx", content: LIB_CX },
      { name: "clynx.toml", content: VALID_TOML_010 },
    ]);

    // Expected BLAKE3 matching src/git_source.cpp:508 (`"crux-git-tree-1\n"` + sorted `name\0size\0bytes`).
    const tBytes = utf8ToBytes(VALID_TOML_010);
    const lBytes = utf8ToBytes(LIB_CX);
    const expectedTree = bytesToHex(
      blake3
        .create({})
        .update(utf8ToBytes("crux-git-tree-1\n"))
        .update(utf8ToBytes(`clynx.toml\0${tBytes.byteLength}\0`))
        .update(tBytes)
        .update(utf8ToBytes(`src/lib.cx\0${lBytes.byteLength}\0`))
        .update(lBytes)
        .digest(),
    );

    const put1 = await SELF.fetch("https://pkg.willram.dev/api/v1/packages/knot/0.1.0", {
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
    const dup = await SELF.fetch("https://pkg.willram.dev/api/v1/packages/knot/0.1.0", {
      method: "PUT",
      headers: { authorization: `Bearer ${alice.token}` },
      body: gz,
    });
    expect(dup.status).toBe(409);

    // Publish pre-release 0.1.0-alpha.1 AFTER 0.1.0; sparse index MUST order 0.1.0-alpha.1 BEFORE 0.1.0!
    const preToml = `[package]
name = "knot"
version = "0.1.0-alpha.1"
entry = "src/lib.cx"
`;
    const gzPre = await buildPackageTarGz([
      { name: "clynx.toml", content: preToml },
      { name: "src/lib.cx", content: LIB_CX },
    ]);
    const putPre = await SELF.fetch("https://pkg.willram.dev/api/v1/packages/knot/0.1.0-alpha.1", {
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
    expect(((await cfgObj!.json()) as { dl: string }).dl).toBe("https://static.pkg.willram.dev/archives");
  });

  it("prevents foo-bar / foo_bar canonical squatting and non-owner publishes", async () => {
    const alice = await seedUserAndToken(1001, "alice", ["publish"]);
    const bob = await seedUserAndToken(1002, "bob", ["publish"]);

    const gz1 = await buildPackageTarGz([
      { name: "clynx.toml", content: '[package]\nname = "foo-bar"\nversion = "0.1.0"\n' },
    ]);
    const ok1 = await SELF.fetch("https://pkg.willram.dev/api/v1/packages/foo-bar/0.1.0", {
      method: "PUT",
      headers: { authorization: `Bearer ${alice.token}` },
      body: gz1,
    });
    expect(ok1.status).toBe(201);

    const gzSquat = await buildPackageTarGz([
      { name: "clynx.toml", content: '[package]\nname = "foo_bar"\nversion = "0.1.0"\n' },
    ]);
    const squatResp = await SELF.fetch("https://pkg.willram.dev/api/v1/packages/foo_bar/0.1.0", {
      method: "PUT",
      headers: { authorization: `Bearer ${bob.token}` },
      body: gzSquat,
    });
    expect(squatResp.status).toBe(409);

    const gzOtherOwner = await buildPackageTarGz([
      { name: "clynx.toml", content: '[package]\nname = "foo-bar"\nversion = "0.2.0"\n' },
    ]);
    const forbidResp = await SELF.fetch("https://pkg.willram.dev/api/v1/packages/foo-bar/0.2.0", {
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
            { name: "clynx.toml", content: VALID_TOML_010 },
            { name: "src/evil", typeflag: "2", content: "/etc/passwd" },
          ]),
        expected: 400,
      },
      {
        label: "path traversal",
        gz: () =>
          buildPackageTarGz([
            { name: "clynx.toml", content: VALID_TOML_010 },
            { name: "../escape.cx", content: "x" },
          ]),
        expected: 400,
      },
      {
        label: "Windows reserved CON device",
        gz: () =>
          buildPackageTarGz([
            { name: "clynx.toml", content: VALID_TOML_010 },
            { name: "src/CON.cx", content: "x" },
          ]),
        expected: 400,
      },
      {
        label: "trailing dot filename",
        gz: () =>
          buildPackageTarGz([
            { name: "clynx.toml", content: VALID_TOML_010 },
            { name: "src/foo.", content: "x" },
          ]),
        expected: 400,
      },
      {
        label: "case collision",
        gz: () =>
          buildPackageTarGz([
            { name: "clynx.toml", content: VALID_TOML_010 },
            { name: "src/Lib.cx", content: "a" },
            { name: "src/lib.cx", content: "b" },
          ]),
        expected: 400,
      },
      {
        label: ".git directory",
        gz: () =>
          buildPackageTarGz([
            { name: "clynx.toml", content: VALID_TOML_010 },
            { name: ".git/config", content: "evil" },
          ]),
        expected: 400,
      },
      {
        label: "path dependency in manifest",
        gz: () =>
          buildPackageTarGz([
            {
              name: "clynx.toml",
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
              name: "clynx.toml",
              content: `${VALID_TOML_010}\n[dependencies]\ng = { git = "https://example.com/a.git", tag = "v1" }\n`,
            },
          ]),
        expected: 400,
      },
      {
        label: "gzip decompression bomb > 64 MiB",
        gz: async () => gzipBytes(new Uint8Array(65 * 1024 * 1024)),
        expected: 413,
      },
    ];

    for (const tc of badArchives) {
      const body = await tc.gz();
      const resp = await SELF.fetch("https://pkg.willram.dev/api/v1/packages/knot/0.1.0", {
        method: "PUT",
        headers: { authorization: `Bearer ${alice.token}` },
        body,
      });
      expect(resp.status, `case ${tc.label}`).toBe(tc.expected);
    }
  });
});
