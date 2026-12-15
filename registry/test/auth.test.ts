import { utf8ToBytes } from "@noble/hashes/utils.js";
import { SELF } from "cloudflare:test";
import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import { base64UrlNoPad, sha256Bytes } from "../src/blake3.js";
import { mockGitHubFetch, mockGitHubOAuth, seedUserAndToken, setupCleanDbAndStorage } from "./helpers.js";

describe("registry authentication and scoped tokens", () => {
  beforeEach(async () => {
    await setupCleanDbAndStorage();
  });

  afterEach(() => {
    vi.restoreAllMocks();
  });

  it("completes GitHub OAuth PKCE CLI login via single-use code without exposing token in redirect URL", async () => {
    const verifier = "dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk-0123456789";
    const challenge = base64UrlNoPad(sha256Bytes(utf8ToBytes(verifier)));

    const startResp = await SELF.fetch(
      `https://pkg.agnilang.org/auth/github/start?loopback_port=45123&code_challenge=${challenge}`,
      { redirect: "manual" },
    );
    expect(startResp.status).toBe(302);
    const ghLoc = new URL(startResp.headers.get("location")!);
    expect(ghLoc.origin).toBe("https://github.com");
    expect(ghLoc.searchParams.get("scope")).toBe("read:user");
    const state = ghLoc.searchParams.get("state")!;
    expect(state.length).toBeGreaterThan(20);

    mockGitHubOAuth(9001, "octocat");
    const cbResp = await SELF.fetch(
      `https://pkg.agnilang.org/auth/github/callback?code=gh_auth_code_1&state=${encodeURIComponent(state)}`,
      { redirect: "manual" },
    );
    expect(cbResp.status).toBe(302);
    const loopbackLoc = new URL(cbResp.headers.get("location")!);
    expect(loopbackLoc.origin).toBe("http://127.0.0.1:45123");
    expect(loopbackLoc.searchParams.has("token")).toBe(false);
    const exchangeCode = loopbackLoc.searchParams.get("code")!;
    expect(loopbackLoc.searchParams.get("state")).toBe(state);

    // Wrong PKCE verifier fails cleanly and preserves single-use rejection on replay.
    const badPkce = await SELF.fetch("https://pkg.agnilang.org/api/v1/auth/exchange", {
      method: "POST",
      headers: { "content-type": "application/json" },
      body: JSON.stringify({
        code: exchangeCode,
        code_verifier: "wrong-verifier-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
        loopback_port: 45123,
      }),
    });
    expect(badPkce.status).toBe(403);

    const okEx = await SELF.fetch("https://pkg.agnilang.org/api/v1/auth/exchange", {
      method: "POST",
      headers: { "content-type": "application/json" },
      body: JSON.stringify({
        code: exchangeCode,
        code_verifier: verifier,
        loopback_port: 45123,
        token_name: "laptop",
        scopes: ["publish", "yank"],
      }),
    });
    expect(okEx.status).toBe(200);
    const tokData = (await okEx.json()) as { token: string; github_login: string; scopes: string[] };
    expect(tokData.github_login).toBe("octocat");
    expect(tokData.token.startsWith("agni_")).toBe(true);
    expect(tokData.scopes).toEqual(["publish", "yank"]);

    // Replay code fails.
    const replayEx = await SELF.fetch("https://pkg.agnilang.org/api/v1/auth/exchange", {
      method: "POST",
      headers: { "content-type": "application/json" },
      body: JSON.stringify({ code: exchangeCode, code_verifier: verifier, loopback_port: 45123 }),
    });
    expect(replayEx.status).toBe(400);

    // Token authenticates whoami.
    const whoami = await SELF.fetch("https://pkg.agnilang.org/api/v1/whoami", {
      headers: { authorization: `Bearer ${tokData.token}` },
    });
    expect(whoami.status).toBe(200);
    expect(((await whoami.json()) as { github_login: string }).github_login).toBe("octocat");
  });

  it("supports headless GitHub Device Flow and enforces session-only token minting", async () => {
    let tokenPolls = 0;
    mockGitHubFetch((url) => {
      if (url === "https://github.com/login/device/code") {
        return new Response(
          JSON.stringify({
            device_code: "gh_dev_123",
            user_code: "ABCD-EFGH",
            verification_uri: "https://github.com/login/device",
            expires_in: 600,
            interval: 5,
          }),
          { status: 200, headers: { "content-type": "application/json" } },
        );
      }
      if (url === "https://github.com/login/oauth/access_token") {
        tokenPolls++;
        if (tokenPolls === 1) {
          return new Response(JSON.stringify({ error: "authorization_pending" }), {
            status: 200,
            headers: { "content-type": "application/json" },
          });
        }
        return new Response(JSON.stringify({ access_token: "ghu_dev_ok" }), {
          status: 200,
          headers: { "content-type": "application/json" },
        });
      }
      if (url === "https://api.github.com/user") {
        return new Response(JSON.stringify({ id: 9002, login: "headless_dev", name: "Headless" }), {
          status: 200,
          headers: { "content-type": "application/json" },
        });
      }
      return null;
    });

    const start = await SELF.fetch("https://pkg.agnilang.org/api/v1/auth/device/start", {
      method: "POST",
      headers: { "content-type": "application/json" },
      body: JSON.stringify({ token_name: "ssh-box", scopes: ["publish"] }),
    });
    expect(start.status).toBe(200);
    const startJson = (await start.json()) as { flow_token: string; user_code: string };
    expect(startJson.user_code).toBe("ABCD-EFGH");

    const pending = await SELF.fetch("https://pkg.agnilang.org/api/v1/auth/device/poll", {
      method: "POST",
      headers: { "content-type": "application/json" },
      body: JSON.stringify({ flow_token: startJson.flow_token }),
    });
    expect(pending.status).toBe(202);

    const complete = await SELF.fetch("https://pkg.agnilang.org/api/v1/auth/device/poll", {
      method: "POST",
      headers: { "content-type": "application/json" },
      body: JSON.stringify({ flow_token: startJson.flow_token }),
    });
    expect(complete.status).toBe(200);
    const compJson = (await complete.json()) as { token: string; scopes: string[] };
    expect(compJson.token.startsWith("agni_")).toBe(true);
    expect(compJson.scopes).toEqual(["publish"]);
  });

  it("blocks bearer API tokens from minting/listing tokens and checks CSRF + revocation", async () => {
    const seeded = await seedUserAndToken(9003, "alice", ["publish", "yank", "owner"]);

    // Bearer token MUST be forbidden from minting new tokens or listing tokens (no scope/TTL escalation).
    const mintAttempt = await SELF.fetch("https://pkg.agnilang.org/api/v1/tokens", {
      method: "POST",
      headers: {
        authorization: `Bearer ${seeded.token}`,
        "content-type": "application/json",
      },
      body: JSON.stringify({ name: "escalated", scopes: ["publish"] }),
    });
    expect(mintAttempt.status).toBe(403);

    const listAttempt = await SELF.fetch("https://pkg.agnilang.org/api/v1/tokens", {
      headers: { authorization: `Bearer ${seeded.token}` },
    });
    expect(listAttempt.status).toBe(403);

    // Interactive browser OAuth login sets HttpOnly session cookie + CSRF token.
    const startResp = await SELF.fetch("https://pkg.agnilang.org/auth/github/start", {
      redirect: "manual",
    });
    const state = new URL(startResp.headers.get("location")!).searchParams.get("state")!;
    mockGitHubOAuth(9003, "alice");
    const cbResp = await SELF.fetch(
      `https://pkg.agnilang.org/auth/github/callback?code=gh_web_1&state=${encodeURIComponent(state)}`,
      { redirect: "manual" },
    );
    expect(cbResp.status).toBe(200);
    const setCookies = cbResp.headers.getSetCookie();
    const sessionPair = setCookies.find((c: string) => c.startsWith("agni_session="))!.split(";")[0]!;
    const csrfPair = setCookies.find((c: string) => c.startsWith("agni_csrf="))!.split(";")[0]!;
    const csrfVal = csrfPair.slice("agni_csrf=".length);

    // Without X-CSRF-Token -> 403.
    const noCsrf = await SELF.fetch("https://pkg.agnilang.org/api/v1/tokens", {
      method: "POST",
      headers: {
        cookie: `${sessionPair}; ${csrfPair}`,
        "content-type": "application/json",
      },
      body: JSON.stringify({ name: "ci-bot", scopes: ["publish"], ttl_days: 7 }),
    });
    expect(noCsrf.status).toBe(403);

    // With valid session + CSRF -> 201.
    const okMint = await SELF.fetch("https://pkg.agnilang.org/api/v1/tokens", {
      method: "POST",
      headers: {
        cookie: `${sessionPair}; ${csrfPair}`,
        "x-csrf-token": csrfVal,
        "content-type": "application/json",
      },
      body: JSON.stringify({ name: "ci-bot", scopes: ["publish"], ttl_days: 7 }),
    });
    expect(okMint.status).toBe(201);
    const minted = (await okMint.json()) as { id: number; token: string };

    // Self-revoke using the bearer token works, then subsequent use rejects 401.
    const rev = await SELF.fetch(`https://pkg.agnilang.org/api/v1/tokens/${minted.id}`, {
      method: "DELETE",
      headers: { authorization: `Bearer ${minted.token}` },
    });
    expect(rev.status).toBe(200);

    const afterRev = await SELF.fetch("https://pkg.agnilang.org/api/v1/whoami", {
      headers: { authorization: `Bearer ${minted.token}` },
    });
    expect(afterRev.status).toBe(401);
  });

  it("enforces 20/10m rate limits on /api/v1/auth/exchange and /api/v1/auth/device/poll", async () => {
    const verifier = "dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk-0123456789";
    for (let i = 0; i < 20; i++) {
      const r = await SELF.fetch("https://pkg.agnilang.org/api/v1/auth/exchange", {
        method: "POST",
        headers: { "content-type": "application/json", "cf-connecting-ip": "203.0.113.10" },
        body: JSON.stringify({ code: `bad_${i}`, code_verifier: verifier, loopback_port: 45123 }),
      });
      expect(r.status).toBe(400);
    }
    const limitedEx = await SELF.fetch("https://pkg.agnilang.org/api/v1/auth/exchange", {
      method: "POST",
      headers: { "content-type": "application/json", "cf-connecting-ip": "203.0.113.10" },
      body: JSON.stringify({ code: "bad_20", code_verifier: verifier, loopback_port: 45123 }),
    });
    expect(limitedEx.status).toBe(429);
    expect(limitedEx.headers.get("retry-after")).not.toBeNull();

    for (let i = 0; i < 20; i++) {
      const r = await SELF.fetch("https://pkg.agnilang.org/api/v1/auth/device/poll", {
        method: "POST",
        headers: { "content-type": "application/json", "cf-connecting-ip": "203.0.113.11" },
        body: JSON.stringify({ flow_token: `missing_flow_token_${i}_aaaaaaaa` }),
      });
      expect(r.status).toBe(400);
    }
    const limitedPoll = await SELF.fetch("https://pkg.agnilang.org/api/v1/auth/device/poll", {
      method: "POST",
      headers: { "content-type": "application/json", "cf-connecting-ip": "203.0.113.11" },
      body: JSON.stringify({ flow_token: "missing_flow_token_20_aaaaaaaa" }),
    });
    expect(limitedPoll.status).toBe(429);
    expect(limitedPoll.headers.get("retry-after")).not.toBeNull();
  });
});
