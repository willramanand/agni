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
} from "./blake3.js";
import {
  archiveKey,
  invalidatePackageEdgeCache,
  sparseIndexKey,
  writeSparseIndexCas,
} from "./index_gen.js";
import { auditLogInsert, enforceRateLimit } from "./rate_limit.js";
import type { RegistryDb } from "./schema.js";
import { createDb, owners, packages, reverseDeps, users, versions } from "./schema.js";
import { compareSemVer, parseSemVer } from "./semver.js";
import { MAX_COMPRESSED_BYTES, streamParseValidateAndHashTarGz } from "./tar.js";
import type { AppEnv, Env } from "./types.js";
import {
  clientIp,
  computeWeakEtag,
  HttpError,
  jsonResponse,
  matchesIfNoneMatch,
  parseJsonBodyBounded,
  readBodyBounded,
} from "./types.js";
import {
  validateArchiveEntryFiles,
  validateManifest,
  validatePackageName,
  validateVersionString,
} from "./validate.js";

const D1_IN_CHUNK_SIZE = 80;
const REVERSE_DEP_INSERT_CHUNK = 30;
const MAX_PACKAGES_PER_USER = 50;
const MAX_VERSIONS_PER_PACKAGE = 200;
const MAX_USER_STORAGE_BYTES = 250 * 1024 * 1024;
const MIN_GITHUB_ACCOUNT_AGE_MS = 7 * 24 * 60 * 60 * 1000;
const API_CACHE_CONTROL = "public, max-age=60";
const DOWNLOAD_FLUSH_THRESHOLD = 10;
const DOWNLOAD_FLUSH_KEYS_THRESHOLD = 64;
const DOWNLOAD_FLUSH_BATCH_SIZE = 50;
const DOWNLOAD_FLUSH_INTERVAL_MS = 30_000;

const pendingDownloads = new Map<string, { count: number; lastFlushMs: number }>();
let pendingDownloadsTotal = 0;

function getDefaultCache(): Cache | null {
  if (typeof caches === "undefined") {
    return null;
  }
  return (caches as unknown as { default?: Cache }).default ?? null;
}

async function scheduleBackground(c: Context<AppEnv>, work: Promise<unknown>): Promise<void> {
  const safe = work.catch(() => undefined);
  try {
    c.executionCtx.waitUntil(safe);
  } catch {
    await safe;
  }
}

function recordPendingDownload(name: string, version: string): boolean {
  const key = `${name}@${version}`;
  const now = Date.now();
  pendingDownloadsTotal += 1;
  const cur = pendingDownloads.get(key);
  if (!cur) {
    pendingDownloads.set(key, { count: 1, lastFlushMs: now });
    return (
      pendingDownloadsTotal >= DOWNLOAD_FLUSH_THRESHOLD ||
      pendingDownloads.size >= DOWNLOAD_FLUSH_KEYS_THRESHOLD
    );
  }
  cur.count += 1;
  return (
    pendingDownloadsTotal >= DOWNLOAD_FLUSH_THRESHOLD ||
    pendingDownloads.size >= DOWNLOAD_FLUSH_KEYS_THRESHOLD ||
    cur.count >= DOWNLOAD_FLUSH_THRESHOLD ||
    now - cur.lastFlushMs >= DOWNLOAD_FLUSH_INTERVAL_MS
  );
}

/** Flushes buffered per-isolate download counters into D1 in bounded batches. */
export async function flushPendingDownloads(db: RegistryDb): Promise<number> {
  if (pendingDownloads.size === 0) {
    pendingDownloadsTotal = 0;
    return 0;
  }
  const snapshot = [...pendingDownloads.entries()];
  pendingDownloads.clear();
  pendingDownloadsTotal = 0;
  const entries: Array<[string, { count: number; lastFlushMs: number }]> = snapshot.filter(
    ([key, entry]) => entry.count > 0 && key.indexOf("@") > 0,
  );
  if (entries.length === 0) {
    return 0;
  }

  let flushedHits = 0;
  const maxEntriesPerBatch = Math.floor(DOWNLOAD_FLUSH_BATCH_SIZE / 2); // <= 25 versions + <= 25 packages = <= 50 stmts
  for (let i = 0; i < entries.length; i += maxEntriesPerBatch) {
    const group = entries.slice(i, i + maxEntriesPerBatch);
    const stmts: BatchItem<"sqlite">[] = [];
    const byPackage = new Map<string, number>();
    let groupHits = 0;

    for (const [key, entry] of group) {
      const at = key.indexOf("@");
      const pkgName = key.slice(0, at);
      const ver = key.slice(at + 1);
      groupHits += entry.count;
      byPackage.set(pkgName, (byPackage.get(pkgName) ?? 0) + entry.count);
      stmts.push(
        db
          .update(versions)
          .set({ downloads: sql`${versions.downloads} + ${entry.count}` })
          .where(and(eq(versions.packageName, pkgName), eq(versions.version, ver))),
      );
    }
    for (const [pkgName, total] of byPackage.entries()) {
      stmts.push(
        db
          .update(packages)
          .set({ downloads: sql`${packages.downloads} + ${total}` })
          .where(eq(packages.name, pkgName)),
      );
    }

    try {
      await db.batch(stmts as [BatchItem<"sqlite">, ...BatchItem<"sqlite">[]]);
      flushedHits += groupHits;
    } catch (err) {
      for (const [key, entry] of entries.slice(i)) {
        pendingDownloadsTotal += entry.count;
        const cur = pendingDownloads.get(key);
        if (cur) {
          cur.count += entry.count;
        } else {
          pendingDownloads.set(key, entry);
        }
      }
      throw err;
    }
  }
  return flushedHits;
}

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
  await enforceRateLimit(db, `pub:u:${auth.userId}`, 3600, isOfficialAccount ? 200 : 10, env.RL_PUBLISH);

  // Fast-fail metadata, ownership, immutability, and quota checks BEFORE reading/decompressing body.
  const existingByCanonical = await db
    .select({ name: packages.name, readmeMd: packages.readmeMd })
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

  let userTotalBytes = 0;
  if (isNewPackage) {
    await enforceRateLimit(db, `newpkg:u:${auth.userId}`, 86400, isOfficialAccount ? 200 : 3);
    if (!isOfficialAccount) {
      const userRow = await db
        .select({ githubCreatedAt: users.githubCreatedAt })
        .from(users)
        .where(eq(users.id, auth.userId))
        .get();
      if (userRow?.githubCreatedAt) {
        const createdMs = Date.parse(userRow.githubCreatedAt);
        if (Number.isFinite(createdMs) && Date.now() - createdMs < MIN_GITHUB_ACCOUNT_AGE_MS) {
          throw new HttpError(
            403,
            "account_too_new",
            "GitHub account must be at least 7 days old to publish new packages",
          );
        }
      }
      const pkgCountRow = await db
        .select({ total: count() })
        .from(packages)
        .where(eq(packages.createdBy, auth.userId))
        .get();
      if ((pkgCountRow?.total ?? 0) >= MAX_PACKAGES_PER_USER) {
        throw new HttpError(
          403,
          "quota_exceeded",
          `User has reached maximum of ${MAX_PACKAGES_PER_USER} packages`,
        );
      }
    }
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
    if (!isOfficialAccount) {
      const verCountRow = await db
        .select({ total: count() })
        .from(versions)
        .where(eq(versions.packageName, name))
        .get();
      if ((verCountRow?.total ?? 0) >= MAX_VERSIONS_PER_PACKAGE) {
        throw new HttpError(
          403,
          "quota_exceeded",
          `Package '${name}' has reached maximum of ${MAX_VERSIONS_PER_PACKAGE} versions`,
        );
      }
    }
  }

  if (!isOfficialAccount) {
    const sizeSumRow = await db
      .select({ totalBytes: sql<number>`COALESCE(SUM(${versions.sizeBytes}), 0)` })
      .from(versions)
      .where(eq(versions.publishedBy, auth.userId))
      .get();
    userTotalBytes = Number(sizeSumRow?.totalBytes ?? 0);
    if (userTotalBytes >= MAX_USER_STORAGE_BYTES) {
      throw new HttpError(
        403,
        "quota_exceeded",
        "User has exceeded the 250 MiB stored archive quota",
      );
    }
    // Check global publish cap only after per-user RL, ownership, immutability, and quotas pass.
    await enforceRateLimit(db, "pub:global", 3600, 120);
  }

  const compressed = await readBodyBounded(c.req.raw, MAX_COMPRESSED_BYTES);
  if (!isOfficialAccount && userTotalBytes + compressed.byteLength > MAX_USER_STORAGE_BYTES) {
    throw new HttpError(
      403,
      "quota_exceeded",
      "Upload would exceed the 250 MiB per-user stored archive quota",
    );
  }
  const archiveSha256 = sha256Hex(compressed);
  const expectedShaHdr = c.req.header("x-archive-sha256") ?? null;
  if (expectedShaHdr !== null && !constantTimeEqualStr(expectedShaHdr.toLowerCase(), archiveSha256)) {
    throw new HttpError(400, "checksum_mismatch", "X-Archive-Sha256 header does not match uploaded bytes");
  }

  const tarResult = await streamParseValidateAndHashTarGz(compressed);
  if (tarResult.manifestBytes === null) {
    throw new HttpError(400, "invalid_manifest", "Published tarball must contain root agni.toml");
  }

  let manifestText: string;
  try {
    manifestText = new TextDecoder("utf-8", { fatal: true }).decode(tarResult.manifestBytes);
  } catch {
    throw new HttpError(400, "invalid_manifest", "agni.toml must be valid UTF-8");
  }
  const manifest = validateManifest(manifestText, name, version);
  validateArchiveEntryFiles(tarResult.filePaths, manifest.entry);
  const treeBlake3 = tarResult.treeBlake3;

  // Optional root README.md (already bounded to 256 KiB during streaming).
  let readmeMd = "";
  if (tarResult.readmeBytes !== null) {
    try {
      readmeMd = new TextDecoder("utf-8", { fatal: true }).decode(tarResult.readmeBytes);
    } catch {
      readmeMd = "";
    }
  }
  const versionReadmeMd =
    !isNewPackage && existingByCanonical && readmeMd === existingByCanonical.readmeMd ? "" : readmeMd;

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
      readmeMd: versionReadmeMd,
      publishedBy: auth.userId,
      publishedAt: nowIso,
    }),
  );

  // Maintain indexed reverse_deps rows for local registry dependencies (excluding self-deps).
  const revDepTargets = [
    ...new Set(
      manifest.deps
        .filter((d) => !d.registry)
        .map((d) => d.package ?? d.name)
        .filter((targetPkg) => targetPkg !== name),
    ),
  ];
  const revDepBatchItems: [BatchItem<"sqlite">, ...BatchItem<"sqlite">[]] | BatchItem<"sqlite">[] = [];
  for (let i = 0; i < revDepTargets.length; i += REVERSE_DEP_INSERT_CHUNK) {
    const chunk = revDepTargets.slice(i, i + REVERSE_DEP_INSERT_CHUNK).map((depName) => ({
      depName,
      packageName: name,
      version,
    }));
    revDepBatchItems.push(db.insert(reverseDeps).values(chunk).onConflictDoNothing());
  }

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
    if (revDepBatchItems.length > 0) {
      try {
        await db.batch([...batchItems, ...revDepBatchItems]);
      } catch (revErr) {
        const revMsg = revErr instanceof Error ? revErr.message : String(revErr);
        if (!revMsg.includes("no such table: reverse_deps")) {
          throw revErr;
        }
        await db.batch(batchItems);
      }
    } else {
      await db.batch(batchItems);
    }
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

  try {
    await writeSparseIndexCas(env, name);
  } catch (err) {
    console.error(
      JSON.stringify({
        event: "sparse_index_update_failed",
        package: name,
        version,
        archive_sha256: archiveSha256,
        index_key: sparseIndexKey(name),
        error: err instanceof Error ? err.message : String(err),
      }),
    );
    throw new HttpError(
      503,
      "index_update_failed",
      `Package '${name}@${version}' committed to D1, but sparse index update failed; retry or repair index`,
    );
  }
  await invalidatePackageEdgeCache(env, name);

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
  await invalidatePackageEdgeCache(env, name);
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

  await invalidatePackageEdgeCache(env, name);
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

  await invalidatePackageEdgeCache(env, name);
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
  // D1 enforces a 100-bind-parameter ceiling per SQL statement; chunk safely <= 80.
  const verRows: Array<{ packageName: string; version: string; yanked: number }> = [];
  const officialNames = new Set<string>();
  for (let i = 0; i < names.length; i += D1_IN_CHUNK_SIZE) {
    const chunk = names.slice(i, i + D1_IN_CHUNK_SIZE);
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
  const db = createDb(c.env.DB);
  const ipHash = sha256TextHex(clientIp(c.req.raw)).slice(0, 16);
  await enforceRateLimit(db, `list:${ipHash}`, 60, 120, c.env.RL_PUBLIC);

  const q = c.req.query("q") ?? "";
  const rawSort = c.req.query("sort");
  const sortParam: "recent" | "name" | "downloads" =
    rawSort === "name" ? "name" : rawSort === "downloads" ? "downloads" : "recent";
  const limitRaw = Number(c.req.query("limit") ?? "20");
  const offsetRaw = Number(c.req.query("offset") ?? "0");
  const limit = Number.isInteger(limitRaw) && limitRaw >= 1 && limitRaw <= 100 ? limitRaw : 20;
  const offset = Number.isInteger(offsetRaw) && offsetRaw >= 0 ? offsetRaw : 0;

  const trimmed = q.trim().slice(0, 64);
  const apiBase = c.env.API_BASE_URL.replace(/\/+$/, "");
  const isDefaultQuery = trimmed === "" && sortParam === "recent" && limit === 20 && offset === 0;
  const cacheUrl = isDefaultQuery
    ? `${apiBase}/api/v1/packages`
    : `${apiBase}/api/v1/packages?${new URLSearchParams({
        q: trimmed,
        sort: sortParam,
        limit: String(limit),
        offset: String(offset),
      }).toString()}`;
  const cache = getDefaultCache();
  const cacheKey = new Request(cacheUrl, { method: "GET" });
  if (cache) {
    const cached = await cache.match(cacheKey).catch(() => undefined);
    if (cached) {
      const cachedEtag = cached.headers.get("etag");
      if (cachedEtag && matchesIfNoneMatch(c.req.raw, cachedEtag)) {
        return new Response(null, {
          status: 304,
          headers: {
            etag: cachedEtag,
            "cache-control": API_CACHE_CONTROL,
            "x-content-type-options": "nosniff",
          },
        });
      }
      return cached;
    }
  }

  const pattern = `%${trimmed.replace(/[\\%_]/g, "\\$&")}%`;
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
  const body = JSON.stringify({
    packages: packageRows,
    limit,
    offset,
    total: matchTotalRow?.total ?? packageRows.length,
    packages_total: pkgTotalRow?.total ?? 0,
    versions_total: verTotalRow?.total ?? 0,
  });
  const etag = await computeWeakEtag(body);
  const headers = {
    "content-type": "application/json; charset=utf-8",
    "x-content-type-options": "nosniff",
    "cache-control": API_CACHE_CONTROL,
    etag,
  };
  const resp = new Response(body, { status: 200, headers });
  if (cache) {
    await scheduleBackground(c, cache.put(cacheKey, resp.clone()));
  }
  if (matchesIfNoneMatch(c.req.raw, etag)) {
    return new Response(null, {
      status: 304,
      headers: {
        etag,
        "cache-control": API_CACHE_CONTROL,
        "x-content-type-options": "nosniff",
      },
    });
  }
  return resp;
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
  for (let i = 0; i < depTargetNames.length; i += D1_IN_CHUNK_SIZE) {
    const chunk = depTargetNames.slice(i, i + D1_IN_CHUNK_SIZE);
    const found = await db
      .select({ name: packages.name })
      .from(packages)
      .where(inArray(packages.name, chunk))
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

  // Reverse dependencies ("dependents"): indexed lookup via reverse_deps table.
  let candRows: Array<{
    package_name: string;
    version: string;
    deps_json: string;
    description: string;
  }> = [];
  try {
    candRows = await db
      .select({
        package_name: reverseDeps.packageName,
        version: reverseDeps.version,
        deps_json: versions.depsJson,
        description: packages.description,
      })
      .from(reverseDeps)
      .innerJoin(
        versions,
        and(eq(versions.packageName, reverseDeps.packageName), eq(versions.version, reverseDeps.version)),
      )
      .innerJoin(packages, eq(packages.name, reverseDeps.packageName))
      .where(and(eq(reverseDeps.depName, name), ne(reverseDeps.packageName, name), eq(versions.yanked, 0)))
      .all();
  } catch (revErr) {
    const revMsg = revErr instanceof Error ? revErr.message : String(revErr);
    if (!revMsg.includes("no such table: reverse_deps")) {
      throw revErr;
    }
  }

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
  const { name } = validatePackageName(rawName);
  const db = createDb(c.env.DB);
  const ipHash = sha256TextHex(clientIp(c.req.raw)).slice(0, 16);
  await enforceRateLimit(db, `info:${ipHash}`, 60, 240, c.env.RL_PUBLIC);

  const apiBase = c.env.API_BASE_URL.replace(/\/+$/, "");
  const cache = getDefaultCache();
  const cacheKey = new Request(`${apiBase}/api/v1/packages/${encodeURIComponent(name)}`, { method: "GET" });
  if (cache) {
    const cached = await cache.match(cacheKey).catch(() => undefined);
    if (cached) {
      const cachedEtag = cached.headers.get("etag");
      if (cachedEtag && matchesIfNoneMatch(c.req.raw, cachedEtag)) {
        return new Response(null, {
          status: 304,
          headers: {
            etag: cachedEtag,
            "cache-control": API_CACHE_CONTROL,
            "x-content-type-options": "nosniff",
          },
        });
      }
      return cached;
    }
  }

  const detail = await queryPackageDetail(c.env, name);
  if (!detail) {
    throw new HttpError(404, "not_found", `Package '${name}' not found`);
  }
  const body = JSON.stringify(detail);
  const etag = await computeWeakEtag(body);
  const resp = new Response(body, {
    status: 200,
    headers: {
      "content-type": "application/json; charset=utf-8",
      "x-content-type-options": "nosniff",
      "cache-control": API_CACHE_CONTROL,
      etag,
    },
  });
  if (cache) {
    await scheduleBackground(c, cache.put(cacheKey, resp.clone()));
  }
  if (matchesIfNoneMatch(c.req.raw, etag)) {
    return new Response(null, {
      status: 304,
      headers: {
        etag,
        "cache-control": API_CACHE_CONTROL,
        "x-content-type-options": "nosniff",
      },
    });
  }
  return resp;
}

export async function handleDownload(
  c: Context<AppEnv>,
  rawName: string,
  rawVersion: string,
): Promise<Response> {
  const { name } = validatePackageName(rawName);
  const version = validateVersionString(rawVersion);
  const db = createDb(c.env.DB);
  const ipHash = sha256TextHex(clientIp(c.req.raw)).slice(0, 16);
  await enforceRateLimit(db, `dl:${ipHash}`, 60, 120, c.env.RL_PUBLIC);

  const apiBase = c.env.API_BASE_URL.replace(/\/+$/, "");
  const cache = getDefaultCache();
  const cacheKey = new Request(
    `${apiBase}/api/v1/packages/${encodeURIComponent(name)}/${encodeURIComponent(version)}/download`,
    { method: "GET" },
  );
  if (cache) {
    const cached = await cache.match(cacheKey).catch(() => undefined);
    if (cached) {
      if (recordPendingDownload(name, version)) {
        await scheduleBackground(c, flushPendingDownloads(db));
      }
      return cached;
    }
  }

  const ver = await db
    .select({ archiveSha256: versions.archiveSha256 })
    .from(versions)
    .where(and(eq(versions.packageName, name), eq(versions.version, version)))
    .get();
  if (!ver) {
    throw new HttpError(404, "not_found", `Version '${name}@${version}' not found`);
  }

  const staticBase = c.env.STATIC_BASE_URL.replace(/\/+$/, "");
  const targetUrl = `${staticBase}/${archiveKey(name, version, ver.archiveSha256)}`;
  const resp = new Response(null, {
    status: 302,
    headers: {
      location: targetUrl,
      "cache-control": API_CACHE_CONTROL,
      "x-content-type-options": "nosniff",
    },
  });
  if (cache) {
    await scheduleBackground(c, cache.put(cacheKey, resp.clone()));
  }
  if (recordPendingDownload(name, version)) {
    await scheduleBackground(c, flushPendingDownloads(db));
  }
  return resp;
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
