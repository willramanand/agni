import { utf8ToBytes } from "@noble/hashes/utils.js";
import { and, desc, eq } from "drizzle-orm";
import type { Context } from "hono";
import { authenticateSessionOrBearer } from "./auth.js";
import { base64UrlNoPad, randomBytes, sha256TextHex } from "./blake3.js";
import { authenticateForRead, isPackageOwner } from "./orgs.js";
import { auditLogInsert, enforceRateLimit } from "./rate_limit.js";
import type { RegistryDb } from "./schema.js";
import {
  createDb,
  oidcNonces,
  packages,
  tokens,
  trustedPublishers,
} from "./schema.js";
import type { AppEnv, Env } from "./types.js";
import { clientIp, HttpError, jsonResponse, parseJsonBodyBounded } from "./types.js";
import { validatePackageName } from "./validate.js";

const PRIVATE_NO_STORE = { "cache-control": "private, no-store" };
const DEFAULT_GITHUB_ISSUER = "https://token.actions.githubusercontent.com";
export const ALLOWED_OIDC_ISSUERS = new Set<string>([DEFAULT_GITHUB_ISSUER]);
const MAX_CLOCK_SKEW_SECS = 60;
const OIDC_TOKEN_TTL_SECS = 10 * 60;
const TOKEN_PREFIX = "agni_";

export interface JwkKey {
  kty: string;
  kid?: string;
  alg?: string;
  use?: string;
  n?: string;
  e?: string;
  crv?: string;
  x?: string;
  y?: string;
}

export interface JwksDocument {
  keys: JwkKey[];
}

export interface TrustedPublisherPolicy {
  id?: number;
  package_name: string;
  issuer: string;
  audience: string;
  repository_owner: string;
  repository_name: string;
  workflow_filename: string;
  ref_pattern: string;
  environment?: string | null;
  enabled?: boolean | number;
  created_by?: number;
}

export interface OidcClaims {
  iss: string;
  aud: string | string[];
  exp: number;
  nbf?: number;
  iat?: number;
  jti: string;
  repository_owner?: string;
  repository?: string;
  job_workflow_ref?: string;
  workflow_ref?: string;
  ref?: string;
  environment?: string;
  [key: string]: unknown;
}

export interface VerifyOidcOptions {
  nowSec?: number;
  skewSec?: number;
  packageName?: string;
  db?: RegistryDb;
  consumeNonce?: boolean;
}

export interface VerifiedOidcResult {
  valid: true;
  claims: OidcClaims;
  jtiHash: string;
  expiresAt: number;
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

function toArrayBufferBytes(bytes: Uint8Array): Uint8Array<ArrayBuffer> {
  const out = new Uint8Array(new ArrayBuffer(bytes.byteLength));
  out.set(bytes, 0);
  return out;
}

function matchRefPattern(ref: string, pattern: string): boolean {
  if (pattern.endsWith("*")) {
    return ref.startsWith(pattern.slice(0, -1));
  }
  return ref === pattern;
}

function extractWorkflowPath(workflowRef: string): string {
  const atIdx = workflowRef.indexOf("@");
  return atIdx === -1 ? workflowRef : workflowRef.slice(0, atIdx);
}

function selectJwk(jwks: JwksDocument, alg: "RS256" | "ES256", kid?: string): JwkKey | null {
  const expectedKty = alg === "RS256" ? "RSA" : "EC";
  const candidates = jwks.keys.filter((k) => {
    if (k.kty !== expectedKty) return false;
    if (k.use && k.use !== "sig") return false;
    if (k.alg && k.alg !== alg) return false;
    if (alg === "ES256" && k.crv && k.crv !== "P-256") return false;
    return true;
  });
  if (kid) {
    return candidates.find((k) => k.kid === kid) ?? null;
  }
  return candidates[0] ?? null;
}

async function importVerificationKey(jwk: JwkKey, alg: "RS256" | "ES256"): Promise<CryptoKey> {
  if (alg === "RS256") {
    return crypto.subtle.importKey(
      "jwk",
      jwk as JsonWebKey,
      { name: "RSASSA-PKCS1-v1_5", hash: "SHA-256" },
      false,
      ["verify"],
    );
  }
  return crypto.subtle.importKey(
    "jwk",
    jwk as JsonWebKey,
    { name: "ECDSA", namedCurve: "P-256" },
    false,
    ["verify"],
  );
}

export async function verifyOidcJwt(
  jwt: string,
  jwks: JwksDocument,
  policy: TrustedPublisherPolicy,
  options: VerifyOidcOptions = {},
): Promise<VerifiedOidcResult> {
  if (policy.enabled === false || policy.enabled === 0) {
    throw new HttpError(403, "oidc_policy_disabled", "Trusted publisher policy is disabled");
  }
  if (options.packageName && options.packageName !== policy.package_name) {
    throw new HttpError(
      403,
      "oidc_package_mismatch",
      `OIDC policy is not authorized for package '${options.packageName}'`,
    );
  }

  const parts = jwt.split(".");
  if (parts.length !== 3) {
    throw new HttpError(401, "invalid_oidc_jwt", "JWT must have 3 dot-separated segments");
  }
  const [headerB64, payloadB64, sigB64] = parts as [string, string, string];
  const headerBytes = fromBase64Url(headerB64);
  const payloadBytes = fromBase64Url(payloadB64);
  const sigBytes = fromBase64Url(sigB64);
  if (!headerBytes || !payloadBytes || !sigBytes) {
    throw new HttpError(401, "invalid_oidc_jwt", "Malformed base64url encoding in JWT");
  }

  let header: { alg?: unknown; kid?: unknown; typ?: unknown };
  let claims: OidcClaims;
  try {
    const rawHeader: unknown = JSON.parse(new TextDecoder("utf-8", { fatal: true }).decode(headerBytes));
    const rawClaims: unknown = JSON.parse(new TextDecoder("utf-8", { fatal: true }).decode(payloadBytes));
    if (
      typeof rawHeader !== "object" ||
      rawHeader === null ||
      Array.isArray(rawHeader) ||
      typeof rawClaims !== "object" ||
      rawClaims === null ||
      Array.isArray(rawClaims)
    ) {
      throw new HttpError(401, "invalid_oidc_jwt", "JWT header and payload must be JSON objects");
    }
    header = rawHeader as typeof header;
    claims = rawClaims as OidcClaims;
  } catch (err) {
    if (err instanceof HttpError) {
      throw err;
    }
    throw new HttpError(401, "invalid_oidc_jwt", "Malformed JSON in JWT header or payload");
  }

  if (header.alg !== "RS256" && header.alg !== "ES256") {
    throw new HttpError(401, "unsupported_jwt_alg", `Unsupported JWT algorithm '${String(header.alg)}'`);
  }
  const alg: "RS256" | "ES256" = header.alg;
  const kid = typeof header.kid === "string" ? header.kid : undefined;

  if (!jwks || !Array.isArray(jwks.keys) || jwks.keys.length === 0) {
    throw new HttpError(401, "invalid_jwks", "JWKS contains no signing keys");
  }
  const jwk = selectJwk(jwks, alg, kid);
  if (!jwk) {
    throw new HttpError(401, "jwk_not_found", "No matching JWK found for JWT");
  }

  let key: CryptoKey;
  try {
    key = await importVerificationKey(jwk, alg);
  } catch {
    throw new HttpError(401, "invalid_jwk", "Failed to import JWK verification key");
  }

  const signingInput = toArrayBufferBytes(utf8ToBytes(`${headerB64}.${payloadB64}`));
  const verifyAlgo: AlgorithmIdentifier | RsaPssParams | EcdsaParams =
    alg === "RS256" ? "RSASSA-PKCS1-v1_5" : { name: "ECDSA", hash: "SHA-256" };
  const sigOk = await crypto.subtle.verify(verifyAlgo, key, sigBytes, signingInput);
  if (!sigOk) {
    throw new HttpError(401, "invalid_oidc_signature", "OIDC JWT signature verification failed");
  }

  const nowSec = options.nowSec ?? Math.floor(Date.now() / 1000);
  const skew = Math.min(MAX_CLOCK_SKEW_SECS, Math.max(0, options.skewSec ?? MAX_CLOCK_SKEW_SECS));

  if (typeof claims.iss !== "string" || claims.iss !== policy.issuer) {
    throw new HttpError(401, "oidc_issuer_mismatch", "OIDC issuer does not match trusted publisher policy");
  }

  const audList =
    typeof claims.aud === "string"
      ? [claims.aud]
      : Array.isArray(claims.aud)
        ? claims.aud.filter((a): a is string => typeof a === "string")
        : [];
  if (!audList.includes(policy.audience)) {
    throw new HttpError(401, "oidc_audience_mismatch", "OIDC audience does not match policy");
  }

  if (typeof claims.exp !== "number" || !Number.isFinite(claims.exp)) {
    throw new HttpError(401, "oidc_missing_exp", "OIDC JWT missing numeric exp claim");
  }
  if (nowSec > claims.exp + skew) {
    throw new HttpError(401, "oidc_token_expired", "OIDC JWT has expired");
  }
  if (claims.nbf !== undefined) {
    if (typeof claims.nbf !== "number" || !Number.isFinite(claims.nbf)) {
      throw new HttpError(401, "oidc_invalid_nbf", "OIDC JWT has invalid nbf claim");
    }
    if (nowSec + skew < claims.nbf) {
      throw new HttpError(401, "oidc_token_not_yet_valid", "OIDC JWT is not yet valid");
    }
  }

  if (typeof claims.jti !== "string" || claims.jti.trim().length === 0) {
    throw new HttpError(401, "oidc_missing_jti", "OIDC JWT missing required jti claim");
  }

  const expectedOwner = policy.repository_owner.toLowerCase();
  const expectedRepo = `${policy.repository_owner}/${policy.repository_name}`.toLowerCase();
  if (
    typeof claims.repository_owner !== "string" ||
    claims.repository_owner.toLowerCase() !== expectedOwner
  ) {
    throw new HttpError(403, "oidc_repo_owner_mismatch", "OIDC repository_owner does not match policy");
  }
  if (typeof claims.repository !== "string" || claims.repository.toLowerCase() !== expectedRepo) {
    throw new HttpError(403, "oidc_repo_mismatch", "OIDC repository does not match policy");
  }

  const rawWorkflowRef =
    typeof claims.job_workflow_ref === "string" && claims.job_workflow_ref.length > 0
      ? claims.job_workflow_ref
      : typeof claims.workflow_ref === "string"
        ? claims.workflow_ref
        : "";
  const wfPath = extractWorkflowPath(rawWorkflowRef);
  const expectedPrefix = `${expectedRepo}/.github/workflows/`;
  const wfLower = wfPath.toLowerCase();
  const expectedFile = policy.workflow_filename;
  if (
    !wfLower.startsWith(expectedPrefix) ||
    wfPath.slice(expectedPrefix.length) !== expectedFile
  ) {
    throw new HttpError(403, "oidc_workflow_mismatch", "OIDC workflow_ref does not match policy");
  }

  if (typeof claims.ref !== "string" || !matchRefPattern(claims.ref, policy.ref_pattern)) {
    throw new HttpError(403, "oidc_ref_mismatch", "OIDC ref does not match policy ref_pattern");
  }

  if (policy.environment && policy.environment.trim().length > 0) {
    if (claims.environment !== policy.environment) {
      throw new HttpError(403, "oidc_environment_mismatch", "OIDC environment does not match policy");
    }
  }

  const jtiHash = sha256TextHex(claims.jti);
  if (options.db && options.consumeNonce !== false) {
    const insertRes = await options.db
      .insert(oidcNonces)
      .values({
        jtiHash,
        expiresAt: Math.ceil(claims.exp + skew),
        consumedAt: nowSec,
      })
      .onConflictDoNothing({ target: oidcNonces.jtiHash })
      .run();
    if ((insertRes.meta.changes ?? 0) !== 1) {
      throw new HttpError(401, "oidc_replay_detected", "OIDC JWT jti nonce has already been used");
    }
  }

  return {
    valid: true,
    claims,
    jtiHash,
    expiresAt: claims.exp,
  };
}

export async function fetchIssuerJwks(issuer: string): Promise<JwksDocument> {
  const normalizedIssuer = issuer.replace(/\/+$/, "");
  if (!ALLOWED_OIDC_ISSUERS.has(normalizedIssuer)) {
    throw new HttpError(403, "disallowed_oidc_issuer", `OIDC issuer '${normalizedIssuer}' is not allowlisted`);
  }
  const issuerOrigin = new URL(normalizedIssuer).origin;
  const discoveryUrl = `${normalizedIssuer}/.well-known/openid-configuration`;
  const discResp = await fetch(discoveryUrl, {
    headers: { accept: "application/json" },
    redirect: "error",
  });
  if (!discResp.ok) {
    throw new HttpError(502, "oidc_discovery_failed", "Failed to fetch OIDC discovery document");
  }
  const disc = (await discResp.json()) as { jwks_uri?: unknown };
  if (typeof disc.jwks_uri !== "string") {
    throw new HttpError(502, "oidc_discovery_failed", "OIDC discovery document missing https jwks_uri");
  }
  let jwksUrl: URL;
  try {
    jwksUrl = new URL(disc.jwks_uri);
  } catch {
    throw new HttpError(502, "oidc_discovery_failed", "OIDC discovery document has invalid jwks_uri");
  }
  if (jwksUrl.protocol !== "https:" || jwksUrl.origin !== issuerOrigin) {
    throw new HttpError(502, "oidc_discovery_failed", "OIDC jwks_uri origin must match issuer origin");
  }
  const jwksResp = await fetch(jwksUrl.toString(), {
    headers: { accept: "application/json" },
    redirect: "error",
  });
  if (!jwksResp.ok) {
    throw new HttpError(502, "oidc_jwks_failed", "Failed to fetch OIDC JWKS");
  }
  return (await jwksResp.json()) as JwksDocument;
}

export async function exchangeOidcTokenWithJwks(
  env: Env,
  rawPackageName: string,
  jwt: string,
  jwksOrResolver: JwksDocument | ((issuer: string) => Promise<JwksDocument>),
  ipHash: string,
  nowSec?: number,
): Promise<{
  token: string;
  token_prefix: string;
  scopes: string[];
  package_name: string;
  expires_at: string;
}> {
  const { name } = validatePackageName(rawPackageName);
  const db = createDb(env.DB);
  const policies = await db
    .select()
    .from(trustedPublishers)
    .where(and(eq(trustedPublishers.packageName, name), eq(trustedPublishers.enabled, 1)))
    .all();

  if (policies.length === 0) {
    throw new HttpError(
      403,
      "oidc_no_policy",
      `No enabled trusted publisher policy exists for package '${name}'`,
    );
  }

  const jwksCache = new Map<string, JwksDocument>();
  const resolveJwks = async (issuer: string): Promise<JwksDocument> => {
    if (typeof jwksOrResolver !== "function") {
      return jwksOrResolver;
    }
    const key = issuer.replace(/\/+$/, "");
    const cached = jwksCache.get(key);
    if (cached) {
      return cached;
    }
    const fetched = await jwksOrResolver(key);
    jwksCache.set(key, fetched);
    return fetched;
  };

  let matchedPolicy: (typeof policies)[number] | null = null;
  let lastError: HttpError | null = null;
  for (const row of policies) {
    const stillOwner = await isPackageOwner(db, name, row.createdBy);
    if (!stillOwner) {
      lastError = new HttpError(
        403,
        "oidc_owner_revoked",
        "Trusted publisher creator is no longer a package owner",
      );
      continue;
    }
    let jwks: JwksDocument;
    try {
      jwks = await resolveJwks(row.issuer);
    } catch (err) {
      if (err instanceof HttpError) {
        lastError = err;
        continue;
      }
      throw err;
    }
    try {
      await verifyOidcJwt(
        jwt,
        jwks,
        {
          id: row.id,
          package_name: row.packageName,
          issuer: row.issuer,
          audience: row.audience,
          repository_owner: row.repositoryOwner,
          repository_name: row.repositoryName,
          workflow_filename: row.workflowFilename,
          ref_pattern: row.refPattern,
          environment: row.environment,
          enabled: row.enabled,
          created_by: row.createdBy,
        },
        {
          packageName: name,
          db,
          consumeNonce: true,
          ...(nowSec !== undefined ? { nowSec } : {}),
        },
      );
      matchedPolicy = row;
      break;
    } catch (err) {
      if (err instanceof HttpError) {
        lastError = err;
        // Never fall through to another policy if a verified token was replayed!
        if (err.code === "oidc_replay_detected") {
          throw err;
        }
        continue;
      }
      throw err;
    }
  }

  if (!matchedPolicy) {
    throw lastError ?? new HttpError(403, "oidc_verification_failed", "OIDC token rejected by policies");
  }

  const packageScope = `publish:${name}`;
  const rawToken = TOKEN_PREFIX + base64UrlNoPad(randomBytes(32));
  const prefix = rawToken.slice(0, 12);
  const tokenHash = sha256TextHex(rawToken);
  const nowMs = nowSec !== undefined ? nowSec * 1000 : Date.now();
  const createdAt = new Date(nowMs).toISOString();
  const expiresAt = new Date(nowMs + OIDC_TOKEN_TTL_SECS * 1000).toISOString();

  const inserted = await db
    .insert(tokens)
    .values({
      userId: matchedPolicy.createdBy,
      name: `oidc:${name}`,
      tokenPrefix: prefix,
      tokenHash,
      scopes: packageScope,
      expiresAt,
      createdAt,
    })
    .returning({ id: tokens.id })
    .get();

  if (!inserted) {
    throw new HttpError(500, "db_error", "Failed to mint short-lived OIDC publish token");
  }

  await auditLogInsert(db, {
    actorUserId: matchedPolicy.createdBy,
    tokenId: inserted.id,
    action: "oidc.token_exchange",
    packageName: name,
    detail: { policy_id: matchedPolicy.id, scope: packageScope, expires_at: expiresAt },
    ipHash,
  });

  return {
    token: rawToken,
    token_prefix: prefix,
    scopes: [packageScope],
    package_name: name,
    expires_at: expiresAt,
  };
}

export async function handleListTrustedPublishers(
  c: Context<AppEnv>,
  rawName: string,
): Promise<Response> {
  const auth = await authenticateForRead(c.req.raw, c.env, "owner");
  const { name } = validatePackageName(rawName);
  const db = createDb(c.env.DB);
  const pkg = await db
    .select({ name: packages.name })
    .from(packages)
    .where(eq(packages.name, name))
    .get();
  if (!pkg) {
    throw new HttpError(404, "not_found", `Package '${name}' not found`);
  }
  if (!(await isPackageOwner(db, name, auth.userId))) {
    throw new HttpError(403, "forbidden", `User '${auth.githubLogin}' is not an owner of '${name}'`);
  }

  const rows = await db
    .select({
      id: trustedPublishers.id,
      package_name: trustedPublishers.packageName,
      issuer: trustedPublishers.issuer,
      audience: trustedPublishers.audience,
      repository_owner: trustedPublishers.repositoryOwner,
      repository_name: trustedPublishers.repositoryName,
      workflow_filename: trustedPublishers.workflowFilename,
      ref_pattern: trustedPublishers.refPattern,
      environment: trustedPublishers.environment,
      enabled: trustedPublishers.enabled,
      created_at: trustedPublishers.createdAt,
    })
    .from(trustedPublishers)
    .where(eq(trustedPublishers.packageName, name))
    .orderBy(desc(trustedPublishers.id))
    .all();

  return jsonResponse(
    {
      package_name: name,
      trusted_publishers: rows.map((r) => ({ ...r, enabled: r.enabled === 1 })),
    },
    200,
    PRIVATE_NO_STORE,
  );
}

export async function handleCreateTrustedPublisher(
  c: Context<AppEnv>,
  rawName: string,
): Promise<Response> {
  const auth = await authenticateSessionOrBearer(c.req.raw, c.env, "owner");
  const { name } = validatePackageName(rawName);
  const ipHash = sha256TextHex(clientIp(c.req.raw)).slice(0, 16);
  const db = createDb(c.env.DB);
  await enforceRateLimit(db, `oidc:cfg:${auth.userId}`, 3600, 60);

  const pkg = await db
    .select({ name: packages.name })
    .from(packages)
    .where(eq(packages.name, name))
    .get();
  if (!pkg) {
    throw new HttpError(404, "not_found", `Package '${name}' not found`);
  }
  if (!(await isPackageOwner(db, name, auth.userId))) {
    throw new HttpError(403, "forbidden", `User '${auth.githubLogin}' is not an owner of '${name}'`);
  }

  const body = await parseJsonBodyBounded<{
    issuer?: unknown;
    audience?: unknown;
    repository_owner?: unknown;
    repository_name?: unknown;
    workflow_filename?: unknown;
    ref_pattern?: unknown;
    environment?: unknown;
    enabled?: unknown;
  }>(c.req.raw);

  const rawIssuer =
    typeof body.issuer === "string" && body.issuer.trim().length > 0
      ? body.issuer.trim().replace(/\/+$/, "")
      : DEFAULT_GITHUB_ISSUER;
  if (!ALLOWED_OIDC_ISSUERS.has(rawIssuer)) {
    throw new HttpError(
      400,
      "invalid_issuer",
      `OIDC issuer '${rawIssuer}' is not in the trusted issuer allowlist`,
    );
  }
  const issuer = rawIssuer;

  const requireField = (val: unknown, field: string, maxLen = 128): string => {
    if (typeof val !== "string" || val.trim().length === 0 || val.trim().length > maxLen) {
      throw new HttpError(400, "invalid_request", `Expected non-empty ${field} string`);
    }
    return val.trim();
  };

  const audience = requireField(body.audience, "audience", 256);
  const repositoryOwner = requireField(body.repository_owner, "repository_owner", 64);
  const repositoryName = requireField(body.repository_name, "repository_name", 128);
  const workflowFilename = requireField(body.workflow_filename, "workflow_filename", 128);
  if (workflowFilename.includes("/") || workflowFilename.includes("..") || workflowFilename.includes("\\")) {
    throw new HttpError(400, "invalid_request", "workflow_filename must be a bare filename");
  }
  const refPattern = requireField(body.ref_pattern, "ref_pattern", 128);
  const environment =
    typeof body.environment === "string" && body.environment.trim().length > 0
      ? body.environment.trim().slice(0, 128)
      : null;
  const enabled = body.enabled === false ? 0 : 1;
  const nowIso = new Date().toISOString();

  const inserted = await db
    .insert(trustedPublishers)
    .values({
      packageName: name,
      issuer,
      audience,
      repositoryOwner,
      repositoryName,
      workflowFilename,
      refPattern,
      environment,
      enabled,
      createdBy: auth.userId,
      createdAt: nowIso,
    })
    .returning()
    .get();

  if (!inserted) {
    throw new HttpError(500, "db_error", "Failed to save trusted publisher policy");
  }

  await auditLogInsert(db, {
    actorUserId: auth.userId,
    tokenId: auth.tokenId,
    action: "trusted_publisher.create",
    packageName: name,
    detail: {
      repository_owner: repositoryOwner,
      repository_name: repositoryName,
      workflow_filename: workflowFilename,
      ref_pattern: refPattern,
      environment,
    },
    ipHash,
  });

  return jsonResponse(
    {
      trusted_publisher: {
        id: inserted.id,
        package_name: inserted.packageName,
        issuer: inserted.issuer,
        audience: inserted.audience,
        repository_owner: inserted.repositoryOwner,
        repository_name: inserted.repositoryName,
        workflow_filename: inserted.workflowFilename,
        ref_pattern: inserted.refPattern,
        environment: inserted.environment,
        enabled: inserted.enabled === 1,
        created_at: inserted.createdAt,
      },
    },
    201,
    PRIVATE_NO_STORE,
  );
}

export async function handleDeleteTrustedPublisher(
  c: Context<AppEnv>,
  rawName: string,
  rawId: string,
): Promise<Response> {
  const auth = await authenticateSessionOrBearer(c.req.raw, c.env, "owner");
  const { name } = validatePackageName(rawName);
  const id = Number(rawId);
  if (!Number.isInteger(id) || id < 1) {
    throw new HttpError(400, "invalid_request", "Invalid trusted publisher ID");
  }
  const ipHash = sha256TextHex(clientIp(c.req.raw)).slice(0, 16);
  const db = createDb(c.env.DB);
  await enforceRateLimit(db, `oidc:policy:${auth.userId}`, 600, 30, c.env.RL_AUTH);

  const pkg = await db
    .select({ name: packages.name })
    .from(packages)
    .where(eq(packages.name, name))
    .get();
  if (!pkg) {
    throw new HttpError(404, "not_found", `Package '${name}' not found`);
  }
  if (!(await isPackageOwner(db, name, auth.userId))) {
    throw new HttpError(403, "forbidden", `User '${auth.githubLogin}' is not an owner of '${name}'`);
  }

  const del = await db
    .delete(trustedPublishers)
    .where(and(eq(trustedPublishers.id, id), eq(trustedPublishers.packageName, name)))
    .run();
  if ((del.meta.changes ?? 0) !== 1) {
    throw new HttpError(404, "not_found", `Trusted publisher policy ${id} not found`);
  }

  await auditLogInsert(db, {
    actorUserId: auth.userId,
    tokenId: auth.tokenId,
    action: "trusted_publisher.delete",
    packageName: name,
    detail: { policy_id: id },
    ipHash,
  });

  return jsonResponse({ deleted: true, id, package_name: name }, 200, PRIVATE_NO_STORE);
}

export async function handleOidcExchange(c: Context<AppEnv>): Promise<Response> {
  if (c.env.TRUSTED_PUBLISHING_ENABLED !== "true") {
    return jsonResponse(
      { error: "trusted_publishing_disabled", message: "OIDC trusted publishing is disabled" },
      503,
      PRIVATE_NO_STORE,
    );
  }
  const db = createDb(c.env.DB);
  const ipHash = sha256TextHex(clientIp(c.req.raw)).slice(0, 16);
  await enforceRateLimit(db, `oidc:exchange:${ipHash}`, 600, 30, c.env.RL_AUTH);

  const body = await parseJsonBodyBounded<{ package_name?: unknown; jwt?: unknown }>(c.req.raw);
  if (typeof body.package_name !== "string" || typeof body.jwt !== "string") {
    throw new HttpError(400, "invalid_request", "Expected package_name and jwt strings");
  }
  const { name } = validatePackageName(body.package_name);
  const minted = await exchangeOidcTokenWithJwks(c.env, name, body.jwt, fetchIssuerJwks, ipHash);
  return jsonResponse(minted, 200, PRIVATE_NO_STORE);
}
