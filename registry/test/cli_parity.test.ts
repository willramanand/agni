import { utf8ToBytes } from "@noble/hashes/utils.js";
import { env, SELF } from "cloudflare:test";
import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import { base64UrlNoPad, sha256Bytes } from "../src/blake3.js";
import { sparseIndexKey } from "../src/index_gen.js";
import {
  buildPackageTarGz,
  mockGitHubFetch,
  mockGitHubOAuth,
  seedUserAndToken,
  setupCleanDbAndStorage,
} from "./helpers.js";

describe("C++ CLI client/server API parity", () => {
  beforeEach(async () => {
    await setupCleanDbAndStorage();
  });

  afterEach(() => {
    vi.restoreAllMocks();
  });

  it("serves GET /config.json with dl, api, and index endpoints with ETag and zero R2 reads", async () => {
    const resp = await SELF.fetch("https://pkg.agnilang.org/config.json");
    expect(resp.status).toBe(200);
    expect(resp.headers.get("content-type")).toContain("application/json");
    expect(resp.headers.get("cache-control")).toBe("public, max-age=300, stale-while-revalidate=3600");
    const etag = resp.headers.get("etag");
    expect(etag).not.toBeNull();

    const cfg = (await resp.json()) as { dl: string; api: string; index: string };
    expect(cfg).toEqual({
      dl: "https://static.pkg.agnilang.org/archives",
      api: "https://pkg.agnilang.org/api/v1",
      index: "https://static.pkg.agnilang.org/index",
    });

    const notModified = await SELF.fetch("https://pkg.agnilang.org/config.json", {
      headers: { "if-none-match": etag! },
    });
    expect(notModified.status).toBe(304);
    expect(notModified.headers.get("etag")).toBe(etag);
    expect(await env.STATIC_BUCKET.get("config.json")).toBeNull();
  });

  it("accepts C++ CLI PKCE query params (?port=&code_challenge=&state=) using server OAuth state and echoing client_state", async () => {
    const verifier = "cli_verifier_0123456789abcdefghijklmnopqrstuvwxyz_ABC";
    const challenge = base64UrlNoPad(sha256Bytes(utf8ToBytes(verifier)));
    const cliState = "cli_state_0123456789abcdefgh";

    const startResp = await SELF.fetch(
      `https://pkg.agnilang.org/auth/github/start?port=45124&code_challenge=${challenge}&state=${cliState}`,
      { redirect: "manual" },
    );
    expect(startResp.status).toBe(302);
    const ghLoc = new URL(startResp.headers.get("location")!);
    const serverState = ghLoc.searchParams.get("state")!;
    expect(serverState.length).toBeGreaterThan(20);
    expect(serverState).not.toBe(cliState);

    // Repeating same client state must generate another distinct server state (no duplicate-key 500).
    const dupResp = await SELF.fetch(
      `https://pkg.agnilang.org/auth/github/start?port=45124&code_challenge=${challenge}&state=${cliState}`,
      { redirect: "manual" },
    );
    expect(dupResp.status).toBe(302);
    const dupState = new URL(dupResp.headers.get("location")!).searchParams.get("state")!;
    expect(dupState).not.toBe(cliState);
    expect(dupState).not.toBe(serverState);

    // Callback rejects client_state directly because GitHub OAuth uses serverState.
    const forgedCb = await SELF.fetch(
      `https://pkg.agnilang.org/auth/github/callback?code=gh_cli_code&state=${encodeURIComponent(cliState)}`,
      { redirect: "manual" },
    );
    expect(forgedCb.status).toBe(400);

    mockGitHubOAuth(7101, "cli_pkce_user");
    const cbResp = await SELF.fetch(
      `https://pkg.agnilang.org/auth/github/callback?code=gh_cli_code&state=${encodeURIComponent(serverState)}`,
      { redirect: "manual" },
    );
    expect(cbResp.status).toBe(302);
    const loopbackLoc = new URL(cbResp.headers.get("location")!);
    expect(loopbackLoc.origin).toBe("http://127.0.0.1:45124");
    expect(loopbackLoc.pathname).toBe("/callback");
    expect(loopbackLoc.searchParams.get("state")).toBe(cliState);
    const code = loopbackLoc.searchParams.get("code")!;

    const exResp = await SELF.fetch("https://pkg.agnilang.org/api/v1/auth/exchange", {
      method: "POST",
      headers: { "content-type": "application/json" },
      body: JSON.stringify({
        code,
        code_verifier: verifier,
        loopback_port: 45124,
        token_name: "agni-cli",
        scopes: ["publish", "yank", "owner"],
      }),
    });
    expect(exResp.status).toBe(200);
    const tokJson = (await exResp.json()) as { token: string; github_login: string; scopes: string[] };
    expect(tokJson.github_login).toBe("cli_pkce_user");
    expect(tokJson.token.startsWith("agni_")).toBe(true);
    expect(tokJson.scopes).toEqual(["owner", "publish", "yank"]);
  });

  it("supports C++ CLI Device Flow payloads ({} start -> device_code + token_name poll)", async () => {
    let polls = 0;
    mockGitHubFetch((url) => {
      if (url === "https://github.com/login/device/code") {
        return new Response(
          JSON.stringify({
            device_code: "gh_dev_cli_1",
            user_code: "WXYZ-1234",
            verification_uri: "https://github.com/login/device",
            expires_in: 600,
            interval: 5,
          }),
          { status: 200, headers: { "content-type": "application/json" } },
        );
      }
      if (url === "https://github.com/login/oauth/access_token") {
        polls++;
        if (polls === 1) {
          return new Response(JSON.stringify({ error: "authorization_pending" }), {
            status: 200,
            headers: { "content-type": "application/json" },
          });
        }
        return new Response(JSON.stringify({ access_token: "ghu_cli_ok" }), {
          status: 200,
          headers: { "content-type": "application/json" },
        });
      }
      if (url === "https://api.github.com/user") {
        return new Response(JSON.stringify({ id: 7102, login: "cli_device_user", name: "CLI Dev" }), {
          status: 200,
          headers: { "content-type": "application/json" },
        });
      }
      return null;
    });

    const start = await SELF.fetch("https://pkg.agnilang.org/api/v1/auth/device/start", {
      method: "POST",
      headers: { "content-type": "application/json" },
      body: "{}",
    });
    expect(start.status).toBe(200);
    const startJson = (await start.json()) as {
      device_code: string;
      user_code: string;
      verification_uri: string;
      interval: number;
    };
    expect(startJson.device_code.length).toBeGreaterThanOrEqual(16);
    expect(startJson.user_code).toBe("WXYZ-1234");
    expect(startJson.verification_uri).toBe("https://github.com/login/device");

    const pending = await SELF.fetch("https://pkg.agnilang.org/api/v1/auth/device/poll", {
      method: "POST",
      headers: { "content-type": "application/json" },
      body: JSON.stringify({ device_code: startJson.device_code, token_name: "agni-cli" }),
    });
    expect(pending.status).toBe(202);
    expect(((await pending.json()) as { status: string }).status).toBe("authorization_pending");

    const done = await SELF.fetch("https://pkg.agnilang.org/api/v1/auth/device/poll", {
      method: "POST",
      headers: { "content-type": "application/json" },
      body: JSON.stringify({ device_code: startJson.device_code, token_name: "agni-cli" }),
    });
    expect(done.status).toBe(200);
    const doneJson = (await done.json()) as { token: string; github_login: string; scopes: string[] };
    expect(doneJson.github_login).toBe("cli_device_user");
    expect(doneJson.scopes).toEqual(["owner", "publish", "yank"]);

    const whoami = await SELF.fetch("https://pkg.agnilang.org/api/v1/whoami", {
      headers: { authorization: `Bearer ${doneJson.token}` },
    });
    expect(whoami.status).toBe(200);
    expect(((await whoami.json()) as { github_login: string }).github_login).toBe("cli_device_user");
  });

  it("preserves renamed dependency alias (name + package) in sparse index NDJSON", async () => {
    const alice = await seedUserAndToken(7103, "cli_pub_user", ["publish"]);
    const gz = await buildPackageTarGz([
      {
        name: "agni.toml",
        content: `[package]
name = "app_pkg"
version = "0.1.0"
description = "Uses aliased dependency"
license = "MIT"

[dependencies]
my_json = { package = "json_core", version = "^1.2.0", features = ["pretty"], default_features = false }
`,
      },
      { name: "src/lib.agni", content: "module lib;\n" },
    ]);
    const pub = await SELF.fetch("https://pkg.agnilang.org/api/v1/packages/app_pkg/0.1.0", {
      method: "PUT",
      headers: { authorization: `Bearer ${alice.token}` },
      body: gz,
    });
    expect(pub.status).toBe(201);

    const idxObj = await env.STATIC_BUCKET.get(sparseIndexKey("app_pkg"));
    expect(idxObj).not.toBeNull();
    const lines = (await idxObj!.text()).trim().split("\n");
    expect(lines.length).toBe(1);
    const entry = JSON.parse(lines[0]!) as {
      name: string;
      vers: string;
      deps: Array<{ name: string; package?: string; req: string; features: string[]; default_features: boolean }>;
      cksum: string;
      tree_blake3: string;
      yanked: boolean;
      published_at: string;
    };
    expect(entry.name).toBe("app_pkg");
    expect(entry.vers).toBe("0.1.0");
    expect(entry.yanked).toBe(false);
    expect(entry.deps).toEqual([
      {
        name: "my_json",
        package: "json_core",
        req: "^1.2.0",
        features: ["pretty"],
        default_features: false,
      },
    ]);
  });
});
