import { utf8ToBytes } from "@noble/hashes/utils.js";
import {
  base64UrlNoPad,
  constantTimeEqualStr,
  randomBytes,
  sha256Bytes,
  sha256TextHex,
} from "./blake3.js";
import { auditLogStatement, enforceRateLimit } from "./rate_limit.js";
import type { Env } from "./types.js";
import {
  clientIp,
  escapeHtml,
  htmlResponse,
  HttpError,
  jsonResponse,
  parseJsonBodyBounded,
} from "./types.js";

export type TokenScope = "publish" | "yank" | "owner";

const VALID_SCOPES = new Set<TokenScope>(["publish", "yank", "owner"]);
const TOKEN_PREFIX = "clynx_";
const SESSION_COOKIE = "clynx_session";
const CSRF_COOKIE = "clynx_csrf";

export interface AuthenticatedToken {
  kind: "bearer";
  tokenId: number;
  userId: number;
  githubId: number;
  githubLogin: string;
  tokenHash: string;
  scopes: Set<TokenScope>;
  expiresAt: string | null;
}

export interface OAuthSession {
  kind: "session";
  userId: number;
  githubLogin: string;
  csrf: string;
  exp: number;
}

export function normalizeScopes(rawScopes: unknown): TokenScope[] {
  if (!Array.isArray(rawScopes) || rawScopes.length === 0) {
    throw new HttpError(400, "invalid_scopes", "scopes must be a non-empty array of publish|yank|owner");
  }
  const uniq = new Set<TokenScope>();
  for (const item of rawScopes) {
    if (typeof item !== "string" || !VALID_SCOPES.has(item as TokenScope)) {
      throw new HttpError(400, "invalid_scopes", `Unknown scope '${String(item)}'`);
    }
    uniq.add(item as TokenScope);
  }
  return [...uniq].sort();
}

function parseScopesCsv(csv: string): Set<TokenScope> {
  const out = new Set<TokenScope>();
  for (const part of csv.split(",")) {
    const trimmed = part.trim() as TokenScope;
    if (VALID_SCOPES.has(trimmed)) {
      out.add(trimmed);
    }
  }
  return out;
}

function parseCookies(request: Request): Record<string, string> {
  const header = request.headers.get("cookie") ?? "";
  const out: Record<string, string> = {};
  for (const part of header.split(";")) {
    const eq = part.indexOf("=");
    if (eq <= 0) continue;
    const k = part.slice(0, eq).trim();
    const v = part.slice(eq + 1).trim();
    out[k] = v;
  }
  return out;
}

async function importHmacKey(secret: string): Promise<CryptoKey> {
  return crypto.subtle.importKey(
    "raw",
    utf8ToBytes(secret),
    { name: "HMAC", hash: "SHA-256" },
    false,
    ["sign", "verify"],
  );
}

function requireSessionSecret(env: Env): string {
  const s = env.SESSION_SECRET;
  if (!s || s.length < 16) {
    throw new HttpError(500, "server_misconfigured", "SESSION_SECRET is not configured");
  }
  return s;
}

async function signSessionCookie(env: Env, userId: number, githubLogin: string, csrf: string): Promise<string> {
  const secret = requireSessionSecret(env);
  const exp = Math.floor(Date.now() / 1000) + 3600;
  const payloadB64 = base64UrlNoPad(utf8ToBytes(JSON.stringify({ uid: userId, login: githubLogin, csrf, exp })));
  const key = await importHmacKey(secret);
  const sig = new Uint8Array(await crypto.subtle.sign("HMAC", key, utf8ToBytes(payloadB64)));
  return `${payloadB64}.${base64UrlNoPad(sig)}`;
}

function fromBase64Url(s: string): Uint8Array<ArrayBuffer> | null {
  if (!/^[A-Za-z0-9_-]+$/.test(s)) {
    return null;
  }
  const pad = (4 - (s.length % 4)) % 4;
  const b64 = s.replace(/-/g, "+").replace(/_/g, "/") + "=".repeat(pad);
  try {
    const bin = atob(b64);
    const out = new Uint8Array(new ArrayBuffer(bin.length));
    for (let i = 0; i < bin.length; i++) {
      out[i] = bin.charCodeAt(i);
    }
    return out;
  } catch {
    return null;
  }
}

export async function requireOAuthSession(request: Request, env: Env, requireCsrf: boolean): Promise<OAuthSession> {
  if (request.headers.has("authorization")) {
    throw new HttpError(
      403,
      "forbidden_token_operation",
      "Bearer API tokens cannot mint or list tokens; interactive OAuth session required",
    );
  }
  const cookies = parseCookies(request);
  const raw = cookies[SESSION_COOKIE];
  if (!raw) {
    throw new HttpError(401, "unauthorized", "Interactive OAuth session required");
  }
  const dot = raw.indexOf(".");
  if (dot <= 0) {
    throw new HttpError(401, "unauthorized", "Malformed session cookie");
  }
  const payloadB64 = raw.slice(0, dot);
  const sigB64 = raw.slice(dot + 1);
  const sigBytes = fromBase64Url(sigB64);
  if (!sigBytes) {
    throw new HttpError(401, "unauthorized", "Malformed session signature");
  }
  const key = await importHmacKey(requireSessionSecret(env));
  const okSig = await crypto.subtle.verify("HMAC", key, sigBytes, utf8ToBytes(payloadB64));
  if (!okSig) {
    throw new HttpError(401, "unauthorized", "Invalid session cookie signature");
  }
  const payloadBytes = fromBase64Url(payloadB64);
  if (!payloadBytes) {
    throw new HttpError(401, "unauthorized", "Malformed session payload");
  }
  let parsed: { uid?: unknown; login?: unknown; csrf?: unknown; exp?: unknown };
  try {
    parsed = JSON.parse(new TextDecoder().decode(payloadBytes)) as typeof parsed;
  } catch {
    throw new HttpError(401, "unauthorized", "Corrupt session payload");
  }
  const now = Math.floor(Date.now() / 1000);
  if (
    typeof parsed.uid !== "number" ||
    typeof parsed.login !== "string" ||
    typeof parsed.csrf !== "string" ||
    typeof parsed.exp !== "number" ||
    parsed.exp <= now
  ) {
    throw new HttpError(401, "unauthorized", "OAuth session expired or invalid");
  }
  if (requireCsrf) {
    const hdrCsrf = request.headers.get("x-csrf-token") ?? "";
    const cookieCsrf = cookies[CSRF_COOKIE] ?? "";
    if (
      hdrCsrf.length === 0 ||
      !constantTimeEqualStr(hdrCsrf, parsed.csrf) ||
      !constantTimeEqualStr(cookieCsrf, parsed.csrf)
    ) {
      throw new HttpError(403, "csrf_failed", "Missing or invalid X-CSRF-Token");
    }
  }
  return {
    kind: "session",
    userId: parsed.uid,
    githubLogin: parsed.login,
    csrf: parsed.csrf,
    exp: parsed.exp,
  };
}

export async function authenticateBearer(
  request: Request,
  env: Env,
  requiredScope?: TokenScope,
): Promise<AuthenticatedToken> {
  const auth = request.headers.get("authorization") ?? "";
  if (!auth.startsWith("Bearer ")) {
    throw new HttpError(401, "unauthorized", "Missing Bearer API token");
  }
  const rawToken = auth.slice(7).trim();
  if (!rawToken.startsWith(TOKEN_PREFIX) || rawToken.length < 32 || rawToken.length > 128) {
    throw new HttpError(401, "unauthorized", "Malformed API token");
  }
  const tokenHash = sha256TextHex(rawToken);
  const row = await env.DB.prepare(
    `SELECT t.id AS token_id, t.user_id, t.token_hash, t.scopes, t.expires_at, t.revoked_at,
            u.github_id, u.github_login
     FROM tokens t
     JOIN users u ON u.id = t.user_id
     WHERE t.token_hash = ?1`,
  )
    .bind(tokenHash)
    .first<{
      token_id: number;
      user_id: number;
      token_hash: string;
      scopes: string;
      expires_at: string | null;
      revoked_at: string | null;
      github_id: number;
      github_login: string;
    }>();

  if (!row || !constantTimeEqualStr(row.token_hash, tokenHash)) {
    throw new HttpError(401, "unauthorized", "Invalid API token");
  }
  if (row.revoked_at !== null) {
    throw new HttpError(401, "token_revoked", "API token has been revoked");
  }
  if (row.expires_at !== null && Date.parse(row.expires_at) <= Date.now()) {
    throw new HttpError(401, "token_expired", "API token has expired");
  }

  const scopes = parseScopesCsv(row.scopes);
  if (requiredScope && !scopes.has(requiredScope)) {
    throw new HttpError(403, "insufficient_scope", `API token missing required '${requiredScope}' scope`);
  }

  // Best-effort touch last_used_at.
  await env.DB.prepare("UPDATE tokens SET last_used_at = ?1 WHERE id = ?2")
    .bind(new Date().toISOString(), row.token_id)
    .run();

  return {
    kind: "bearer",
    tokenId: row.token_id,
    userId: row.user_id,
    githubId: row.github_id,
    githubLogin: row.github_login,
    tokenHash,
    scopes,
    expiresAt: row.expires_at,
  };
}

export async function mintApiToken(
  env: Env,
  userId: number,
  tokenName: string,
  scopes: readonly TokenScope[],
  ttlDays: number | null,
  ipHash: string,
): Promise<{ id: number; token: string; prefix: string; scopes: TokenScope[]; expiresAt: string | null }> {
  const cleanName = tokenName.trim().slice(0, 64) || "cli-token";
  const rawToken = TOKEN_PREFIX + base64UrlNoPad(randomBytes(32));
  const prefix = rawToken.slice(0, 12);
  const hash = sha256TextHex(rawToken);
  const nowIso = new Date().toISOString();
  const expiresAt =
    ttlDays !== null ? new Date(Date.now() + ttlDays * 86400 * 1000).toISOString() : null;
  const sortedScopes = normalizeScopes(scopes);

  const insertRes = await env.DB.prepare(
    `INSERT INTO tokens (user_id, name, token_prefix, token_hash, scopes, expires_at, created_at)
     VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7)`,
  )
    .bind(userId, cleanName, prefix, hash, sortedScopes.join(","), expiresAt, nowIso)
    .run();

  const tokenId = Number(insertRes.meta.last_row_id);
  await auditLogStatement(env.DB, {
    actorUserId: userId,
    tokenId,
    action: "token.create",
    detail: { name: cleanName, scopes: sortedScopes, expires_at: expiresAt },
    ipHash,
  }).run();

  return { id: tokenId, token: rawToken, prefix, scopes: sortedScopes, expiresAt };
}

async function upsertGitHubUser(
  env: Env,
  ghUser: { id: number; login: string; name?: string | null },
): Promise<{ id: number; githubLogin: string }> {
  const now = new Date().toISOString();
  await env.DB.prepare(
    `INSERT INTO users (github_id, github_login, display_name, created_at, updated_at)
     VALUES (?1, ?2, ?3, ?4, ?4)
     ON CONFLICT(github_id) DO UPDATE SET
       github_login = excluded.github_login,
       display_name = excluded.display_name,
       updated_at = excluded.updated_at`,
  )
    .bind(ghUser.id, ghUser.login, ghUser.name ?? "", now)
    .run();

  const row = await env.DB.prepare("SELECT id, github_login FROM users WHERE github_id = ?1")
    .bind(ghUser.id)
    .first<{ id: number; github_login: string }>();
  if (!row) {
    throw new HttpError(500, "db_error", "Failed to load user after upsert");
  }
  return { id: row.id, githubLogin: row.github_login };
}

async function fetchGitHubUser(accessToken: string): Promise<{ id: number; login: string; name?: string | null }> {
  const resp = await fetch("https://api.github.com/user", {
    headers: {
      authorization: `Bearer ${accessToken}`,
      accept: "application/vnd.github+json",
      "user-agent": "clynx-registry/0.1",
    },
  });
  if (!resp.ok) {
    throw new HttpError(502, "oauth_upstream_error", "Failed to fetch GitHub user profile");
  }
  const data = (await resp.json()) as { id?: unknown; login?: unknown; name?: unknown };
  if (typeof data.id !== "number" || typeof data.login !== "string" || data.login.length === 0) {
    throw new HttpError(502, "oauth_upstream_error", "GitHub profile payload missing id/login");
  }
  return {
    id: data.id,
    login: data.login,
    name: typeof data.name === "string" ? data.name : null,
  };
}

export async function handleGitHubStart(request: Request, env: Env): Promise<Response> {
  if (!env.GITHUB_CLIENT_ID) {
    throw new HttpError(500, "server_misconfigured", "GITHUB_CLIENT_ID is not configured");
  }
  const ipHash = sha256TextHex(clientIp(request)).slice(0, 16);
  await enforceRateLimit(env.DB, `auth:${ipHash}`, 600, 20);

  const url = new URL(request.url);
  const challenge = url.searchParams.get("code_challenge") ?? "";
  const portStr = url.searchParams.get("loopback_port") ?? url.searchParams.get("port");
  let loopbackPort: number | null = null;
  let clientState: string | null = null;
  if (portStr !== null) {
    const p = Number(portStr);
    if (!Number.isInteger(p) || p < 1024 || p > 65535) {
      throw new HttpError(400, "invalid_request", "loopback_port must be 1024..65535");
    }
    if (!/^[A-Za-z0-9_-]{43,128}$/.test(challenge)) {
      throw new HttpError(400, "invalid_request", "Valid S256 code_challenge required for CLI loopback login");
    }
    loopbackPort = p;
    const requestedState = url.searchParams.get("state");
    if (requestedState !== null) {
      if (!/^[A-Za-z0-9_-]{16,128}$/.test(requestedState)) {
        throw new HttpError(400, "invalid_request", "state must be 16..128 URL-safe characters");
      }
      clientState = requestedState;
    }
  }

  // Always generate server-side CSRF OAuth state; never use caller-supplied state as PK.
  const state = base64UrlNoPad(randomBytes(32));
  const stateHash = sha256TextHex(state);
  const exp = Math.floor(Date.now() / 1000) + 600;
  await env.DB.prepare(
    `INSERT INTO oauth_states (state_hash, pkce_challenge, loopback_port, client_state, expires_at)
     VALUES (?1, ?2, ?3, ?4, ?5)`,
  )
    .bind(stateHash, challenge, loopbackPort, clientState, exp)
    .run();

  const apiBase = env.API_BASE_URL.replace(/\/+$/, "");
  const ghUrl = new URL("https://github.com/login/oauth/authorize");
  ghUrl.searchParams.set("client_id", env.GITHUB_CLIENT_ID);
  ghUrl.searchParams.set("redirect_uri", `${apiBase}/auth/github/callback`);
  ghUrl.searchParams.set("scope", "read:user");
  ghUrl.searchParams.set("state", state);

  return Response.redirect(ghUrl.toString(), 302);
}

export async function handleGitHubCallback(request: Request, env: Env): Promise<Response> {
  if (!env.GITHUB_CLIENT_ID || !env.GITHUB_CLIENT_SECRET) {
    throw new HttpError(500, "server_misconfigured", "GitHub OAuth secrets not configured");
  }
  const ipHash = sha256TextHex(clientIp(request)).slice(0, 16);
  await enforceRateLimit(env.DB, `auth:${ipHash}`, 600, 20);

  const url = new URL(request.url);
  const code = url.searchParams.get("code") ?? "";
  const state = url.searchParams.get("state") ?? "";
  if (code.length === 0 || state.length < 16) {
    throw new HttpError(400, "invalid_oauth_callback", "Missing code or state parameter");
  }

  const nowSec = Math.floor(Date.now() / 1000);
  const stateHash = sha256TextHex(state);
  const row = await env.DB.prepare(
    `SELECT pkce_challenge, loopback_port, client_state
     FROM oauth_states
     WHERE state_hash = ?1 AND consumed_at IS NULL AND expires_at > ?2`,
  )
    .bind(stateHash, nowSec)
    .first<{ pkce_challenge: string; loopback_port: number | null; client_state: string | null }>();

  if (!row) {
    throw new HttpError(400, "invalid_state", "OAuth state missing, expired, or already consumed");
  }
  const consume = await env.DB.prepare(
    `UPDATE oauth_states SET consumed_at = ?1
     WHERE state_hash = ?2 AND consumed_at IS NULL AND expires_at > ?1`,
  )
    .bind(nowSec, stateHash)
    .run();
  if ((consume.meta.changes ?? 0) !== 1) {
    throw new HttpError(400, "invalid_state", "OAuth state already consumed");
  }

  const tokenResp = await fetch("https://github.com/login/oauth/access_token", {
    method: "POST",
    headers: {
      accept: "application/json",
      "content-type": "application/json",
    },
    body: JSON.stringify({
      client_id: env.GITHUB_CLIENT_ID,
      client_secret: env.GITHUB_CLIENT_SECRET,
      code,
    }),
  });
  if (!tokenResp.ok) {
    throw new HttpError(502, "oauth_upstream_error", "GitHub token exchange failed");
  }
  const tokJson = (await tokenResp.json()) as { access_token?: unknown };
  if (typeof tokJson.access_token !== "string" || tokJson.access_token.length === 0) {
    throw new HttpError(400, "oauth_exchange_failed", "GitHub did not issue an access token");
  }

  const ghProfile = await fetchGitHubUser(tokJson.access_token);
  const user = await upsertGitHubUser(env, ghProfile);

  if (row.loopback_port !== null) {
    // Issue single-use 60s code ONLY (never put bearer tokens in redirect URLs!).
    const exchangeCode = base64UrlNoPad(randomBytes(32));
    await env.DB.prepare(
      `INSERT INTO oauth_codes (code_hash, user_id, pkce_challenge, loopback_port, expires_at)
       VALUES (?1, ?2, ?3, ?4, ?5)`,
    )
      .bind(sha256TextHex(exchangeCode), user.id, row.pkce_challenge, row.loopback_port, nowSec + 60)
      .run();

    const dest = new URL(`http://127.0.0.1:${row.loopback_port}/callback`);
    dest.searchParams.set("code", exchangeCode);
    dest.searchParams.set("state", row.client_state ?? state);
    return Response.redirect(dest.toString(), 302);
  }

  const csrf = base64UrlNoPad(randomBytes(24));
  const sessionCookie = await signSessionCookie(env, user.id, user.githubLogin, csrf);
  const secureAttr = env.API_BASE_URL.startsWith("https://") ? "; Secure" : "";
  const safeLogin = escapeHtml(user.githubLogin);
  const html = `<!doctype html><html><head><meta charset="utf-8"><title>clynx Registry Login</title></head><body><h1>Signed in as ${safeLogin}</h1><p>OAuth session cookie is active. Use <code>POST /api/v1/tokens</code> with your CSRF token or close this window.</p></body></html>`;
  const resp = htmlResponse(html, 200);
  resp.headers.append(
    "set-cookie",
    `${SESSION_COOKIE}=${sessionCookie}; HttpOnly; Path=/; SameSite=Lax; Max-Age=3600${secureAttr}`,
  );
  resp.headers.append(
    "set-cookie",
    `${CSRF_COOKIE}=${csrf}; Path=/; SameSite=Lax; Max-Age=3600${secureAttr}`,
  );
  return resp;
}

export async function handleAuthExchange(request: Request, env: Env): Promise<Response> {
  const ipHash = sha256TextHex(clientIp(request)).slice(0, 16);
  await enforceRateLimit(env.DB, `auth:exchange:${ipHash}`, 600, 20);

  const body = await parseJsonBodyBounded<{
    code?: unknown;
    code_verifier?: unknown;
    loopback_port?: unknown;
    token_name?: unknown;
    scopes?: unknown;
    ttl_days?: unknown;
  }>(request);

  if (
    typeof body.code !== "string" ||
    typeof body.code_verifier !== "string" ||
    typeof body.loopback_port !== "number"
  ) {
    throw new HttpError(400, "invalid_request", "Missing code, code_verifier, or loopback_port");
  }
  if (!/^[A-Za-z0-9._~-]{43,128}$/.test(body.code_verifier)) {
    throw new HttpError(400, "invalid_pkce", "Invalid PKCE code_verifier format");
  }

  const nowSec = Math.floor(Date.now() / 1000);
  const codeHash = sha256TextHex(body.code);
  const row = await env.DB.prepare(
    `SELECT c.user_id, c.pkce_challenge, c.loopback_port, u.github_login
     FROM oauth_codes c
     JOIN users u ON u.id = c.user_id
     WHERE c.code_hash = ?1 AND c.consumed_at IS NULL AND c.expires_at > ?2`,
  )
    .bind(codeHash, nowSec)
    .first<{
      user_id: number;
      pkce_challenge: string;
      loopback_port: number;
      github_login: string;
    }>();

  if (!row || row.loopback_port !== body.loopback_port) {
    throw new HttpError(400, "invalid_code", "Exchange code missing, expired, or port mismatch");
  }
  const computedChallenge = base64UrlNoPad(sha256Bytes(utf8ToBytes(body.code_verifier)));
  if (!constantTimeEqualStr(computedChallenge, row.pkce_challenge)) {
    throw new HttpError(403, "invalid_pkce", "PKCE code_verifier verification failed");
  }
  const consume = await env.DB.prepare(
    `UPDATE oauth_codes SET consumed_at = ?1
     WHERE code_hash = ?2 AND consumed_at IS NULL AND expires_at > ?1`,
  )
    .bind(nowSec, codeHash)
    .run();
  if ((consume.meta.changes ?? 0) !== 1) {
    throw new HttpError(400, "invalid_code", "Exchange code already consumed");
  }

  const scopes = body.scopes !== undefined ? normalizeScopes(body.scopes) : (["publish", "yank", "owner"] as TokenScope[]);
  const ttlDays = typeof body.ttl_days === "number" && body.ttl_days > 0 ? Math.min(365, Math.floor(body.ttl_days)) : 90;
  const tokenName = typeof body.token_name === "string" ? body.token_name : "clynx-cli";
  const minted = await mintApiToken(env, row.user_id, tokenName, scopes, ttlDays, ipHash);

  return jsonResponse({
    token: minted.token,
    token_prefix: minted.prefix,
    scopes: minted.scopes,
    expires_at: minted.expiresAt,
    github_login: row.github_login,
  });
}

export async function handleDeviceStart(request: Request, env: Env): Promise<Response> {
  if (!env.GITHUB_CLIENT_ID) {
    throw new HttpError(500, "server_misconfigured", "GITHUB_CLIENT_ID is not configured");
  }
  const ipHash = sha256TextHex(clientIp(request)).slice(0, 16);
  await enforceRateLimit(env.DB, `auth:${ipHash}`, 600, 20);

  const body = await parseJsonBodyBounded<{ token_name?: unknown; scopes?: unknown }>(request).catch(() => ({
    token_name: "clynx-cli-device",
    scopes: undefined,
  }));
  const scopes = body.scopes !== undefined ? normalizeScopes(body.scopes) : (["publish", "yank", "owner"] as TokenScope[]);
  const tokenName = typeof body.token_name === "string" ? body.token_name : "clynx-cli-device";

  const ghResp = await fetch("https://github.com/login/device/code", {
    method: "POST",
    headers: {
      accept: "application/json",
      "content-type": "application/json",
    },
    body: JSON.stringify({
      client_id: env.GITHUB_CLIENT_ID,
      scope: "read:user",
    }),
  });
  if (!ghResp.ok) {
    throw new HttpError(502, "oauth_upstream_error", "GitHub Device Flow initialization failed");
  }
  const ghJson = (await ghResp.json()) as {
    device_code?: unknown;
    user_code?: unknown;
    verification_uri?: unknown;
    expires_in?: unknown;
    interval?: unknown;
  };
  if (
    typeof ghJson.device_code !== "string" ||
    typeof ghJson.user_code !== "string" ||
    typeof ghJson.verification_uri !== "string"
  ) {
    throw new HttpError(502, "oauth_upstream_error", "Malformed GitHub Device Flow response");
  }

  const flowToken = base64UrlNoPad(randomBytes(32));
  const expiresIn = typeof ghJson.expires_in === "number" ? ghJson.expires_in : 900;
  const nowSec = Math.floor(Date.now() / 1000);
  await env.DB.prepare(
    `INSERT INTO device_flows (flow_hash, github_device_code, token_name, scopes, expires_at)
     VALUES (?1, ?2, ?3, ?4, ?5)`,
  )
    .bind(
      sha256TextHex(flowToken),
      ghJson.device_code,
      tokenName.slice(0, 64),
      scopes.join(","),
      nowSec + expiresIn,
    )
    .run();

  return jsonResponse({
    device_code: flowToken,
    flow_token: flowToken,
    user_code: ghJson.user_code,
    verification_uri: ghJson.verification_uri,
    expires_in: expiresIn,
    interval: typeof ghJson.interval === "number" ? ghJson.interval : 5,
  });
}

export async function handleDevicePoll(request: Request, env: Env): Promise<Response> {
  if (!env.GITHUB_CLIENT_ID) {
    throw new HttpError(500, "server_misconfigured", "GITHUB_CLIENT_ID is not configured");
  }
  const ipHash = sha256TextHex(clientIp(request)).slice(0, 16);
  await enforceRateLimit(env.DB, `auth:device-poll:${ipHash}`, 600, 20);

  const body = await parseJsonBodyBounded<{ device_code?: unknown; flow_token?: unknown; token_name?: unknown }>(request);
  const flowToken =
    typeof body.device_code === "string"
      ? body.device_code
      : typeof body.flow_token === "string"
        ? body.flow_token
        : null;
  if (!flowToken || flowToken.length < 16) {
    throw new HttpError(400, "invalid_request", "Missing device_code or flow_token");
  }
  const nowSec = Math.floor(Date.now() / 1000);
  const flowHash = sha256TextHex(flowToken);
  const row = await env.DB.prepare(
    `SELECT github_device_code, token_name, scopes
     FROM device_flows
     WHERE flow_hash = ?1 AND consumed_at IS NULL AND expires_at > ?2`,
  )
    .bind(flowHash, nowSec)
    .first<{ github_device_code: string; token_name: string; scopes: string }>();

  if (!row) {
    throw new HttpError(400, "invalid_flow", "Device flow token missing, expired, or already completed");
  }

  const ghResp = await fetch("https://github.com/login/oauth/access_token", {
    method: "POST",
    headers: {
      accept: "application/json",
      "content-type": "application/json",
    },
    body: JSON.stringify({
      client_id: env.GITHUB_CLIENT_ID,
      device_code: row.github_device_code,
      grant_type: "urn:ietf:params:oauth:grant-type:device_code",
    }),
  });
  if (!ghResp.ok) {
    throw new HttpError(502, "oauth_upstream_error", "GitHub Device Flow poll failed");
  }
  const ghJson = (await ghResp.json()) as { access_token?: unknown; error?: unknown };
  if (typeof ghJson.error === "string") {
    if (ghJson.error === "authorization_pending" || ghJson.error === "slow_down") {
      return jsonResponse({ status: ghJson.error }, 202);
    }
    throw new HttpError(400, "oauth_device_error", `Device authorization failed: ${ghJson.error}`);
  }
  if (typeof ghJson.access_token !== "string" || ghJson.access_token.length === 0) {
    throw new HttpError(502, "oauth_upstream_error", "Missing GitHub access token");
  }

  const consume = await env.DB.prepare(
    `UPDATE device_flows SET consumed_at = ?1
     WHERE flow_hash = ?2 AND consumed_at IS NULL AND expires_at > ?1`,
  )
    .bind(nowSec, flowHash)
    .run();
  if ((consume.meta.changes ?? 0) !== 1) {
    throw new HttpError(400, "invalid_flow", "Device flow already completed");
  }

  const ghUser = await fetchGitHubUser(ghJson.access_token);
  const user = await upsertGitHubUser(env, ghUser);
  const scopes = [...parseScopesCsv(row.scopes)];
  const tokenName =
    typeof body.token_name === "string" && body.token_name.trim().length > 0
      ? body.token_name.trim().slice(0, 64)
      : row.token_name;
  const minted = await mintApiToken(env, user.id, tokenName, scopes, 90, ipHash);

  return jsonResponse({
    status: "complete",
    token: minted.token,
    token_prefix: minted.prefix,
    scopes: minted.scopes,
    expires_at: minted.expiresAt,
    github_login: user.githubLogin,
  });
}

export async function handleWhoami(request: Request, env: Env): Promise<Response> {
  const auth = await authenticateBearer(request, env);
  return jsonResponse({
    github_login: auth.githubLogin,
    scopes: [...auth.scopes].sort(),
    expires_at: auth.expiresAt,
  });
}

export async function handleCreateToken(request: Request, env: Env): Promise<Response> {
  const session = await requireOAuthSession(request, env, true);
  const body = await parseJsonBodyBounded<{ name?: unknown; scopes?: unknown; ttl_days?: unknown }>(request);
  if (typeof body.name !== "string" || body.name.trim().length === 0) {
    throw new HttpError(400, "invalid_request", "Token name must be a non-empty string");
  }
  const scopes = normalizeScopes(body.scopes);
  let ttlDays: number | null = null;
  if (body.ttl_days !== undefined && body.ttl_days !== null) {
    if (typeof body.ttl_days !== "number" || !Number.isInteger(body.ttl_days) || body.ttl_days < 1 || body.ttl_days > 365) {
      throw new HttpError(400, "invalid_request", "ttl_days must be an integer between 1 and 365");
    }
    ttlDays = body.ttl_days;
  }
  const ipHash = sha256TextHex(clientIp(request)).slice(0, 16);
  const minted = await mintApiToken(env, session.userId, body.name, scopes, ttlDays, ipHash);
  return jsonResponse(
    {
      id: minted.id,
      name: body.name.trim().slice(0, 64),
      token: minted.token,
      token_prefix: minted.prefix,
      scopes: minted.scopes,
      expires_at: minted.expiresAt,
    },
    201,
  );
}

export async function handleListTokens(request: Request, env: Env): Promise<Response> {
  const session = await requireOAuthSession(request, env, false);
  const res = await env.DB.prepare(
    `SELECT id, name, token_prefix, scopes, expires_at, last_used_at, revoked_at, created_at
     FROM tokens WHERE user_id = ?1 ORDER BY id DESC`,
  )
    .bind(session.userId)
    .all<{
      id: number;
      name: string;
      token_prefix: string;
      scopes: string;
      expires_at: string | null;
      last_used_at: string | null;
      revoked_at: string | null;
      created_at: string;
    }>();
  return jsonResponse({ tokens: res.results });
}

export async function handleRevokeToken(request: Request, env: Env, idStr: string): Promise<Response> {
  const targetId = Number(idStr);
  if (!Number.isInteger(targetId) || targetId < 1) {
    throw new HttpError(400, "invalid_request", "Invalid token ID");
  }
  const ipHash = sha256TextHex(clientIp(request)).slice(0, 16);
  const nowIso = new Date().toISOString();

  let actorUserId: number;
  if (request.headers.has("authorization")) {
    const bearer = await authenticateBearer(request, env);
    if (bearer.tokenId !== targetId) {
      throw new HttpError(403, "forbidden", "Bearer tokens can only revoke themselves");
    }
    actorUserId = bearer.userId;
  } else {
    const session = await requireOAuthSession(request, env, true);
    actorUserId = session.userId;
  }

  const upd = await env.DB.prepare(
    "UPDATE tokens SET revoked_at = ?1 WHERE id = ?2 AND user_id = ?3 AND revoked_at IS NULL",
  )
    .bind(nowIso, targetId, actorUserId)
    .run();
  if ((upd.meta.changes ?? 0) !== 1) {
    throw new HttpError(404, "not_found", "Active token not found for user");
  }
  await auditLogStatement(env.DB, {
    actorUserId,
    tokenId: targetId,
    action: "token.revoke",
    ipHash,
  }).run();

  return jsonResponse({ revoked: true, id: targetId });
}
