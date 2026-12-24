import { utf8ToBytes } from "@noble/hashes/utils.js";
import { and, count, desc, eq, gt, isNull, sql } from "drizzle-orm";
import type { Context } from "hono";
import { Hono } from "hono";
import {
  base64UrlNoPad,
  constantTimeEqualStr,
  randomBytes,
  sha256Bytes,
  sha256TextHex,
} from "./blake3.js";
import { auditLogInsert, enforceRateLimit } from "./rate_limit.js";
import { createDb, deviceFlows, oauthCodes, oauthStates, tokens, users } from "./schema.js";
import type { AppEnv, Env } from "./types.js";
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
const TOKEN_PREFIX = "agni_";
const SESSION_COOKIE = "agni_session";
const CSRF_COOKIE = "agni_csrf";
const OAUTH_RETURN_COOKIE = "agni_oauth_next";
const MAX_ACTIVE_TOKENS_PER_USER = 25;
const LAST_USED_UPDATE_INTERVAL_MS = 3600 * 1000;

function sanitizeReturnTo(raw: string | undefined): string | null {
  if (!raw) {
    return null;
  }
  const trimmed = raw.trim();
  if (
    trimmed.length === 0 ||
    trimmed.length > 256 ||
    !trimmed.startsWith("/") ||
    trimmed.startsWith("//") ||
    trimmed.includes("\\") ||
    /[\s\r\n\0]/.test(trimmed)
  ) {
    return null;
  }
  return trimmed;
}

export interface AuthenticatedToken {
  kind: "bearer";
  tokenId: number;
  userId: number;
  githubId: number;
  githubLogin: string;
  tokenHash: string;
  scopes: Set<TokenScope>;
  packagePublishScopes: Set<string>;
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

function parsePackagePublishScopesCsv(csv: string): Set<string> {
  const out = new Set<string>();
  for (const part of csv.split(",")) {
    const trimmed = part.trim();
    if (trimmed.startsWith("publish:") && trimmed.length > 8) {
      out.add(trimmed.slice(8));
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

export interface AuthenticatedSession {
  kind: "session";
  tokenId: null;
  userId: number;
  githubLogin: string;
}

export async function authenticateSessionOrBearer(
  request: Request,
  env: Env,
  requiredScope?: TokenScope,
): Promise<AuthenticatedToken | AuthenticatedSession> {
  if (request.headers.has("authorization")) {
    return authenticateBearer(request, env, requiredScope);
  }
  const session = await requireOAuthSession(request, env, true);
  return {
    kind: "session",
    tokenId: null,
    userId: session.userId,
    githubLogin: session.githubLogin,
  };
}

export async function authenticateBearer(
  request: Request,
  env: Env,
  requiredScope?: TokenScope,
  targetPackage?: string,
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
  const db = createDb(env.DB);
  const row = await db
    .select({
      tokenId: tokens.id,
      userId: tokens.userId,
      tokenHash: tokens.tokenHash,
      scopes: tokens.scopes,
      expiresAt: tokens.expiresAt,
      lastUsedAt: tokens.lastUsedAt,
      revokedAt: tokens.revokedAt,
      githubId: users.githubId,
      githubLogin: users.githubLogin,
    })
    .from(tokens)
    .innerJoin(users, eq(users.id, tokens.userId))
    .where(eq(tokens.tokenHash, tokenHash))
    .get();

  if (!row || !constantTimeEqualStr(row.tokenHash, tokenHash)) {
    const ipHash = sha256TextHex(clientIp(request)).slice(0, 16);
    await enforceRateLimit(db, `badtoken:${ipHash}`, 300, 30, env.RL_AUTH);
    throw new HttpError(401, "unauthorized", "Invalid API token");
  }
  if (row.revokedAt !== null) {
    throw new HttpError(401, "token_revoked", "API token has been revoked");
  }
  if (row.expiresAt !== null && Date.parse(row.expiresAt) <= Date.now()) {
    throw new HttpError(401, "token_expired", "API token has expired");
  }

  const scopes = parseScopesCsv(row.scopes);
  const packagePublishScopes = parsePackagePublishScopesCsv(row.scopes);
  if (requiredScope) {
    const allowedByGlobal = scopes.has(requiredScope);
    const allowedByPkgPublish =
      requiredScope === "publish" &&
      targetPackage !== undefined &&
      packagePublishScopes.has(targetPackage);
    if (!allowedByGlobal && !allowedByPkgPublish) {
      throw new HttpError(403, "insufficient_scope", `API token missing required '${requiredScope}' scope`);
    }
  }

  // Throttle last_used_at updates to at most once per hour per token.
  const nowMs = Date.now();
  const lastUsedMs = row.lastUsedAt ? Date.parse(row.lastUsedAt) : NaN;
  if (!Number.isFinite(lastUsedMs) || nowMs - lastUsedMs >= LAST_USED_UPDATE_INTERVAL_MS) {
    await db
      .update(tokens)
      .set({ lastUsedAt: new Date(nowMs).toISOString() })
      .where(eq(tokens.id, row.tokenId));
  }

  return {
    kind: "bearer",
    tokenId: row.tokenId,
    userId: row.userId,
    githubId: row.githubId,
    githubLogin: row.githubLogin,
    tokenHash,
    scopes,
    packagePublishScopes,
    expiresAt: row.expiresAt,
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

  const db = createDb(env.DB);
  const activeCountRow = await db
    .select({ cnt: count() })
    .from(tokens)
    .where(and(eq(tokens.userId, userId), isNull(tokens.revokedAt)))
    .get();
  if ((activeCountRow?.cnt ?? 0) >= MAX_ACTIVE_TOKENS_PER_USER) {
    throw new HttpError(
      403,
      "token_limit_exceeded",
      `Maximum of ${MAX_ACTIVE_TOKENS_PER_USER} active API tokens per user; revoke an unused token first`,
    );
  }

  const inserted = await db
    .insert(tokens)
    .values({
      userId,
      name: cleanName,
      tokenPrefix: prefix,
      tokenHash: hash,
      scopes: sortedScopes.join(","),
      expiresAt,
      createdAt: nowIso,
    })
    .returning({ id: tokens.id })
    .get();

  if (!inserted) {
    throw new HttpError(500, "db_error", "Failed to persist API token");
  }

  await auditLogInsert(db, {
    actorUserId: userId,
    tokenId: inserted.id,
    action: "token.create",
    detail: { name: cleanName, scopes: sortedScopes, expires_at: expiresAt },
    ipHash,
  });

  return { id: inserted.id, token: rawToken, prefix, scopes: sortedScopes, expiresAt };
}

async function upsertGitHubUser(
  env: Env,
  ghUser: { id: number; login: string; name?: string | null; createdAt?: string | null },
): Promise<{ id: number; githubLogin: string }> {
  const now = new Date().toISOString();
  const db = createDb(env.DB);
  const row = await db
    .insert(users)
    .values({
      githubId: ghUser.id,
      githubLogin: ghUser.login,
      displayName: ghUser.name ?? "",
      githubCreatedAt: ghUser.createdAt ?? null,
      createdAt: now,
      updatedAt: now,
    })
    .onConflictDoUpdate({
      target: users.githubId,
      set: {
        githubLogin: sql`excluded.github_login`,
        displayName: sql`excluded.display_name`,
        githubCreatedAt: sql`COALESCE(excluded.github_created_at, ${users.githubCreatedAt})`,
        updatedAt: sql`excluded.updated_at`,
      },
    })
    .returning({ id: users.id, githubLogin: users.githubLogin })
    .get();

  if (!row) {
    throw new HttpError(500, "db_error", "Failed to load user after upsert");
  }
  return row;
}

async function fetchGitHubUser(
  accessToken: string,
): Promise<{ id: number; login: string; name?: string | null; createdAt?: string | null }> {
  const resp = await fetch("https://api.github.com/user", {
    headers: {
      authorization: `Bearer ${accessToken}`,
      accept: "application/vnd.github+json",
      "user-agent": "agni-registry/0.1",
    },
  });
  if (!resp.ok) {
    throw new HttpError(502, "oauth_upstream_error", "Failed to fetch GitHub user profile");
  }
  const data = (await resp.json()) as {
    id?: unknown;
    login?: unknown;
    name?: unknown;
    created_at?: unknown;
  };
  if (typeof data.id !== "number" || typeof data.login !== "string" || data.login.length === 0) {
    throw new HttpError(502, "oauth_upstream_error", "GitHub profile payload missing id/login");
  }
  return {
    id: data.id,
    login: data.login,
    name: typeof data.name === "string" ? data.name : null,
    createdAt: typeof data.created_at === "string" ? data.created_at : null,
  };
}

export async function handleGitHubStart(c: Context<AppEnv>): Promise<Response> {
  const env = c.env;
  if (!env.GITHUB_CLIENT_ID) {
    throw new HttpError(500, "server_misconfigured", "GITHUB_CLIENT_ID is not configured");
  }
  const db = createDb(env.DB);
  const ipHash = sha256TextHex(clientIp(c.req.raw)).slice(0, 16);
  await enforceRateLimit(db, `auth:${ipHash}`, 600, 20, env.RL_AUTH);

  const challenge = c.req.query("code_challenge") ?? "";
  const portStr = c.req.query("loopback_port") ?? c.req.query("port") ?? null;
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
    const requestedState = c.req.query("state") ?? null;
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
  await db.insert(oauthStates).values({
    stateHash,
    pkceChallenge: challenge,
    loopbackPort,
    clientState,
    expiresAt: exp,
  });

  const apiBase = env.API_BASE_URL.replace(/\/+$/, "");
  const ghUrl = new URL("https://github.com/login/oauth/authorize");
  ghUrl.searchParams.set("client_id", env.GITHUB_CLIENT_ID);
  ghUrl.searchParams.set("redirect_uri", `${apiBase}/auth/github/callback`);
  ghUrl.searchParams.set("scope", "read:user");
  ghUrl.searchParams.set("state", state);

  const resp = c.redirect(ghUrl.toString(), 302);
  if (loopbackPort === null) {
    const returnTo = sanitizeReturnTo(c.req.query("return_to"));
    if (returnTo) {
      const secureAttr = env.API_BASE_URL.startsWith("https://") ? "; Secure" : "";
      resp.headers.append(
        "set-cookie",
        `${OAUTH_RETURN_COOKIE}=${encodeURIComponent(returnTo)}; HttpOnly; Path=/auth/github/callback; SameSite=Lax; Max-Age=600${secureAttr}`,
      );
    }
  }
  return resp;
}

export async function handleGitHubCallback(c: Context<AppEnv>): Promise<Response> {
  const env = c.env;
  if (!env.GITHUB_CLIENT_ID || !env.GITHUB_CLIENT_SECRET) {
    throw new HttpError(500, "server_misconfigured", "GitHub OAuth secrets not configured");
  }
  const db = createDb(env.DB);
  const ipHash = sha256TextHex(clientIp(c.req.raw)).slice(0, 16);
  await enforceRateLimit(db, `auth:${ipHash}`, 600, 20, env.RL_AUTH);

  const code = c.req.query("code") ?? "";
  const state = c.req.query("state") ?? "";
  if (code.length === 0 || state.length < 16) {
    throw new HttpError(400, "invalid_oauth_callback", "Missing code or state parameter");
  }

  const nowSec = Math.floor(Date.now() / 1000);
  const stateHash = sha256TextHex(state);
  const row = await db
    .select({
      pkceChallenge: oauthStates.pkceChallenge,
      loopbackPort: oauthStates.loopbackPort,
      clientState: oauthStates.clientState,
    })
    .from(oauthStates)
    .where(and(eq(oauthStates.stateHash, stateHash), isNull(oauthStates.consumedAt), gt(oauthStates.expiresAt, nowSec)))
    .get();

  if (!row) {
    throw new HttpError(400, "invalid_state", "OAuth state missing, expired, or already consumed");
  }
  const consume = await db
    .update(oauthStates)
    .set({ consumedAt: nowSec })
    .where(and(eq(oauthStates.stateHash, stateHash), isNull(oauthStates.consumedAt), gt(oauthStates.expiresAt, nowSec)))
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

  if (row.loopbackPort !== null) {
    // Issue single-use 60s code ONLY (never put bearer tokens in redirect URLs!).
    const exchangeCode = base64UrlNoPad(randomBytes(32));
    await db.insert(oauthCodes).values({
      codeHash: sha256TextHex(exchangeCode),
      userId: user.id,
      pkceChallenge: row.pkceChallenge,
      loopbackPort: row.loopbackPort,
      expiresAt: nowSec + 60,
    });

    const dest = new URL(`http://127.0.0.1:${row.loopbackPort}/callback`);
    dest.searchParams.set("code", exchangeCode);
    dest.searchParams.set("state", row.clientState ?? state);
    return c.redirect(dest.toString(), 302);
  }

  const csrf = base64UrlNoPad(randomBytes(24));
  const sessionCookie = await signSessionCookie(env, user.id, user.githubLogin, csrf);
  const secureAttr = env.API_BASE_URL.startsWith("https://") ? "; Secure" : "";
  const rawReturnCookie = parseCookies(c.req.raw)[OAUTH_RETURN_COOKIE];
  let returnTo: string | null = null;
  if (rawReturnCookie) {
    try {
      returnTo = sanitizeReturnTo(decodeURIComponent(rawReturnCookie));
    } catch {
      returnTo = null;
    }
  }

  let resp: Response;
  if (returnTo) {
    const targetUrl = new URL(returnTo, env.API_BASE_URL).toString();
    resp = new Response(null, { status: 302, headers: { location: targetUrl } });
  } else {
    const safeLogin = escapeHtml(user.githubLogin);
    const html = `<!doctype html><html><head><meta charset="utf-8"><title>agni Registry Login</title></head><body><h1>Signed in as ${safeLogin}</h1><p>OAuth session cookie is active. Use <code>POST /api/v1/tokens</code> with your CSRF token or close this window.</p></body></html>`;
    resp = htmlResponse(html, 200);
  }
  resp.headers.append(
    "set-cookie",
    `${SESSION_COOKIE}=${sessionCookie}; HttpOnly; Path=/; SameSite=Lax; Max-Age=3600${secureAttr}`,
  );
  resp.headers.append(
    "set-cookie",
    `${CSRF_COOKIE}=${csrf}; Path=/; SameSite=Lax; Max-Age=3600${secureAttr}`,
  );
  if (rawReturnCookie !== undefined) {
    resp.headers.append(
      "set-cookie",
      `${OAUTH_RETURN_COOKIE}=; HttpOnly; Path=/auth/github/callback; SameSite=Lax; Max-Age=0${secureAttr}`,
    );
  }
  return resp;
}

export async function handleAuthExchange(c: Context<AppEnv>): Promise<Response> {
  const env = c.env;
  const db = createDb(env.DB);
  const ipHash = sha256TextHex(clientIp(c.req.raw)).slice(0, 16);
  await enforceRateLimit(db, `auth:exchange:${ipHash}`, 600, 20, env.RL_AUTH);

  const body = await parseJsonBodyBounded<{
    code?: unknown;
    code_verifier?: unknown;
    loopback_port?: unknown;
    token_name?: unknown;
    scopes?: unknown;
    ttl_days?: unknown;
  }>(c.req.raw);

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
  const row = await db
    .select({
      userId: oauthCodes.userId,
      pkceChallenge: oauthCodes.pkceChallenge,
      loopbackPort: oauthCodes.loopbackPort,
      githubLogin: users.githubLogin,
    })
    .from(oauthCodes)
    .innerJoin(users, eq(users.id, oauthCodes.userId))
    .where(and(eq(oauthCodes.codeHash, codeHash), isNull(oauthCodes.consumedAt), gt(oauthCodes.expiresAt, nowSec)))
    .get();

  if (!row || row.loopbackPort !== body.loopback_port) {
    throw new HttpError(400, "invalid_code", "Exchange code missing, expired, or port mismatch");
  }
  const computedChallenge = base64UrlNoPad(sha256Bytes(utf8ToBytes(body.code_verifier)));
  if (!constantTimeEqualStr(computedChallenge, row.pkceChallenge)) {
    throw new HttpError(403, "invalid_pkce", "PKCE code_verifier verification failed");
  }
  const consume = await db
    .update(oauthCodes)
    .set({ consumedAt: nowSec })
    .where(and(eq(oauthCodes.codeHash, codeHash), isNull(oauthCodes.consumedAt), gt(oauthCodes.expiresAt, nowSec)))
    .run();
  if ((consume.meta.changes ?? 0) !== 1) {
    throw new HttpError(400, "invalid_code", "Exchange code already consumed");
  }

  const scopes = body.scopes !== undefined ? normalizeScopes(body.scopes) : (["publish", "yank", "owner"] as TokenScope[]);
  const ttlDays = typeof body.ttl_days === "number" && body.ttl_days > 0 ? Math.min(365, Math.floor(body.ttl_days)) : 90;
  const tokenName = typeof body.token_name === "string" ? body.token_name : "agni-cli";
  const minted = await mintApiToken(env, row.userId, tokenName, scopes, ttlDays, ipHash);

  return jsonResponse({
    token: minted.token,
    token_prefix: minted.prefix,
    scopes: minted.scopes,
    expires_at: minted.expiresAt,
    github_login: row.githubLogin,
  });
}

export async function handleDeviceStart(c: Context<AppEnv>): Promise<Response> {
  const env = c.env;
  if (!env.GITHUB_CLIENT_ID) {
    throw new HttpError(500, "server_misconfigured", "GITHUB_CLIENT_ID is not configured");
  }
  const db = createDb(env.DB);
  const ipHash = sha256TextHex(clientIp(c.req.raw)).slice(0, 16);
  await enforceRateLimit(db, `auth:${ipHash}`, 600, 20, env.RL_AUTH);

  const body = await parseJsonBodyBounded<{ token_name?: unknown; scopes?: unknown }>(c.req.raw).catch(() => ({
    token_name: "agni-cli-device",
    scopes: undefined,
  }));
  const scopes = body.scopes !== undefined ? normalizeScopes(body.scopes) : (["publish", "yank", "owner"] as TokenScope[]);
  const tokenName = typeof body.token_name === "string" ? body.token_name : "agni-cli-device";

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
  await db.insert(deviceFlows).values({
    flowHash: sha256TextHex(flowToken),
    githubDeviceCode: ghJson.device_code,
    tokenName: tokenName.slice(0, 64),
    scopes: scopes.join(","),
    expiresAt: nowSec + expiresIn,
  });

  return jsonResponse({
    device_code: flowToken,
    flow_token: flowToken,
    user_code: ghJson.user_code,
    verification_uri: ghJson.verification_uri,
    expires_in: expiresIn,
    interval: typeof ghJson.interval === "number" ? ghJson.interval : 5,
  });
}

export async function handleDevicePoll(c: Context<AppEnv>): Promise<Response> {
  const env = c.env;
  if (!env.GITHUB_CLIENT_ID) {
    throw new HttpError(500, "server_misconfigured", "GITHUB_CLIENT_ID is not configured");
  }
  const db = createDb(env.DB);
  const ipHash = sha256TextHex(clientIp(c.req.raw)).slice(0, 16);
  await enforceRateLimit(db, `auth:device-poll:${ipHash}`, 600, 20, env.RL_AUTH);

  const body = await parseJsonBodyBounded<{ device_code?: unknown; flow_token?: unknown; token_name?: unknown }>(c.req.raw);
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
  const row = await db
    .select({
      githubDeviceCode: deviceFlows.githubDeviceCode,
      tokenName: deviceFlows.tokenName,
      scopes: deviceFlows.scopes,
    })
    .from(deviceFlows)
    .where(and(eq(deviceFlows.flowHash, flowHash), isNull(deviceFlows.consumedAt), gt(deviceFlows.expiresAt, nowSec)))
    .get();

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
      device_code: row.githubDeviceCode,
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

  const consume = await db
    .update(deviceFlows)
    .set({ consumedAt: nowSec })
    .where(and(eq(deviceFlows.flowHash, flowHash), isNull(deviceFlows.consumedAt), gt(deviceFlows.expiresAt, nowSec)))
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
      : row.tokenName;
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

export async function handleWhoami(c: Context<AppEnv>): Promise<Response> {
  const db = createDb(c.env.DB);
  const ipHash = sha256TextHex(clientIp(c.req.raw)).slice(0, 16);
  await enforceRateLimit(db, `whoami:${ipHash}`, 60, 60, c.env.RL_PUBLIC);
  const auth = await authenticateBearer(c.req.raw, c.env);
  const allScopes = [
    ...auth.scopes,
    ...[...auth.packagePublishScopes].map((pkg) => `publish:${pkg}`),
  ].sort();
  return jsonResponse({
    github_login: auth.githubLogin,
    scopes: allScopes,
    expires_at: auth.expiresAt,
  });
}

export async function handleMe(c: Context<AppEnv>): Promise<Response> {
  const session = await requireOAuthSession(c.req.raw, c.env, false);
  const db = createDb(c.env.DB);
  const row = await db
    .select({
      displayName: users.displayName,
      createdAt: users.createdAt,
    })
    .from(users)
    .where(eq(users.id, session.userId))
    .get();
  return jsonResponse({
    github_login: session.githubLogin,
    display_name: row?.displayName ?? "",
    created_at: row?.createdAt ?? "",
    csrf_token: session.csrf,
  });
}

export async function handleLogout(c: Context<AppEnv>): Promise<Response> {
  const cookies = parseCookies(c.req.raw);
  if (cookies[SESSION_COOKIE]) {
    await requireOAuthSession(c.req.raw, c.env, true);
  }
  const secureAttr = c.env.API_BASE_URL.startsWith("https://") ? "; Secure" : "";
  const resp = jsonResponse({ ok: true });
  resp.headers.append(
    "set-cookie",
    `${SESSION_COOKIE}=; HttpOnly; Path=/; SameSite=Lax; Max-Age=0${secureAttr}`,
  );
  resp.headers.append(
    "set-cookie",
    `${CSRF_COOKIE}=; Path=/; SameSite=Lax; Max-Age=0${secureAttr}`,
  );
  return resp;
}

export async function handleCreateToken(c: Context<AppEnv>): Promise<Response> {
  const env = c.env;
  const session = await requireOAuthSession(c.req.raw, env, true);
  const db = createDb(env.DB);
  await enforceRateLimit(db, `token:u:${session.userId}`, 3600, 20, env.RL_AUTH);
  const body = await parseJsonBodyBounded<{ name?: unknown; scopes?: unknown; ttl_days?: unknown }>(c.req.raw);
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
  const ipHash = sha256TextHex(clientIp(c.req.raw)).slice(0, 16);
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

export async function handleListTokens(c: Context<AppEnv>): Promise<Response> {
  const session = await requireOAuthSession(c.req.raw, c.env, false);
  const db = createDb(c.env.DB);
  const rows = await db
    .select({
      id: tokens.id,
      name: tokens.name,
      token_prefix: tokens.tokenPrefix,
      scopes: tokens.scopes,
      expires_at: tokens.expiresAt,
      last_used_at: tokens.lastUsedAt,
      revoked_at: tokens.revokedAt,
      created_at: tokens.createdAt,
    })
    .from(tokens)
    .where(eq(tokens.userId, session.userId))
    .orderBy(desc(tokens.id))
    .limit(100)
    .all();
  return jsonResponse({ tokens: rows });
}

export async function handleRevokeToken(c: Context<AppEnv>, idStr: string): Promise<Response> {
  const env = c.env;
  const targetId = Number(idStr);
  if (!Number.isInteger(targetId) || targetId < 1) {
    throw new HttpError(400, "invalid_request", "Invalid token ID");
  }
  const ipHash = sha256TextHex(clientIp(c.req.raw)).slice(0, 16);
  const nowIso = new Date().toISOString();

  let actorUserId: number;
  if (c.req.raw.headers.has("authorization")) {
    const bearer = await authenticateBearer(c.req.raw, env);
    if (bearer.tokenId !== targetId) {
      throw new HttpError(403, "forbidden", "Bearer tokens can only revoke themselves");
    }
    actorUserId = bearer.userId;
  } else {
    const session = await requireOAuthSession(c.req.raw, env, true);
    actorUserId = session.userId;
  }

  const db = createDb(env.DB);
  const upd = await db
    .update(tokens)
    .set({ revokedAt: nowIso })
    .where(and(eq(tokens.id, targetId), eq(tokens.userId, actorUserId), isNull(tokens.revokedAt)))
    .run();
  if ((upd.meta.changes ?? 0) !== 1) {
    throw new HttpError(404, "not_found", "Active token not found for user");
  }
  await auditLogInsert(db, {
    actorUserId,
    tokenId: targetId,
    action: "token.revoke",
    ipHash,
  });

  return jsonResponse({ revoked: true, id: targetId });
}

export function createOAuthRoutes(): Hono<AppEnv> {
  const r = new Hono<AppEnv>();
  r.get("/start", handleGitHubStart);
  r.get("/callback", handleGitHubCallback);
  return r;
}

export function createApiAuthRoutes(): Hono<AppEnv> {
  const r = new Hono<AppEnv>();
  r.post("/exchange", handleAuthExchange);
  r.post("/device/start", handleDeviceStart);
  r.post("/device/poll", handleDevicePoll);
  r.post("/logout", handleLogout);
  return r;
}

export function createTokenRoutes(): Hono<AppEnv> {
  const r = new Hono<AppEnv>();
  r.post("/", handleCreateToken);
  r.get("/", handleListTokens);
  r.delete("/:id", (c) => handleRevokeToken(c, c.req.param("id")));
  return r;
}
