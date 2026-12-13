import { authenticateBearer } from "./auth.js";
import {
  constantTimeEqualStr,
  sha256Hex,
  sha256TextHex,
  treeChecksumHex,
} from "./blake3.js";
import { archiveKey, sparseIndexKey, writeSparseIndexCas } from "./index_gen.js";
import { auditLogStatement, enforceRateLimit } from "./rate_limit.js";
import { compareSemVer, parseSemVer } from "./semver.js";
import { gunzipBounded, MAX_COMPRESSED_BYTES, parseAndValidateTar } from "./tar.js";
import type { Env } from "./types.js";
import { clientIp, HttpError, jsonResponse, parseJsonBodyBounded, readBodyBounded } from "./types.js";
import { validateManifest, validatePackageName, validateVersionString } from "./validate.js";

async function isPackageOwner(db: D1Database, pkgName: string, userId: number): Promise<boolean> {
  const row = await db
    .prepare("SELECT 1 AS ok FROM owners WHERE package_name = ?1 AND user_id = ?2")
    .bind(pkgName, userId)
    .first<{ ok: number }>();
  return row !== null;
}

export async function handlePublish(
  request: Request,
  env: Env,
  rawName: string,
  rawVersion: string,
): Promise<Response> {
  const auth = await authenticateBearer(request, env, "publish");
  const { name, canonicalName } = validatePackageName(rawName);
  const version = validateVersionString(rawVersion);
  const ipHash = sha256TextHex(clientIp(request)).slice(0, 16);

  await enforceRateLimit(env.DB, `pub:u:${auth.userId}`, 3600, 10);

  const compressed = await readBodyBounded(request, MAX_COMPRESSED_BYTES);
  const archiveSha256 = sha256Hex(compressed);
  const expectedShaHdr = request.headers.get("x-archive-sha256");
  if (expectedShaHdr !== null && !constantTimeEqualStr(expectedShaHdr.toLowerCase(), archiveSha256)) {
    throw new HttpError(400, "checksum_mismatch", "X-Archive-Sha256 header does not match uploaded bytes");
  }

  const tarBytes = await gunzipBounded(compressed);
  const files = parseAndValidateTar(tarBytes);
  const manifestEntry = files.find((f) => f.path === "clynx.toml");
  if (!manifestEntry) {
    throw new HttpError(400, "invalid_manifest", "Published tarball must contain root clynx.toml");
  }

  let manifestText: string;
  try {
    manifestText = new TextDecoder("utf-8", { fatal: true }).decode(manifestEntry.bytes);
  } catch {
    throw new HttpError(400, "invalid_manifest", "clynx.toml must be valid UTF-8");
  }
  const manifest = validateManifest(manifestText, name, version);
  const treeBlake3 = treeChecksumHex(files);

  // Check existing package / canonical_name squatting / owner permissions / version immutability.
  const existingByCanonical = await env.DB.prepare(
    "SELECT name FROM packages WHERE canonical_name = ?1 OR name = ?2",
  )
    .bind(canonicalName, name)
    .first<{ name: string }>();

  const isNewPackage = existingByCanonical === null;
  if (existingByCanonical && existingByCanonical.name !== name) {
    throw new HttpError(
      409,
      "canonical_name_conflict",
      `Package name '${name}' conflicts with existing canonical package '${existingByCanonical.name}'`,
    );
  }

  if (isNewPackage) {
    await enforceRateLimit(env.DB, `newpkg:u:${auth.userId}`, 86400, 3);
  } else {
    if (!(await isPackageOwner(env.DB, name, auth.userId))) {
      throw new HttpError(403, "forbidden", `User '${auth.githubLogin}' is not an owner of '${name}'`);
    }
    const existingVer = await env.DB.prepare(
      "SELECT 1 AS ok FROM versions WHERE package_name = ?1 AND version = ?2",
    )
      .bind(name, version)
      .first<{ ok: number }>();
    if (existingVer !== null) {
      throw new HttpError(409, "version_exists", `Version '${name}@${version}' is immutable and already exists`);
    }
  }

  // Put immutable content-addressed archive into R2 before committing D1 rows.
  // Content-addressed key is idempotent on identical SHA-256 retries!
  const r2ArchiveKey = archiveKey(name, version, archiveSha256);
  const existedArchive = await env.STATIC_BUCKET.head(r2ArchiveKey);
  if (existedArchive === null) {
    await env.STATIC_BUCKET.put(r2ArchiveKey, compressed, {
      httpMetadata: {
        contentType: "application/gzip",
        cacheControl: "public, max-age=31536000, immutable",
      },
    });
  }

  const nowIso = new Date().toISOString();
  const stmts: D1PreparedStatement[] = [];
  if (isNewPackage) {
    stmts.push(
      env.DB.prepare(
        `INSERT INTO packages (name, canonical_name, description, repository, license, homepage, created_by, created_at, updated_at)
         VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?8)`,
      ).bind(
        name,
        canonicalName,
        manifest.description,
        manifest.repository,
        manifest.license,
        manifest.homepage,
        auth.userId,
        nowIso,
      ),
    );
    stmts.push(
      env.DB.prepare(
        `INSERT INTO owners (package_name, user_id, role, added_by, added_at)
         VALUES (?1, ?2, 'owner', ?2, ?3)`,
      ).bind(name, auth.userId, nowIso),
    );
  } else {
    stmts.push(
      env.DB.prepare(
        `UPDATE packages SET description = ?1, repository = ?2, license = ?3, homepage = ?4, updated_at = ?5
         WHERE name = ?6`,
      ).bind(
        manifest.description,
        manifest.repository,
        manifest.license,
        manifest.homepage,
        nowIso,
        name,
      ),
    );
  }

  stmts.push(
    env.DB.prepare(
      `INSERT INTO versions (
         package_name, version, archive_sha256, tree_blake3, size_bytes,
         yanked, yanked_reason, manifest_json, deps_json, features_json,
         published_by, published_at
       ) VALUES (?1, ?2, ?3, ?4, ?5, 0, '', ?6, ?7, ?8, ?9, ?10)`,
    ).bind(
      name,
      version,
      archiveSha256,
      treeBlake3,
      compressed.byteLength,
      manifest.manifestJson,
      JSON.stringify(manifest.deps),
      JSON.stringify(manifest.features),
      auth.userId,
      nowIso,
    ),
  );

  stmts.push(
    auditLogStatement(env.DB, {
      actorUserId: auth.userId,
      tokenId: auth.tokenId,
      action: "pkg.publish",
      packageName: name,
      version,
      detail: { archive_sha256: archiveSha256, tree_blake3: treeBlake3, size_bytes: compressed.byteLength },
      ipHash,
    }),
  );

  try {
    await env.DB.batch(stmts);
  } catch (err) {
    if (existedArchive === null) {
      const committed = await env.DB.prepare(
        "SELECT 1 AS ok FROM versions WHERE package_name = ?1 AND version = ?2 AND archive_sha256 = ?3",
      )
        .bind(name, version, archiveSha256)
        .first<{ ok: number }>();
      if (committed === null) {
        await env.STATIC_BUCKET.delete(r2ArchiveKey).catch(() => {});
      }
    }
    const msg = err instanceof Error ? err.message : String(err);
    if (msg.includes("UNIQUE constraint failed") || msg.includes("PRIMARY KEY constraint failed")) {
      throw new HttpError(409, "conflict", `Package or version '${name}@${version}' already exists`);
    }
    throw err;
  }

  await writeSparseIndexCas(env, name);
  const staticBase = env.STATIC_BASE_URL.replace(/\/+$/, "");
  return jsonResponse(
    {
      name,
      version,
      archive_sha256: archiveSha256,
      tree_blake3: treeBlake3,
      size_bytes: compressed.byteLength,
      index_key: sparseIndexKey(name),
      download_url: `${staticBase}/${r2ArchiveKey}`,
    },
    201,
  );
}

export async function handleYank(
  request: Request,
  env: Env,
  rawName: string,
  rawVersion: string,
  yanked: boolean,
): Promise<Response> {
  const auth = await authenticateBearer(request, env, "yank");
  const { name } = validatePackageName(rawName);
  const version = validateVersionString(rawVersion);
  const ipHash = sha256TextHex(clientIp(request)).slice(0, 16);

  await enforceRateLimit(env.DB, `yank:u:${auth.userId}`, 3600, 60);

  if (!(await isPackageOwner(env.DB, name, auth.userId))) {
    throw new HttpError(403, "forbidden", `User '${auth.githubLogin}' is not an owner of '${name}'`);
  }

  let reason = "";
  if (yanked) {
    const body = await parseJsonBodyBounded<{ reason?: unknown }>(request).catch(() => ({ reason: "" }));
    if (typeof body.reason === "string") {
      reason = body.reason.slice(0, 256);
    }
  }

  const nowIso = new Date().toISOString();
  const upd = await env.DB.prepare(
    `UPDATE versions
     SET yanked = ?1, yanked_reason = ?2, yanked_at = ?3
     WHERE package_name = ?4 AND version = ?5`,
  )
    .bind(yanked ? 1 : 0, yanked ? reason : "", yanked ? nowIso : null, name, version)
    .run();

  if ((upd.meta.changes ?? 0) !== 1) {
    throw new HttpError(404, "not_found", `Version '${name}@${version}' not found`);
  }

  await auditLogStatement(env.DB, {
    actorUserId: auth.userId,
    tokenId: auth.tokenId,
    action: yanked ? "pkg.yank" : "pkg.unyank",
    packageName: name,
    version,
    detail: { reason },
    ipHash,
  }).run();

  await writeSparseIndexCas(env, name);
  return jsonResponse({ name, version, yanked, reason });
}

export async function handleListOwners(env: Env, rawName: string): Promise<Response> {
  const { name } = validatePackageName(rawName);
  const pkg = await env.DB.prepare("SELECT 1 AS ok FROM packages WHERE name = ?1")
    .bind(name)
    .first<{ ok: number }>();
  if (!pkg) {
    throw new HttpError(404, "not_found", `Package '${name}' not found`);
  }
  const res = await env.DB.prepare(
    `SELECT u.github_login, o.role, o.added_at
     FROM owners o
     JOIN users u ON u.id = o.user_id
     WHERE o.package_name = ?1
     ORDER BY u.github_login ASC`,
  )
    .bind(name)
    .all<{ github_login: string; role: string; added_at: string }>();
  return jsonResponse({ name, owners: res.results });
}

export async function handleAddOwner(request: Request, env: Env, rawName: string): Promise<Response> {
  const auth = await authenticateBearer(request, env, "owner");
  const { name } = validatePackageName(rawName);
  const ipHash = sha256TextHex(clientIp(request)).slice(0, 16);
  await enforceRateLimit(env.DB, `owner:u:${auth.userId}`, 3600, 60);

  if (!(await isPackageOwner(env.DB, name, auth.userId))) {
    throw new HttpError(403, "forbidden", `User '${auth.githubLogin}' is not an owner of '${name}'`);
  }
  const body = await parseJsonBodyBounded<{ github_login?: unknown }>(request);
  if (typeof body.github_login !== "string" || body.github_login.trim().length === 0) {
    throw new HttpError(400, "invalid_request", "Expected github_login string");
  }
  const targetUser = await env.DB.prepare(
    "SELECT id, github_login FROM users WHERE lower(github_login) = lower(?1)",
  )
    .bind(body.github_login.trim())
    .first<{ id: number; github_login: string }>();
  if (!targetUser) {
    throw new HttpError(404, "user_not_found", `GitHub user '${body.github_login}' has not logged in yet`);
  }

  const nowIso = new Date().toISOString();
  await env.DB.batch([
    env.DB.prepare(
      `INSERT INTO owners (package_name, user_id, role, added_by, added_at)
       VALUES (?1, ?2, 'owner', ?3, ?4)
       ON CONFLICT(package_name, user_id) DO NOTHING`,
    ).bind(name, targetUser.id, auth.userId, nowIso),
    auditLogStatement(env.DB, {
      actorUserId: auth.userId,
      tokenId: auth.tokenId,
      action: "owner.add",
      packageName: name,
      detail: { target_login: targetUser.github_login },
      ipHash,
    }),
  ]);

  return jsonResponse({ name, added: targetUser.github_login }, 201);
}

export async function handleRemoveOwner(
  request: Request,
  env: Env,
  rawName: string,
  targetLogin: string,
): Promise<Response> {
  const auth = await authenticateBearer(request, env, "owner");
  const { name } = validatePackageName(rawName);
  const ipHash = sha256TextHex(clientIp(request)).slice(0, 16);
  await enforceRateLimit(env.DB, `owner:u:${auth.userId}`, 3600, 60);

  if (!(await isPackageOwner(env.DB, name, auth.userId))) {
    throw new HttpError(403, "forbidden", `User '${auth.githubLogin}' is not an owner of '${name}'`);
  }
  const targetUser = await env.DB.prepare(
    "SELECT id, github_login FROM users WHERE lower(github_login) = lower(?1)",
  )
    .bind(targetLogin.trim())
    .first<{ id: number; github_login: string }>();
  if (!targetUser) {
    throw new HttpError(404, "not_found", `Owner '${targetLogin}' not found`);
  }

  const del = await env.DB.prepare(
    `DELETE FROM owners
     WHERE package_name = ?1
       AND user_id = ?2
       AND (SELECT COUNT(*) FROM owners WHERE package_name = ?1) > 1`,
  )
    .bind(name, targetUser.id)
    .run();
  if ((del.meta.changes ?? 0) !== 1) {
    if (await isPackageOwner(env.DB, name, targetUser.id)) {
      throw new HttpError(400, "last_owner", "Cannot remove the last remaining owner of a package");
    }
    throw new HttpError(404, "not_found", `User '${targetLogin}' is not an owner of '${name}'`);
  }
  await auditLogStatement(env.DB, {
    actorUserId: auth.userId,
    tokenId: auth.tokenId,
    action: "owner.remove",
    packageName: name,
    detail: { target_login: targetUser.github_login },
    ipHash,
  }).run();

  return jsonResponse({ name, removed: targetUser.github_login });
}

export interface PackageSummary {
  name: string;
  description: string;
  license: string;
  repository: string;
  homepage: string;
  updated_at: string;
}

export interface PackageDetail {
  package: {
    name: string;
    canonical_name: string;
    description: string;
    repository: string;
    license: string;
    homepage: string;
    created_at: string;
    updated_at: string;
  };
  owners: string[];
  versions: Array<{
    version: string;
    archive_sha256: string;
    tree_blake3: string;
    size_bytes: number;
    yanked: boolean;
    yanked_reason: string;
    published_at: string;
  }>;
}

export async function queryPackages(
  env: Env,
  rawQuery: string,
  limit: number,
  offset: number,
  recentFirst = false,
): Promise<PackageSummary[]> {
  const q = rawQuery.trim().slice(0, 64);
  const pattern = `%${q.replace(/[\\%_]/g, "\\$&")}%`;
  const orderBy = recentFirst ? "updated_at DESC, name ASC" : "name ASC";
  const res = await env.DB.prepare(
    `SELECT name, description, license, repository, homepage, updated_at
     FROM packages
     WHERE name LIKE ?1 ESCAPE '\\' OR description LIKE ?1 ESCAPE '\\'
     ORDER BY ${orderBy}
     LIMIT ?2 OFFSET ?3`,
  )
    .bind(pattern, limit, offset)
    .all<PackageSummary>();
  return res.results;
}

export async function handleSearchPackages(request: Request, env: Env): Promise<Response> {
  const url = new URL(request.url);
  const q = url.searchParams.get("q") ?? "";
  const limitRaw = Number(url.searchParams.get("limit") ?? "20");
  const offsetRaw = Number(url.searchParams.get("offset") ?? "0");
  const limit = Number.isInteger(limitRaw) && limitRaw >= 1 && limitRaw <= 100 ? limitRaw : 20;
  const offset = Number.isInteger(offsetRaw) && offsetRaw >= 0 ? offsetRaw : 0;

  const packages = await queryPackages(env, q, limit, offset);
  return jsonResponse({ packages, limit, offset });
}

export async function queryPackageDetail(env: Env, rawName: string): Promise<PackageDetail | null> {
  const { name } = validatePackageName(rawName);
  const pkg = await env.DB.prepare(
    `SELECT name, canonical_name, description, repository, license, homepage, created_at, updated_at
     FROM packages WHERE name = ?1`,
  )
    .bind(name)
    .first<PackageDetail["package"]>();
  if (!pkg) {
    return null;
  }

  const verRes = await env.DB.prepare(
    `SELECT version, archive_sha256, tree_blake3, size_bytes, yanked, yanked_reason, published_at
     FROM versions WHERE package_name = ?1`,
  )
    .bind(name)
    .all<{
      version: string;
      archive_sha256: string;
      tree_blake3: string;
      size_bytes: number;
      yanked: number;
      yanked_reason: string;
      published_at: string;
    }>();

  const sortedVersions = [...verRes.results]
    .sort((a, b) => {
      const sa = parseSemVer(a.version);
      const sb = parseSemVer(b.version);
      if (sa && sb) return compareSemVer(sb, sa);
      return b.version < a.version ? -1 : b.version > a.version ? 1 : 0;
    })
    .map((v) => ({
      version: v.version,
      archive_sha256: v.archive_sha256,
      tree_blake3: v.tree_blake3,
      size_bytes: v.size_bytes,
      yanked: v.yanked === 1,
      yanked_reason: v.yanked_reason,
      published_at: v.published_at,
    }));

  const ownerRes = await env.DB.prepare(
    `SELECT u.github_login FROM owners o JOIN users u ON u.id = o.user_id WHERE o.package_name = ?1 ORDER BY u.github_login`,
  )
    .bind(name)
    .all<{ github_login: string }>();

  return {
    package: pkg,
    owners: ownerRes.results.map((r) => r.github_login),
    versions: sortedVersions,
  };
}

export async function handlePackageInfo(env: Env, rawName: string): Promise<Response> {
  const detail = await queryPackageDetail(env, rawName);
  if (!detail) {
    throw new HttpError(404, "not_found", `Package '${rawName}' not found`);
  }
  return jsonResponse(detail);
}
