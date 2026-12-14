import { and, asc, count, desc, eq, inArray, ne, or, sql } from "drizzle-orm";
import type { BatchItem } from "drizzle-orm/batch";
import type { Context } from "hono";
import { Hono } from "hono";
import {
  authenticateBearer,
  authenticateSessionOrBearer,
  requireOAuthSession,
} from "./auth.js";
import {
  constantTimeEqualStr,
  sha256Hex,
  sha256TextHex,
  treeChecksumHex,
} from "./blake3.js";
import { archiveKey, sparseIndexKey, writeSparseIndexCas } from "./index_gen.js";
import { auditLogInsert, enforceRateLimit } from "./rate_limit.js";
import type { RegistryDb } from "./schema.js";
import { createDb, owners, packages, users, versions } from "./schema.js";
import { compareSemVer, parseSemVer } from "./semver.js";
import { gunzipBounded, MAX_COMPRESSED_BYTES, parseAndValidateTar } from "./tar.js";
import type { AppEnv, Env } from "./types.js";
import { clientIp, HttpError, jsonResponse, parseJsonBodyBounded, readBodyBounded } from "./types.js";
import { validateManifest, validatePackageName, validateVersionString } from "./validate.js";

async function isPackageOwner(db: RegistryDb, pkgName: string, userId: number): Promise<boolean> {
  const row = await db
    .select({ userId: owners.userId })
    .from(owners)
    .where(and(eq(owners.packageName, pkgName), eq(owners.userId, userId)))
    .get();
  return row !== undefined;
}

export async function handlePublish(
  c: Context<AppEnv>,
  rawName: string,
  rawVersion: string,
): Promise<Response> {
  const env = c.env;
  const auth = await authenticateBearer(c.req.raw, env, "publish");
  const { name, canonicalName } = validatePackageName(rawName);
  const version = validateVersionString(rawVersion);
  const ipHash = sha256TextHex(clientIp(c.req.raw)).slice(0, 16);
  const db = createDb(env.DB);

  const isOfficialAccount = auth.githubId === 0;
  await enforceRateLimit(db, `pub:u:${auth.userId}`, 3600, isOfficialAccount ? 200 : 10);

  const compressed = await readBodyBounded(c.req.raw, MAX_COMPRESSED_BYTES);
  const archiveSha256 = sha256Hex(compressed);
  const expectedShaHdr = c.req.header("x-archive-sha256") ?? null;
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

  // Extract optional root README.md (case-insensitive, bounded to 256 KiB valid UTF-8).
  const MAX_README_BYTES = 256 * 1024;
  let readmeMd = "";
  const readmeEntry = files.find((f) => f.path.toLowerCase() === "readme.md");
  if (readmeEntry && readmeEntry.bytes.byteLength <= MAX_README_BYTES) {
    try {
      readmeMd = new TextDecoder("utf-8", { fatal: true }).decode(readmeEntry.bytes);
    } catch {
      readmeMd = "";
    }
  }

  // Check existing package / canonical_name squatting / owner permissions / version immutability.
  const existingByCanonical = await db
    .select({ name: packages.name })
    .from(packages)
    .where(or(eq(packages.canonicalName, canonicalName), eq(packages.name, name)))
    .get();

  const isNewPackage = existingByCanonical === undefined;
  if (existingByCanonical && existingByCanonical.name !== name) {
    throw new HttpError(
      409,
      "canonical_name_conflict",
      `Package name '${name}' conflicts with existing canonical package '${existingByCanonical.name}'`,
    );
  }

  if (isNewPackage) {
    await enforceRateLimit(db, `newpkg:u:${auth.userId}`, 86400, isOfficialAccount ? 200 : 3);
  } else {
    if (!(await isPackageOwner(db, name, auth.userId))) {
      throw new HttpError(403, "forbidden", `User '${auth.githubLogin}' is not an owner of '${name}'`);
    }
    const existingVer = await db
      .select({ version: versions.version })
      .from(versions)
      .where(and(eq(versions.packageName, name), eq(versions.version, version)))
      .get();
    if (existingVer !== undefined) {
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
  const pkgStmt: BatchItem<"sqlite"> = isNewPackage
    ? db.insert(packages).values({
        name,
        canonicalName,
        description: manifest.description,
        repository: manifest.repository,
        license: manifest.license,
        homepage: manifest.homepage,
        readmeMd,
        createdBy: auth.userId,
        createdAt: nowIso,
        updatedAt: nowIso,
      })
    : db
        .update(packages)
        .set({
          description: manifest.description,
          repository: manifest.repository,
          license: manifest.license,
          homepage: manifest.homepage,
          readmeMd,
          updatedAt: nowIso,
        })
        .where(eq(packages.name, name));

  const batchItems: [BatchItem<"sqlite">, ...BatchItem<"sqlite">[]] = [pkgStmt];
  if (isNewPackage) {
    batchItems.push(
      db.insert(owners).values({
        packageName: name,
        userId: auth.userId,
        role: "owner",
        addedBy: auth.userId,
        addedAt: nowIso,
      }),
    );
  }
  batchItems.push(
    db.insert(versions).values({
      packageName: name,
      version,
      archiveSha256,
      treeBlake3,
      sizeBytes: compressed.byteLength,
      yanked: 0,
      yankedReason: "",
      manifestJson: manifest.manifestJson,
      depsJson: JSON.stringify(manifest.deps),
      featuresJson: JSON.stringify(manifest.features),
      readmeMd,
      publishedBy: auth.userId,
      publishedAt: nowIso,
    }),
  );
  batchItems.push(
    auditLogInsert(db, {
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
    await db.batch(batchItems);
  } catch (err) {
    if (existedArchive === null) {
      const committed = await db
        .select({ version: versions.version })
        .from(versions)
        .where(
          and(
            eq(versions.packageName, name),
            eq(versions.version, version),
            eq(versions.archiveSha256, archiveSha256),
          ),
        )
        .get();
      if (committed === undefined) {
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
  c: Context<AppEnv>,
  rawName: string,
  rawVersion: string,
  yanked: boolean,
): Promise<Response> {
  const env = c.env;
  const auth = await authenticateSessionOrBearer(c.req.raw, env, "yank");
  const { name } = validatePackageName(rawName);
  const version = validateVersionString(rawVersion);
  const ipHash = sha256TextHex(clientIp(c.req.raw)).slice(0, 16);
  const db = createDb(env.DB);

  await enforceRateLimit(db, `yank:u:${auth.userId}`, 3600, 60);

  if (!(await isPackageOwner(db, name, auth.userId))) {
    throw new HttpError(403, "forbidden", `User '${auth.githubLogin}' is not an owner of '${name}'`);
  }

  let reason = "";
  if (yanked) {
    const body = await parseJsonBodyBounded<{ reason?: unknown }>(c.req.raw).catch(() => ({ reason: "" }));
    if (typeof body.reason === "string") {
      reason = body.reason.slice(0, 256);
    }
  }

  const nowIso = new Date().toISOString();
  const upd = await db
    .update(versions)
    .set({
      yanked: yanked ? 1 : 0,
      yankedReason: yanked ? reason : "",
      yankedAt: yanked ? nowIso : null,
    })
    .where(and(eq(versions.packageName, name), eq(versions.version, version)))
    .run();

  if ((upd.meta.changes ?? 0) !== 1) {
    throw new HttpError(404, "not_found", `Version '${name}@${version}' not found`);
  }

  await auditLogInsert(db, {
    actorUserId: auth.userId,
    tokenId: auth.tokenId,
    action: yanked ? "pkg.yank" : "pkg.unyank",
    packageName: name,
    version,
    detail: { reason },
    ipHash,
  });

  await writeSparseIndexCas(env, name);
  return jsonResponse({ name, version, yanked, reason });
}

export async function handleListOwners(c: Context<AppEnv>, rawName: string): Promise<Response> {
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
  const ownerRows = await db
    .select({
      github_login: users.githubLogin,
      role: owners.role,
      added_at: owners.addedAt,
    })
    .from(owners)
    .innerJoin(users, eq(users.id, owners.userId))
    .where(eq(owners.packageName, name))
    .orderBy(asc(users.githubLogin))
    .all();
  return jsonResponse({ name, owners: ownerRows });
}

export async function handleAddOwner(c: Context<AppEnv>, rawName: string): Promise<Response> {
  const env = c.env;
  const auth = await authenticateSessionOrBearer(c.req.raw, env, "owner");
  const { name } = validatePackageName(rawName);
  const ipHash = sha256TextHex(clientIp(c.req.raw)).slice(0, 16);
  const db = createDb(env.DB);

  await enforceRateLimit(db, `owner:u:${auth.userId}`, 3600, 60);

  if (!(await isPackageOwner(db, name, auth.userId))) {
    throw new HttpError(403, "forbidden", `User '${auth.githubLogin}' is not an owner of '${name}'`);
  }
  const body = await parseJsonBodyBounded<{ github_login?: unknown }>(c.req.raw);
  if (typeof body.github_login !== "string" || body.github_login.trim().length === 0) {
    throw new HttpError(400, "invalid_request", "Expected github_login string");
  }
  const trimmedLogin = body.github_login.trim();
  const targetUser = await db
    .select({ id: users.id, githubLogin: users.githubLogin })
    .from(users)
    .where(sql`lower(${users.githubLogin}) = lower(${trimmedLogin})`)
    .get();
  if (!targetUser) {
    throw new HttpError(404, "user_not_found", `GitHub user '${body.github_login}' has not logged in yet`);
  }

  const nowIso = new Date().toISOString();
  await db.batch([
    db
      .insert(owners)
      .values({
        packageName: name,
        userId: targetUser.id,
        role: "owner",
        addedBy: auth.userId,
        addedAt: nowIso,
      })
      .onConflictDoNothing({ target: [owners.packageName, owners.userId] }),
    auditLogInsert(db, {
      actorUserId: auth.userId,
      tokenId: auth.tokenId,
      action: "owner.add",
      packageName: name,
      detail: { target_login: targetUser.githubLogin },
      ipHash,
    }),
  ]);

  return jsonResponse({ name, added: targetUser.githubLogin }, 201);
}

export async function handleRemoveOwner(
  c: Context<AppEnv>,
  rawName: string,
  targetLogin: string,
): Promise<Response> {
  const env = c.env;
  const auth = await authenticateSessionOrBearer(c.req.raw, env, "owner");
  const { name } = validatePackageName(rawName);
  const ipHash = sha256TextHex(clientIp(c.req.raw)).slice(0, 16);
  const db = createDb(env.DB);

  await enforceRateLimit(db, `owner:u:${auth.userId}`, 3600, 60);

  if (!(await isPackageOwner(db, name, auth.userId))) {
    throw new HttpError(403, "forbidden", `User '${auth.githubLogin}' is not an owner of '${name}'`);
  }
  const trimmedLogin = targetLogin.trim();
  const targetUser = await db
    .select({ id: users.id, githubLogin: users.githubLogin })
    .from(users)
    .where(sql`lower(${users.githubLogin}) = lower(${trimmedLogin})`)
    .get();
  if (!targetUser) {
    throw new HttpError(404, "not_found", `Owner '${targetLogin}' not found`);
  }

  // Atomic last-owner guard: refuse deletion unless another owner remains.
  const del = await db
    .delete(owners)
    .where(
      and(
        eq(owners.packageName, name),
        eq(owners.userId, targetUser.id),
        sql`(SELECT COUNT(*) FROM ${owners} WHERE ${owners.packageName} = ${name}) > 1`,
      ),
    )
    .run();
  if ((del.meta.changes ?? 0) !== 1) {
    if (await isPackageOwner(db, name, targetUser.id)) {
      throw new HttpError(400, "last_owner", "Cannot remove the last remaining owner of a package");
    }
    throw new HttpError(404, "not_found", `User '${targetLogin}' is not an owner of '${name}'`);
  }
  await auditLogInsert(db, {
    actorUserId: auth.userId,
    tokenId: auth.tokenId,
    action: "owner.remove",
    packageName: name,
    detail: { target_login: targetUser.githubLogin },
    ipHash,
  });

  return jsonResponse({ name, removed: targetUser.githubLogin });
}

export interface PackageSummary {
  name: string;
  description: string;
  license: string;
  repository: string;
  homepage: string;
  updated_at: string;
  downloads?: number;
  official?: boolean;
  latest_version?: string;
  version_count?: number;
  yanked_count?: number;
}

export interface PackageDetail {
  package: {
    name: string;
    canonical_name: string;
    description: string;
    repository: string;
    license: string;
    homepage: string;
    readme_md: string;
    downloads: number;
    official: boolean;
    created_at: string;
    updated_at: string;
  };
  owners: string[];
  dependencies: Array<{
    name: string;
    package_name: string;
    req: string;
    features: string[];
    default_features: boolean;
    registry?: string;
    in_registry: boolean;
  }>;
  dependents: Array<{
    name: string;
    latest_version: string;
    req: string;
    description: string;
  }>;
  versions: Array<{
    version: string;
    archive_sha256: string;
    tree_blake3: string;
    size_bytes: number;
    yanked: boolean;
    yanked_reason: string;
    downloads: number;
    published_at: string;
  }>;
}

export async function queryPackages(
  env: Env,
  rawQuery: string,
  limit: number,
  offset: number,
  sortMode: boolean | "recent" | "name" | "downloads" = false,
): Promise<PackageSummary[]> {
  const q = rawQuery.trim().slice(0, 64);
  const pattern = `%${q.replace(/[\\%_]/g, "\\$&")}%`;
  const db = createDb(env.DB);
  const query = db
    .select({
      name: packages.name,
      description: packages.description,
      license: packages.license,
      repository: packages.repository,
      homepage: packages.homepage,
      downloads: packages.downloads,
      updated_at: packages.updatedAt,
    })
    .from(packages)
    .where(sql`${packages.name} LIKE ${pattern} ESCAPE '\\' OR ${packages.description} LIKE ${pattern} ESCAPE '\\'`);

  const mode = sortMode === true ? "recent" : sortMode === false ? "name" : sortMode;
  const ordered =
    mode === "downloads"
      ? query.orderBy(desc(packages.downloads), asc(packages.name))
      : mode === "recent"
        ? query.orderBy(desc(packages.updatedAt), asc(packages.name))
        : query.orderBy(asc(packages.name));

  return ordered.limit(limit).offset(offset).all();
}

async function enrichPackageSummaries(
  db: RegistryDb,
  rows: PackageSummary[],
): Promise<PackageSummary[]> {
  if (rows.length === 0) {
    return rows;
  }
  const names = rows.map((row) => row.name);
  // D1 enforces a 100-bind-parameter ceiling per SQL statement; chunk safely <= 90.
  const CHUNK_SIZE = 90;
  const verRows: Array<{ packageName: string; version: string; yanked: number }> = [];
  const officialNames = new Set<string>();
  for (let i = 0; i < names.length; i += CHUNK_SIZE) {
    const chunk = names.slice(i, i + CHUNK_SIZE);
    const [part, officialPart] = await Promise.all([
      db
        .select({
          packageName: versions.packageName,
          version: versions.version,
          yanked: versions.yanked,
        })
        .from(versions)
        .where(inArray(versions.packageName, chunk))
        .all(),
      db
        .select({ packageName: owners.packageName })
        .from(owners)
        .innerJoin(users, eq(users.id, owners.userId))
        .where(and(inArray(owners.packageName, chunk), eq(users.githubId, 0)))
        .all(),
    ]);
    verRows.push(...part);
    for (const o of officialPart) {
      officialNames.add(o.packageName);
    }
  }

  const grouped = new Map<string, Array<{ version: string; yanked: number }>>();
  for (const vr of verRows) {
    let list = grouped.get(vr.packageName);
    if (!list) {
      list = [];
      grouped.set(vr.packageName, list);
    }
    list.push({ version: vr.version, yanked: vr.yanked });
  }

  return rows.map((row) => {
    const list = grouped.get(row.name) ?? [];
    const sorted = [...list].sort((a, b) => {
      const pa = parseSemVer(a.version);
      const pb = parseSemVer(b.version);
      if (!pa || !pb) {
        return b.version.localeCompare(a.version);
      }
      return compareSemVer(pb, pa);
    });
    const active = sorted.find((v) => v.yanked === 0) ?? sorted[0];
    const yankedCount = list.filter((v) => v.yanked !== 0).length;
    return {
      ...row,
      official: officialNames.has(row.name),
      ...(active ? { latest_version: active.version } : {}),
      version_count: list.length,
      yanked_count: yankedCount,
    };
  });
}

export async function handleSearchPackages(c: Context<AppEnv>): Promise<Response> {
  const q = c.req.query("q") ?? "";
  const rawSort = c.req.query("sort");
  const sortParam: "recent" | "name" | "downloads" =
    rawSort === "name" ? "name" : rawSort === "downloads" ? "downloads" : "recent";
  const limitRaw = Number(c.req.query("limit") ?? "20");
  const offsetRaw = Number(c.req.query("offset") ?? "0");
  const limit = Number.isInteger(limitRaw) && limitRaw >= 1 && limitRaw <= 100 ? limitRaw : 20;
  const offset = Number.isInteger(offsetRaw) && offsetRaw >= 0 ? offsetRaw : 0;

  const trimmed = q.trim().slice(0, 64);
  const pattern = `%${trimmed.replace(/[\\%_]/g, "\\$&")}%`;
  const db = createDb(c.env.DB);

  const [rawRows, matchTotalRow, pkgTotalRow, verTotalRow] = await Promise.all([
    queryPackages(c.env, q, limit, offset, sortParam),
    db
      .select({ total: count() })
      .from(packages)
      .where(sql`${packages.name} LIKE ${pattern} ESCAPE '\\' OR ${packages.description} LIKE ${pattern} ESCAPE '\\'`)
      .get(),
    db.select({ total: count() }).from(packages).get(),
    db.select({ total: count() }).from(versions).get(),
  ]);

  const packageRows = await enrichPackageSummaries(db, rawRows);
  return jsonResponse({
    packages: packageRows,
    limit,
    offset,
    total: matchTotalRow?.total ?? packageRows.length,
    packages_total: pkgTotalRow?.total ?? 0,
    versions_total: verTotalRow?.total ?? 0,
  });
}

export async function handleMyPackages(c: Context<AppEnv>): Promise<Response> {
  const session = await requireOAuthSession(c.req.raw, c.env, false);
  const db = createDb(c.env.DB);
  const rows = await db
    .select({
      name: packages.name,
      description: packages.description,
      license: packages.license,
      repository: packages.repository,
      homepage: packages.homepage,
      downloads: packages.downloads,
      updated_at: packages.updatedAt,
    })
    .from(packages)
    .innerJoin(owners, eq(owners.packageName, packages.name))
    .where(eq(owners.userId, session.userId))
    .orderBy(desc(packages.updatedAt), asc(packages.name))
    .all();

  const enriched = await enrichPackageSummaries(db, rows);
  return jsonResponse({ packages: enriched });
}

export async function queryPackageDetail(env: Env, rawName: string): Promise<PackageDetail | null> {
  const { name } = validatePackageName(rawName);
  const db = createDb(env.DB);
  const pkg = await db
    .select({
      name: packages.name,
      canonical_name: packages.canonicalName,
      description: packages.description,
      repository: packages.repository,
      license: packages.license,
      homepage: packages.homepage,
      readme_md: packages.readmeMd,
      downloads: packages.downloads,
      created_at: packages.createdAt,
      updated_at: packages.updatedAt,
    })
    .from(packages)
    .where(eq(packages.name, name))
    .get();
  if (!pkg) {
    return null;
  }

  const verRows = await db
    .select({
      version: versions.version,
      archive_sha256: versions.archiveSha256,
      tree_blake3: versions.treeBlake3,
      size_bytes: versions.sizeBytes,
      yanked: versions.yanked,
      yanked_reason: versions.yankedReason,
      downloads: versions.downloads,
      deps_json: versions.depsJson,
      published_at: versions.publishedAt,
    })
    .from(versions)
    .where(eq(versions.packageName, name))
    .all();

  const sortedRawVersions = [...verRows].sort((a, b) => {
    const sa = parseSemVer(a.version);
    const sb = parseSemVer(b.version);
    if (sa && sb) return compareSemVer(sb, sa);
    return b.version < a.version ? -1 : b.version > a.version ? 1 : 0;
  });

  const sortedVersions = sortedRawVersions.map((v) => ({
    version: v.version,
    archive_sha256: v.archive_sha256,
    tree_blake3: v.tree_blake3,
    size_bytes: v.size_bytes,
    yanked: v.yanked === 1,
    yanked_reason: v.yanked_reason,
    downloads: v.downloads,
    published_at: v.published_at,
  }));

  // Direct dependencies of the latest active (non-yanked) version.
  const latestRaw = sortedRawVersions.find((v) => v.yanked === 0) ?? sortedRawVersions[0];
  let parsedDeps: Array<{
    name: string;
    package?: string;
    req: string;
    registry?: string;
    features?: string[];
    default_features?: boolean;
  }> = [];
  if (latestRaw?.deps_json) {
    try {
      const arr = JSON.parse(latestRaw.deps_json);
      if (Array.isArray(arr)) {
        parsedDeps = arr;
      }
    } catch {
      parsedDeps = [];
    }
  }

  const depTargetNames = [...new Set(parsedDeps.map((d) => d.package ?? d.name).filter(Boolean))];
  const existingDepNames = new Set<string>();
  if (depTargetNames.length > 0) {
    const found = await db
      .select({ name: packages.name })
      .from(packages)
      .where(inArray(packages.name, depTargetNames))
      .all();
    for (const row of found) {
      existingDepNames.add(row.name);
    }
  }

  const dependencies = parsedDeps
    .map((d) => {
      const targetPkg = d.package ?? d.name;
      return {
        name: d.name,
        package_name: targetPkg,
        req: d.req,
        features: Array.isArray(d.features) ? d.features : [],
        default_features: d.default_features !== false,
        ...(d.registry ? { registry: d.registry } : {}),
        in_registry: !d.registry && existingDepNames.has(targetPkg),
      };
    })
    .sort((a, b) => (a.name < b.name ? -1 : a.name > b.name ? 1 : 0));

  // Reverse dependencies ("dependents"): other packages whose latest active version depends on `name`.
  const needle = `%"${name}"%`;
  const candRows = await db
    .select({
      package_name: versions.packageName,
      version: versions.version,
      deps_json: versions.depsJson,
      description: packages.description,
    })
    .from(versions)
    .innerJoin(packages, eq(packages.name, versions.packageName))
    .where(and(ne(versions.packageName, name), eq(versions.yanked, 0), sql`${versions.depsJson} LIKE ${needle}`))
    .all();

  const latestByDependent = new Map<
    string,
    { version: string; deps_json: string; description: string }
  >();
  for (const row of candRows) {
    const prev = latestByDependent.get(row.package_name);
    if (!prev) {
      latestByDependent.set(row.package_name, {
        version: row.version,
        deps_json: row.deps_json,
        description: row.description,
      });
      continue;
    }
    const sa = parseSemVer(row.version);
    const sb = parseSemVer(prev.version);
    if ((sa && sb && compareSemVer(sa, sb) > 0) || (!sa && !sb && row.version > prev.version)) {
      latestByDependent.set(row.package_name, {
        version: row.version,
        deps_json: row.deps_json,
        description: row.description,
      });
    }
  }

  const dependents: PackageDetail["dependents"] = [];
  for (const [depPkgName, info] of latestByDependent.entries()) {
    try {
      const arr = JSON.parse(info.deps_json);
      if (!Array.isArray(arr)) continue;
      const match = arr.find(
        (d: { name?: string; package?: string; registry?: string }) =>
          !d.registry && (d.package ?? d.name) === name,
      ) as { req?: string } | undefined;
      if (match) {
        dependents.push({
          name: depPkgName,
          latest_version: info.version,
          req: typeof match.req === "string" ? match.req : "*",
          description: info.description,
        });
      }
    } catch {
      // Ignore malformed deps_json
    }
  }
  dependents.sort((a, b) => (a.name < b.name ? -1 : a.name > b.name ? 1 : 0));

  const ownerRows = await db
    .select({ github_login: users.githubLogin, github_id: users.githubId })
    .from(owners)
    .innerJoin(users, eq(users.id, owners.userId))
    .where(eq(owners.packageName, name))
    .orderBy(asc(users.githubLogin))
    .all();

  return {
    package: {
      ...pkg,
      official: ownerRows.some((r) => r.github_id === 0),
    },
    owners: ownerRows.map((r) => r.github_login),
    dependencies,
    dependents,
    versions: sortedVersions,
  };
}

export async function handlePackageInfo(c: Context<AppEnv>, rawName: string): Promise<Response> {
  const detail = await queryPackageDetail(c.env, rawName);
  if (!detail) {
    throw new HttpError(404, "not_found", `Package '${rawName}' not found`);
  }
  return jsonResponse(detail);
}

export async function handleDownload(
  c: Context<AppEnv>,
  rawName: string,
  rawVersion: string,
): Promise<Response> {
  const { name } = validatePackageName(rawName);
  const version = validateVersionString(rawVersion);
  const db = createDb(c.env.DB);
  const ver = await db
    .select({ archiveSha256: versions.archiveSha256 })
    .from(versions)
    .where(and(eq(versions.packageName, name), eq(versions.version, version)))
    .get();
  if (!ver) {
    throw new HttpError(404, "not_found", `Version '${name}@${version}' not found`);
  }

  const bump = db.batch([
    db
      .update(packages)
      .set({ downloads: sql`${packages.downloads} + 1` })
      .where(eq(packages.name, name)),
    db
      .update(versions)
      .set({ downloads: sql`${versions.downloads} + 1` })
      .where(and(eq(versions.packageName, name), eq(versions.version, version))),
  ]);
  try {
    c.executionCtx.waitUntil(bump);
  } catch {
    await bump;
  }

  const staticBase = c.env.STATIC_BASE_URL.replace(/\/+$/, "");
  const targetUrl = `${staticBase}/${archiveKey(name, version, ver.archiveSha256)}`;
  return new Response(null, {
    status: 302,
    headers: {
      location: targetUrl,
      "cache-control": "no-store",
      "x-content-type-options": "nosniff",
    },
  });
}

export function createPackageRoutes(): Hono<AppEnv> {
  const r = new Hono<AppEnv>();
  r.get("/", handleSearchPackages);
  r.get("/:name", (c) => handlePackageInfo(c, c.req.param("name")));
  r.get("/:name/:version/download", (c) => handleDownload(c, c.req.param("name"), c.req.param("version")));
  r.get("/:name/owners", (c) => handleListOwners(c, c.req.param("name")));
  r.post("/:name/owners", (c) => handleAddOwner(c, c.req.param("name")));
  r.delete("/:name/owners/:login", (c) => handleRemoveOwner(c, c.req.param("name"), c.req.param("login")));
  r.put("/:name/:version", (c) => handlePublish(c, c.req.param("name"), c.req.param("version")));
  r.post("/:name/:version/yank", (c) => handleYank(c, c.req.param("name"), c.req.param("version"), true));
  r.post("/:name/:version/unyank", (c) => handleYank(c, c.req.param("name"), c.req.param("version"), false));
  return r;
}
