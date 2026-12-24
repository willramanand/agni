import { utf8ToBytes } from "@noble/hashes/utils.js";
import { env } from "cloudflare:test";
import { beforeEach, describe, expect, it } from "vitest";
import { base64UrlNoPad, sha256TextHex } from "../src/blake3.js";
import { handleRequest } from "../src/index.js";
import type { JwkKey, JwksDocument, TrustedPublisherPolicy } from "../src/oidc.js";
import { exchangeOidcTokenWithJwks, fetchIssuerJwks, verifyOidcJwt } from "../src/oidc.js";
import { createDb } from "../src/schema.js";
import type { Env } from "../src/types.js";
import { HttpError } from "../src/types.js";
import {
  buildPackageTarGz,
  seedUserAndToken,
  setupCleanDbAndStorage,
} from "./helpers.js";

function makeUrl(path: string): string {
  return `https://registry.test${path}`;
}

async function reqJson(
  path: string,
  init: RequestInit = {},
  envOverride: Env = env,
): Promise<{ status: number; body: Record<string, unknown>; headers: Headers }> {
  const res = await handleRequest(new Request(makeUrl(path), init), envOverride);
  const body = (await res.json()) as Record<string, unknown>;
  return { status: res.status, body, headers: res.headers };
}

async function publishDemoPackage(
  token: string,
  name = "demo_pkg",
  version = "1.0.0",
  extraEntries: Array<{ name: string; content: string | Uint8Array }> = [],
): Promise<string> {
  const manifest = `[package]\nname = "${name}"\nversion = "${version}"\ndescription = "Test package"\n`;
  const tarGz = await buildPackageTarGz([
    { name: "agni.toml", content: manifest },
    { name: "src/main.agni", content: "fn main() -> Int { 0 }\n" },
    ...extraEntries,
  ]);
  const res = await handleRequest(
    new Request(makeUrl(`/api/v1/packages/${name}/${version}`), {
      method: "PUT",
      headers: {
        authorization: `Bearer ${token}`,
        "content-type": "application/gzip",
      },
      body: tarGz,
    }),
    env,
  );
  if (res.status !== 201) {
    throw new Error(`publish failed (${res.status}): ${await res.text()}`);
  }
  const data = (await res.json()) as { archive_sha256: string };
  return data.archive_sha256;
}

async function generateRsaFixture(): Promise<{
  privateKey: CryptoKey;
  jwks: JwksDocument;
  kid: string;
}> {
  const pair = (await crypto.subtle.generateKey(
    {
      name: "RSASSA-PKCS1-v1_5",
      modulusLength: 2048,
      publicExponent: new Uint8Array([1, 0, 1]),
      hash: "SHA-256",
    },
    true,
    ["sign", "verify"],
  )) as CryptoKeyPair;
  const pubJwk = (await crypto.subtle.exportKey("jwk", pair.publicKey)) as JwkKey;
  const kid = "rsa-test-key-1";
  return {
    privateKey: pair.privateKey,
    kid,
    jwks: { keys: [{ ...pubJwk, kid, alg: "RS256", use: "sig" }] },
  };
}

async function generateEcFixture(): Promise<{
  privateKey: CryptoKey;
  jwks: JwksDocument;
  kid: string;
}> {
  const pair = (await crypto.subtle.generateKey(
    { name: "ECDSA", namedCurve: "P-256" },
    true,
    ["sign", "verify"],
  )) as CryptoKeyPair;
  const pubJwk = (await crypto.subtle.exportKey("jwk", pair.publicKey)) as JwkKey;
  const kid = "ec-test-key-1";
  return {
    privateKey: pair.privateKey,
    kid,
    jwks: { keys: [{ ...pubJwk, kid, alg: "ES256", use: "sig" }] },
  };
}

async function signJwt(
  privateKey: CryptoKey,
  alg: "RS256" | "ES256",
  kid: string,
  claims: Record<string, unknown>,
): Promise<string> {
  const headerB64 = base64UrlNoPad(utf8ToBytes(JSON.stringify({ alg, typ: "JWT", kid })));
  const payloadB64 = base64UrlNoPad(utf8ToBytes(JSON.stringify(claims)));
  const input = utf8ToBytes(`${headerB64}.${payloadB64}`);
  const buf = new Uint8Array(new ArrayBuffer(input.byteLength));
  buf.set(input, 0);
  const sigAlg =
    alg === "RS256" ? "RSASSA-PKCS1-v1_5" : { name: "ECDSA", hash: "SHA-256" };
  const sig = new Uint8Array(await crypto.subtle.sign(sigAlg, privateKey, buf));
  return `${headerB64}.${payloadB64}.${base64UrlNoPad(sig)}`;
}

async function makeSessionCookieHeaders(userId: number, githubLogin: string): Promise<Headers> {
  const csrf = "csrf_test_token_123456";
  const exp = Math.floor(Date.now() / 1000) + 3600;
  const payloadB64 = base64UrlNoPad(
    utf8ToBytes(JSON.stringify({ uid: userId, login: githubLogin, csrf, exp })),
  );
  const secretBytes = utf8ToBytes(env.SESSION_SECRET ?? "");
  const key = await crypto.subtle.importKey(
    "raw",
    secretBytes,
    { name: "HMAC", hash: "SHA-256" },
    false,
    ["sign"],
  );
  const sig = new Uint8Array(await crypto.subtle.sign("HMAC", key, utf8ToBytes(payloadB64)));
  const cookie = `agni_session=${payloadB64}.${base64UrlNoPad(sig)}; agni_csrf=${csrf}`;
  return new Headers({ cookie, "x-csrf-token": csrf, "content-type": "application/json" });
}

describe("Wave 2: E1 orgs/invitations/transfer/audit, E2 OIDC, B3 source browser", () => {
  beforeEach(async () => {
    await setupCleanDbAndStorage();
  });

  describe("E1 Organizations, Invitations, Transfer & Audit", () => {
    it("manages org creation, roles, member listing, and protects last org owner with 409", async () => {
      const alice = await seedUserAndToken(101, "alice");
      const bob = await seedUserAndToken(102, "bob");
      const carol = await seedUserAndToken(103, "carol");

      const createRes = await reqJson("/api/v1/orgs", {
        method: "POST",
        headers: {
          authorization: `Bearer ${alice.token}`,
          "content-type": "application/json",
        },
        body: JSON.stringify({ slug: "agni-core", display_name: "Agni Core" }),
      });
      expect(createRes.status).toBe(201);
      expect(createRes.headers.get("cache-control")).toBe("private, no-store");
      expect((createRes.body.org as Record<string, unknown>).role).toBe("owner");

      // List caller's orgs
      const listRes = await reqJson("/api/v1/orgs", {
        headers: { authorization: `Bearer ${alice.token}` },
      });
      expect(listRes.status).toBe(200);
      expect(listRes.headers.get("cache-control")).toBe("private, no-store");
      expect((listRes.body.orgs as Array<Record<string, unknown>>)).toHaveLength(1);

      // Cannot remove or demote last org owner -> 409
      const lastOwnerDel = await reqJson("/api/v1/orgs/agni-core/members/alice", {
        method: "DELETE",
        headers: { authorization: `Bearer ${alice.token}` },
      });
      expect(lastOwnerDel.status).toBe(409);
      expect(lastOwnerDel.body.error).toBe("last_owner");

      const lastOwnerDemote = await reqJson("/api/v1/orgs/agni-core/members", {
        method: "POST",
        headers: {
          authorization: `Bearer ${alice.token}`,
          "content-type": "application/json",
        },
        body: JSON.stringify({ github_login: "alice", role: "reader" }),
      });
      expect(lastOwnerDemote.status).toBe(409);
      expect(lastOwnerDemote.body.error).toBe("last_owner");

      // Add bob as publisher and carol as reader
      const addBob = await reqJson("/api/v1/orgs/agni-core/members", {
        method: "POST",
        headers: {
          authorization: `Bearer ${alice.token}`,
          "content-type": "application/json",
        },
        body: JSON.stringify({ github_login: "bob", role: "publisher" }),
      });
      expect(addBob.status).toBe(201);

      const addCarol = await reqJson("/api/v1/orgs/agni-core/members", {
        method: "POST",
        headers: {
          authorization: `Bearer ${alice.token}`,
          "content-type": "application/json",
        },
        body: JSON.stringify({ github_login: "carol", role: "reader" }),
      });
      expect(addCarol.status).toBe(201);

      // Publisher cannot add members
      const bobAdd = await reqJson("/api/v1/orgs/agni-core/members", {
        method: "POST",
        headers: {
          authorization: `Bearer ${bob.token}`,
          "content-type": "application/json",
        },
        body: JSON.stringify({ github_login: "carol", role: "owner" }),
      });
      expect(bobAdd.status).toBe(403);

      // Members can list members
      const membersRes = await reqJson("/api/v1/orgs/agni-core/members", {
        headers: { authorization: `Bearer ${carol.token}` },
      });
      expect(membersRes.status).toBe(200);
      expect((membersRes.body.members as Array<unknown>)).toHaveLength(3);

      // Reader can be removed
      const rmCarol = await reqJson("/api/v1/orgs/agni-core/members/carol", {
        method: "DELETE",
        headers: { authorization: `Bearer ${alice.token}` },
      });
      expect(rmCarol.status).toBe(200);

      // Enforce CSRF on session mutation
      const sessionHdrs = await makeSessionCookieHeaders(alice.userId, "alice");
      sessionHdrs.delete("x-csrf-token");
      const noCsrf = await reqJson("/api/v1/orgs", {
        method: "POST",
        headers: sessionHdrs,
        body: JSON.stringify({ slug: "no-csrf-org" }),
      });
      expect(noCsrf.status).toBe(403);
    });

    it("handles invitations (create/list/accept/wrong-user/expired/replay), transfer, and redacted audit log", async () => {
      const alice = await seedUserAndToken(201, "alice");
      const bob = await seedUserAndToken(202, "bob");
      const eve = await seedUserAndToken(203, "eve");
      await publishDemoPackage(alice.token, "team_pkg", "1.0.0");

      // Create invitation for bob
      const invRes = await reqJson("/api/v1/packages/team_pkg/invitations", {
        method: "POST",
        headers: {
          authorization: `Bearer ${alice.token}`,
          "content-type": "application/json",
        },
        body: JSON.stringify({ invitee_github_login: "bob" }),
      });
      expect(invRes.status).toBe(201);
      expect(invRes.headers.get("cache-control")).toBe("private, no-store");
      const invToken = invRes.body.invitation_token as string;
      expect(invToken).toBeTruthy();

      // List invitations does NOT leak raw token or token_hash
      const listInv = await reqJson("/api/v1/packages/team_pkg/invitations", {
        headers: { authorization: `Bearer ${alice.token}` },
      });
      expect(listInv.status).toBe(200);
      const serializedList = JSON.stringify(listInv.body);
      expect(serializedList).not.toContain(invToken);
      expect(serializedList).not.toContain("token_hash");

      // Wrong user cannot accept
      const wrongUser = await reqJson(`/api/v1/invitations/${invToken}/accept`, {
        method: "POST",
        headers: { authorization: `Bearer ${eve.token}` },
      });
      expect(wrongUser.status).toBe(403);

      // Bob accepts invitation
      const acceptOk = await reqJson(`/api/v1/invitations/${invToken}/accept`, {
        method: "POST",
        headers: { authorization: `Bearer ${bob.token}` },
      });
      expect(acceptOk.status).toBe(200);
      expect(acceptOk.body.accepted).toBe(true);

      // Replay acceptance rejected
      const acceptAgain = await reqJson(`/api/v1/invitations/${invToken}/accept`, {
        method: "POST",
        headers: { authorization: `Bearer ${bob.token}` },
      });
      expect(acceptAgain.status).toBe(409);

      // Expired invitation rejected
      const expInvRes = await reqJson("/api/v1/packages/team_pkg/invitations", {
        method: "POST",
        headers: {
          authorization: `Bearer ${alice.token}`,
          "content-type": "application/json",
        },
        body: JSON.stringify({ invitee_github_login: "eve" }),
      });
      const expToken = expInvRes.body.invitation_token as string;
      await env.DB.prepare("UPDATE owner_invitations SET expires_at = ?1 WHERE token_hash = ?2")
        .bind("2020-01-01T00:00:00.000Z", sha256TextHex(expToken))
        .run();
      const expAccept = await reqJson(`/api/v1/invitations/${expToken}/accept`, {
        method: "POST",
        headers: { authorization: `Bearer ${eve.token}` },
      });
      expect(expAccept.status).toBe(410);

      // Non-owner audit access returns 403
      const eveAudit = await reqJson("/api/v1/packages/team_pkg/audit", {
        headers: { authorization: `Bearer ${eve.token}` },
      });
      expect(eveAudit.status).toBe(403);

      // Explicit ownership transfer to eve, removing alice
      const transferRes = await reqJson("/api/v1/packages/team_pkg/transfer", {
        method: "POST",
        headers: {
          authorization: `Bearer ${alice.token}`,
          "content-type": "application/json",
        },
        body: JSON.stringify({ to_github_login: "eve", remove_self: true }),
      });
      expect(transferRes.status).toBe(200);
      expect(transferRes.body.removed_self).toBe(true);

      // Transferring to self with remove_self keeps owner intact (never 0 owners)
      const selfTransfer = await reqJson("/api/v1/packages/team_pkg/transfer", {
        method: "POST",
        headers: {
          authorization: `Bearer ${eve.token}`,
          "content-type": "application/json",
        },
        body: JSON.stringify({ to_github_login: "eve", remove_self: true }),
      });
      expect(selfTransfer.status).toBe(200);
      expect(selfTransfer.body.removed_self).toBe(false);

      // Eve (now owner) reads redacted audit log
      const auditRes = await reqJson("/api/v1/packages/team_pkg/audit", {
        headers: { authorization: `Bearer ${eve.token}` },
      });
      expect(auditRes.status).toBe(200);
      expect(auditRes.headers.get("cache-control")).toBe("private, no-store");
      const rawAudit = JSON.stringify(auditRes.body);
      expect(rawAudit).not.toContain(invToken);
      expect(rawAudit).not.toContain("ip_hash");
      expect(rawAudit).not.toContain("token_hash");
      const actions = (auditRes.body.events as Array<{ action: string }>).map((e) => e.action);
      expect(actions).toContain("owner.invite");
      expect(actions).toContain("owner.invite_accept");
      expect(actions).toContain("owner.transfer");
    });
  });

  describe("E2 Local OIDC Trusted Publishing", () => {
    it("returns 503 when TRUSTED_PUBLISHING_ENABLED is not 'true'", async () => {
      const res = await reqJson("/api/v1/oidc/exchange", {
        method: "POST",
        headers: { "content-type": "application/json" },
        body: JSON.stringify({ package_name: "demo_pkg", jwt: "a.b.c" }),
      });
      expect(res.status).toBe(503);
      expect(res.body.error).toBe("trusted_publishing_disabled");
      expect(res.headers.get("cache-control")).toBe("private, no-store");
    });

    it("validates RS256/ES256 OIDC JWTs, enforces claims/expiry/replay/package scope, and mints 10m publish token", async () => {
      const alice = await seedUserAndToken(301, "alice");
      await publishDemoPackage(alice.token, "oidc_pkg", "1.0.0");

      const policyRes = await reqJson("/api/v1/packages/oidc_pkg/trusted-publishers", {
        method: "POST",
        headers: {
          authorization: `Bearer ${alice.token}`,
          "content-type": "application/json",
        },
        body: JSON.stringify({
          issuer: "https://token.actions.githubusercontent.com",
          audience: "https://pkg.agnilang.org",
          repository_owner: "agnilang",
          repository_name: "oidc-pkg",
          workflow_filename: "release.yml",
          ref_pattern: "refs/tags/v*",
          environment: "release",
        }),
      });
      expect(policyRes.status).toBe(201);
      expect(policyRes.headers.get("cache-control")).toBe("private, no-store");

      const rsa = await generateRsaFixture();
      const ec = await generateEcFixture();
      const nowSec = Math.floor(Date.now() / 1000);
      const baseClaims = (jti: string) => ({
        iss: "https://token.actions.githubusercontent.com",
        aud: "https://pkg.agnilang.org",
        exp: nowSec + 300,
        nbf: nowSec - 10,
        iat: nowSec - 10,
        jti,
        repository_owner: "agnilang",
        repository: "agnilang/oidc-pkg",
        job_workflow_ref: "agnilang/oidc-pkg/.github/workflows/release.yml@refs/tags/v1.0.0",
        ref: "refs/tags/v1.0.0",
        environment: "release",
      });

      const policyObj: TrustedPublisherPolicy = {
        package_name: "oidc_pkg",
        issuer: "https://token.actions.githubusercontent.com",
        audience: "https://pkg.agnilang.org",
        repository_owner: "agnilang",
        repository_name: "oidc-pkg",
        workflow_filename: "release.yml",
        ref_pattern: "refs/tags/v*",
        environment: "release",
      };

      // Valid RS256 exchange mints 10m package-scoped publish token
      const validRsaJwt = await signJwt(rsa.privateKey, "RS256", rsa.kid, baseClaims("jti-valid-rsa-1"));
      const minted = await exchangeOidcTokenWithJwks(
        env,
        "oidc_pkg",
        validRsaJwt,
        rsa.jwks,
        "test-ip",
        nowSec,
      );
      expect(minted.scopes).toEqual(["publish:oidc_pkg"]);
      expect(minted.package_name).toBe("oidc_pkg");
      expect(minted.token.startsWith("agni_")).toBe(true);
      const ttlMs = Date.parse(minted.expires_at) - nowSec * 1000;
      expect(ttlMs).toBe(10 * 60 * 1000);

      // Minted package-scoped token succeeds on target package (201)
      const targetTar = await buildPackageTarGz([
        {
          name: "agni.toml",
          content: '[package]\nname = "oidc_pkg"\nversion = "1.0.1"\n',
        },
        { name: "src/main.agni", content: "fn main() -> Int { 1 }\n" },
      ]);
      const targetPkgPublish = await handleRequest(
        new Request(makeUrl("/api/v1/packages/oidc_pkg/1.0.1"), {
          method: "PUT",
          headers: {
            authorization: `Bearer ${minted.token}`,
            "content-type": "application/gzip",
          },
          body: targetTar,
        }),
        env,
      );
      expect(targetPkgPublish.status).toBe(201);

      // Minted package-scoped token must NOT grant publish on another package (403)
      const otherTar = await buildPackageTarGz([
        {
          name: "agni.toml",
          content: '[package]\nname = "other_pkg"\nversion = "1.0.0"\n',
        },
      ]);
      const crossPkgPublish = await handleRequest(
        new Request(makeUrl("/api/v1/packages/other_pkg/1.0.0"), {
          method: "PUT",
          headers: {
            authorization: `Bearer ${minted.token}`,
            "content-type": "application/gzip",
          },
          body: otherTar,
        }),
        env,
      );
      expect(crossPkgPublish.status).toBe(403);

      // Replay of same jti MUST be rejected
      await expect(
        exchangeOidcTokenWithJwks(env, "oidc_pkg", validRsaJwt, rsa.jwks, "test-ip", nowSec),
      ).rejects.toMatchObject({ code: "oidc_replay_detected" });

      // Valid ES256 verification
      const validEcJwt = await signJwt(ec.privateKey, "ES256", ec.kid, baseClaims("jti-valid-ec-1"));
      const ecRes = await verifyOidcJwt(validEcJwt, ec.jwks, policyObj, {
        nowSec,
        db: createDb(env.DB),
        packageName: "oidc_pkg",
      });
      expect(ecRes.valid).toBe(true);

      // Wrong audience
      const badAudJwt = await signJwt(rsa.privateKey, "RS256", rsa.kid, {
        ...baseClaims("jti-bad-aud"),
        aud: "https://wrong.example",
      });
      await expect(
        verifyOidcJwt(badAudJwt, rsa.jwks, policyObj, { nowSec }),
      ).rejects.toMatchObject({ code: "oidc_audience_mismatch" });

      // Wrong workflow
      const badWfJwt = await signJwt(rsa.privateKey, "RS256", rsa.kid, {
        ...baseClaims("jti-bad-wf"),
        job_workflow_ref: "agnilang/oidc-pkg/.github/workflows/ci.yml@refs/tags/v1.0.0",
      });
      await expect(
        verifyOidcJwt(badWfJwt, rsa.jwks, policyObj, { nowSec }),
      ).rejects.toMatchObject({ code: "oidc_workflow_mismatch" });

      // Wrong repo
      const badRepoJwt = await signJwt(rsa.privateKey, "RS256", rsa.kid, {
        ...baseClaims("jti-bad-repo"),
        repository: "agnilang/other-repo",
      });
      await expect(
        verifyOidcJwt(badRepoJwt, rsa.jwks, policyObj, { nowSec }),
      ).rejects.toMatchObject({ code: "oidc_repo_mismatch" });

      // Wrong ref
      const badRefJwt = await signJwt(rsa.privateKey, "RS256", rsa.kid, {
        ...baseClaims("jti-bad-ref"),
        ref: "refs/heads/main",
      });
      await expect(
        verifyOidcJwt(badRefJwt, rsa.jwks, policyObj, { nowSec }),
      ).rejects.toMatchObject({ code: "oidc_ref_mismatch" });

      // Expired token (>60s skew)
      const expiredJwt = await signJwt(rsa.privateKey, "RS256", rsa.kid, {
        ...baseClaims("jti-expired"),
        exp: nowSec - 120,
      });
      await expect(
        verifyOidcJwt(expiredJwt, rsa.jwks, policyObj, { nowSec }),
      ).rejects.toMatchObject({ code: "oidc_token_expired" });

      // Wrong package scope
      const wrongPkgJwt = await signJwt(rsa.privateKey, "RS256", rsa.kid, baseClaims("jti-wrong-pkg"));
      await expect(
        exchangeOidcTokenWithJwks(env, "other_pkg", wrongPkgJwt, rsa.jwks, "test-ip", nowSec),
      ).rejects.toBeInstanceOf(HttpError);

      // Non-object JSON JWT header/payload must return 401 (never 500)
      const nullHdrJwt = `${base64UrlNoPad(utf8ToBytes("null"))}.${base64UrlNoPad(utf8ToBytes("{}"))}.sig`;
      await expect(
        verifyOidcJwt(nullHdrJwt, rsa.jwks, policyObj, { nowSec }),
      ).rejects.toMatchObject({ status: 401, code: "invalid_oidc_jwt" });
      const arrayClaimsJwt = `${base64UrlNoPad(utf8ToBytes('{"alg":"RS256"}'))}.${base64UrlNoPad(utf8ToBytes("[]"))}.sig`;
      await expect(
        verifyOidcJwt(arrayClaimsJwt, rsa.jwks, policyObj, { nowSec }),
      ).rejects.toMatchObject({ status: 401, code: "invalid_oidc_jwt" });

      // Disallowed issuer blocked at policy creation and JWKS fetch (SSRF guard)
      const evilPolicy = await reqJson("/api/v1/packages/oidc_pkg/trusted-publishers", {
        method: "POST",
        headers: {
          authorization: `Bearer ${alice.token}`,
          "content-type": "application/json",
        },
        body: JSON.stringify({
          issuer: "https://evil.internal",
          audience: "https://pkg.agnilang.org",
          repository_owner: "agnilang",
          repository_name: "oidc-pkg",
          workflow_filename: "release.yml",
          ref_pattern: "refs/tags/v*",
        }),
      });
      expect(evilPolicy.status).toBe(400);
      expect(evilPolicy.body.error).toBe("invalid_issuer");
      await expect(fetchIssuerJwks("https://evil.internal")).rejects.toMatchObject({
        status: 403,
        code: "disallowed_oidc_issuer",
      });

      // Cross-origin jwks_uri from discovery doc rejected (SSRF guard)
      const origFetch = globalThis.fetch;
      globalThis.fetch = async (input: RequestInfo | URL) => {
        const url = typeof input === "string" ? input : input instanceof URL ? input.toString() : input.url;
        if (url === "https://token.actions.githubusercontent.com/.well-known/openid-configuration") {
          return new Response(
            JSON.stringify({ jwks_uri: "https://attacker.example/.well-known/jwks" }),
            { status: 200, headers: { "content-type": "application/json" } },
          );
        }
        throw new Error(`unexpected fetch: ${url}`);
      };
      try {
        await expect(
          fetchIssuerJwks("https://token.actions.githubusercontent.com"),
        ).rejects.toMatchObject({ status: 502, code: "oidc_discovery_failed" });
      } finally {
        globalThis.fetch = origFetch;
      }

      // Resolver fetches JWKS per policy issuer
      await env.DB.prepare(
        `INSERT INTO trusted_publishers
          (package_name, issuer, audience, repository_owner, repository_name, workflow_filename, ref_pattern, environment, enabled, created_by, created_at)
         VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, 1, ?9, ?10)`,
      )
        .bind(
          "oidc_pkg",
          "https://alt-issuer.example",
          "https://pkg.agnilang.org",
          "agnilang",
          "oidc-pkg",
          "release.yml",
          "refs/tags/v*",
          "release",
          alice.userId,
          new Date().toISOString(),
        )
        .run();
      const seenIssuers: string[] = [];
      const altJwt = await signJwt(ec.privateKey, "ES256", ec.kid, {
        ...baseClaims("jti-alt-issuer-1"),
        iss: "https://alt-issuer.example",
      });
      const altMinted = await exchangeOidcTokenWithJwks(
        env,
        "oidc_pkg",
        altJwt,
        async (issuer) => {
          seenIssuers.push(issuer);
          return issuer === "https://alt-issuer.example" ? ec.jwks : rsa.jwks;
        },
        "test-ip",
        nowSec,
      );
      expect(altMinted.package_name).toBe("oidc_pkg");
      expect(seenIssuers).toContain("https://token.actions.githubusercontent.com");
      expect(seenIssuers).toContain("https://alt-issuer.example");

      // Revoked creator ownership rejects OIDC token exchange
      const bob = await seedUserAndToken(302, "bob");
      await env.DB.prepare(
        "INSERT INTO owners (package_name, user_id, role, added_by, added_at) VALUES (?1, ?2, 'owner', ?3, ?4)",
      )
        .bind("oidc_pkg", bob.userId, alice.userId, new Date().toISOString())
        .run();
      await env.DB.prepare("DELETE FROM owners WHERE package_name = ?1 AND user_id = ?2")
        .bind("oidc_pkg", alice.userId)
        .run();
      const revokedOwnerJwt = await signJwt(rsa.privateKey, "RS256", rsa.kid, baseClaims("jti-owner-revoked"));
      await expect(
        exchangeOidcTokenWithJwks(env, "oidc_pkg", revokedOwnerJwt, rsa.jwks, "test-ip", nowSec),
      ).rejects.toMatchObject({ status: 403, code: "oidc_owner_revoked" });
    });
  });

  describe("B3 Safe Archive Source Browser API", () => {
    it("lists files, reads text and binary files, rejects path traversal, and handles 404s", async () => {
      const alice = await seedUserAndToken(401, "alice");
      const binaryBytes = new Uint8Array([0x89, 0x50, 0x4e, 0x47, 0x00, 0x01, 0xff]);
      const largeText = "a".repeat(260 * 1024);

      const sha = await publishDemoPackage(alice.token, "src_pkg", "1.2.3", [
        { name: "assets/logo.bin", content: binaryBytes },
        { name: "docs/large.txt", content: largeText },
      ]);

      // List source files
      const listRes = await reqJson("/api/v1/packages/src_pkg/versions/1.2.3/source");
      expect(listRes.status).toBe(200);
      expect(listRes.headers.get("cache-control")).toBe("public, max-age=31536000, immutable");
      expect(listRes.body.archive_sha256).toBe(sha);
      const files = listRes.body.files as Array<{ path: string; size_bytes: number; is_binary: boolean }>;
      expect(files.map((f) => f.path)).toEqual([
        "agni.toml",
        "assets/logo.bin",
        "docs/large.txt",
        "src/main.agni",
      ]);
      expect(files.find((f) => f.path === "assets/logo.bin")?.is_binary).toBe(true);
      expect(files.find((f) => f.path === "src/main.agni")?.is_binary).toBe(false);

      // Read text file
      const textRes = await reqJson("/api/v1/packages/src_pkg/versions/1.2.3/source/src/main.agni");
      expect(textRes.status).toBe(200);
      expect(textRes.headers.get("cache-control")).toBe("public, max-age=31536000, immutable");
      expect(textRes.body.is_binary).toBe(false);
      expect(textRes.body.truncated).toBe(false);
      expect(textRes.body.content).toContain("fn main()");

      // Read binary file
      const binRes = await reqJson("/api/v1/packages/src_pkg/versions/1.2.3/source/assets/logo.bin");
      expect(binRes.status).toBe(200);
      expect(binRes.body.is_binary).toBe(true);
      expect(binRes.body.content).toBeNull();

      // Read oversized text file -> capped at 256 KiB with truncated: true
      const largeRes = await reqJson("/api/v1/packages/src_pkg/versions/1.2.3/source/docs/large.txt");
      expect(largeRes.status).toBe(200);
      expect(largeRes.body.truncated).toBe(true);
      expect((largeRes.body.content as string).length).toBe(256 * 1024);

      // Reject path traversal attempts (using %2f so WHATWG URL preserves segments for server check)
      const trav1 = await reqJson("/api/v1/packages/src_pkg/versions/1.2.3/source/%2e%2e%2fsecret");
      expect(trav1.status).toBe(400);
      const trav2 = await reqJson("/api/v1/packages/src_pkg/versions/1.2.3/source/src/..%2fsecret");
      expect(trav2.status).toBe(400);
      const trav3 = await reqJson("/api/v1/packages/src_pkg/versions/1.2.3/source/foo%00.agn");
      expect(trav3.status).toBe(400);
      const trav4 = await reqJson("/api/v1/packages/src_pkg/versions/1.2.3/source/src%5cmain.agn");
      expect(trav4.status).toBe(400);
      const travNorm = await reqJson("/api/v1/packages/src_pkg/versions/1.2.3/source/../secret");
      expect([400, 404]).toContain(travNorm.status);

      // Unknown file and unknown version return 404
      const missingFile = await reqJson("/api/v1/packages/src_pkg/versions/1.2.3/source/nope.agn");
      expect(missingFile.status).toBe(404);
      const missingVer = await reqJson("/api/v1/packages/src_pkg/versions/9.9.9/source");
      expect(missingVer.status).toBe(404);

      // Package literally named "source" must resolve anchored route prefix properly
      await publishDemoPackage(alice.token, "source", "1.0.0");
      const sourcePkgFile = await reqJson("/api/v1/packages/source/versions/1.0.0/source/src/main.agni");
      expect(sourcePkgFile.status).toBe(200);
      expect(sourcePkgFile.body.path).toBe("src/main.agni");
      expect(sourcePkgFile.body.content).toContain("fn main()");
    });
  });
});
