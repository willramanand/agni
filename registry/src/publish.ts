import { and, asc, desc, eq, inArray, ne, or, sql } from "drizzle-orm";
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
import { getActiveDescriptionCorrections, getCatalogEnrichment } from "./catalog_correction.js";
import type { DownloadsStatus } from "./downloads.js";
import { getDownloadSummary, getVersionDownloadTotalsMap } from "./downloads.js";
import { archiveKey, sparseIndexKey, writeSparseIndexCas } from "./index_gen.js";
import { auditLogInsert, enforceRateLimit } from "./rate_limit.js";
import type { ReleaseCompatibility } from "./release_policy.js";
import {
  extractReleaseMetadata,
  parseFeaturesJson,
  selectReleasePolicy,
  sortVersionsSemVerDesc,
} from "./release_policy.js";
import type { RegistryDb } from "./schema.js";
import {
  advisories,
  auditLogs,
  createDb,
  docBuilds,
  owners,
  packageDeprecations,
  packages,
  users,
  versions,
} from "./schema.js";
import type { SearchSortMode } from "./search.js";
import { loadEnrichedCatalogRows, searchPackages } from "./search.js";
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
  const auth = await authenticateBearer(c.req.raw, env, "publish", rawName);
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
  const manifestEntry = files.find((f) => f.path === "agni.toml");
  if (!manifestEntry) {
    throw new HttpError(400, "invalid_manifest", "Published tarball must contain root agni.toml");
  }

  let manifestText: string;
  try {
    manifestText = new TextDecoder("utf-8", { fatal: true }).decode(manifestEntry.bytes);
  } catch {
    throw new HttpError(400, "invalid_manifest", "agni.toml must be valid UTF-8");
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

  let isNewRecommended = isNewPackage;
  if (!isNewPackage) {
    const existingVers = await db
      .select({ version: versions.version, yanked: versions.yanked })
      .from(versions)
      .where(eq(versions.packageName, name))
      .all();
    const afterPolicy = selectReleasePolicy([...existingVers, { version, yanked: 0 }]);
    isNewRecommended = afterPolicy.default_version === version;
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
    : isNewRecommended
      ? db
          .update(packages)
          .set({
            description: manifest.description,
            repository: manifest.repository,
            license: manifest.license,
            homepage: manifest.homepage,
            readmeMd,
            updatedAt: nowIso,
          })
          .where(eq(packages.name, name))
      : db
          .update(packages)
          .set({ updatedAt: nowIso })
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

export type DocBuildState =
  | "not_built"
  | "pending"
  | "building"
  | "ready"
  | "failed"
  | "unsupported";

export interface DocBuildInfo {
  package_name: string;
  version: string;
  state: DocBuildState;
  compiler_version: string;
  generator_version: string;
  index_url: string | null;
  summary: string;
  updated_at: string | null;
}

export interface DeprecationInfo {
  deprecated: true;
  reason: string;
  replacement_package: string | null;
  deprecated_at: string;
  updated_at: string;
}

export interface AdvisoryInfo {
  id: string;
  package_name: string;
  affected_versions: string;
  patched_versions: string | null;
  severity: "low" | "medium" | "high" | "critical";
  title: string;
  summary: string;
  reference_url: string | null;
  state: "published" | "withdrawn";
  published_at: string | null;
  withdrawn_at: string | null;
  updated_at: string;
}

export interface PackageSummary {
  name: string;
  description: string;
  license: string;
  repository: string;
  homepage: string;
  updated_at: string;
  downloads?: number;
  downloads_status?: DownloadsStatus;
  official?: boolean;
  latest_version?: string;
  recommended_stable?: string | null;
  latest_preview?: string | null;
  all_yanked?: boolean;
  version_count?: number;
  yanked_count?: number;
  categories?: string[];
  keywords?: string[];
  deprecated?: boolean;
}

export interface PackageDependencyInfo {
  name: string;
  package_name: string;
  req: string;
  features: string[];
  default_features: boolean;
  registry?: string;
  in_registry: boolean;
}

export interface PackageDependentInfo {
  name: string;
  latest_version: string;
  req: string;
  description: string;
}

export interface PackageVersionSummary {
  version: string;
  archive_sha256: string;
  tree_blake3: string;
  size_bytes: number;
  yanked: boolean;
  yanked_reason: string;
  downloads: number;
  published_at: string;
}

export interface PackageDetail {
  selected_version: string | null;
  recommended_stable: string | null;
  latest_preview: string | null;
  all_yanked: boolean;
  downloads_status: DownloadsStatus;
  deprecation: DeprecationInfo | null;
  features: Record<string, string[]>;
  docs: DocBuildInfo | null;
  advisories: AdvisoryInfo[];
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
  dependencies: PackageDependencyInfo[];
  dependents: PackageDependentInfo[];
  versions: PackageVersionSummary[];
}

export interface ExactReleaseDetail {
  name: string;
  version: string;
  recommended_stable: string | null;
  latest_preview: string | null;
  all_yanked: boolean;
  yanked: boolean;
  yanked_reason: string;
  deprecation: DeprecationInfo | null;
  description: string;
  license: string;
  repository: string;
  homepage: string;
  readme_md: string;
  official: boolean;
  owners: string[];
  published_at: string;
  archive_sha256: string;
  tree_blake3: string;
  size_bytes: number;
  downloads_status: DownloadsStatus;
  compatibility: ReleaseCompatibility;
  features: Record<string, string[]>;
  dependencies: PackageDependencyInfo[];
  dependents: PackageDependentInfo[];
  docs: DocBuildInfo;
  advisories: AdvisoryInfo[];
  versions: PackageVersionSummary[];
}

export async function queryPackages(
  env: Env,
  rawQuery: string,
  limit: number,
  offset: number,
  sortMode: boolean | SearchSortMode = false,
): Promise<PackageSummary[]> {
  const mode: SearchSortMode =
    sortMode === true ? "recent" : sortMode === false ? "name" : sortMode;
  const db = createDb(env.DB);
  const res = await searchPackages(db, {
    q: rawQuery,
    limit,
    offset,
    sort: mode,
  });
  return res.packages;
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
    const policy = selectReleasePolicy(list);
    const sorted = sortVersionsSemVerDesc(list);
    const latestVersion = policy.default_version ?? sorted[0]?.version;
    const yankedCount = list.filter((v) => v.yanked !== 0).length;
    return {
      ...row,
      official: officialNames.has(row.name),
      ...(latestVersion ? { latest_version: latestVersion } : {}),
      recommended_stable: policy.recommended_stable,
      latest_preview: policy.latest_preview,
      all_yanked: policy.all_yanked,
      version_count: list.length,
      yanked_count: yankedCount,
    };
  });
}

export async function handleSearchPackages(c: Context<AppEnv>): Promise<Response> {
  const q = c.req.query("q") ?? "";
  const rawSort = c.req.query("sort");
  const sortParam: SearchSortMode | undefined =
    rawSort === "relevance" || rawSort === "name" || rawSort === "downloads" || rawSort === "recent"
      ? rawSort
      : undefined;
  const limitRaw = Number(c.req.query("limit") ?? "20");
  const offsetRaw = Number(c.req.query("offset") ?? "0");
  const limit = Number.isInteger(limitRaw) && limitRaw >= 1 ? Math.min(limitRaw, 100) : 20;
  const offset = Number.isInteger(offsetRaw) && offsetRaw >= 0 ? offsetRaw : 0;
  const category = c.req.query("category") ?? "";
  const rawOfficial = c.req.query("official")?.trim().toLowerCase();
  const official =
    rawOfficial === "true" || rawOfficial === "1"
      ? true
      : rawOfficial === "false" || rawOfficial === "0"
        ? false
        : null;

  const db = createDb(c.env.DB);
  const result = await searchPackages(db, {
    q,
    limit,
    offset,
    ...(sortParam !== undefined ? { sort: sortParam } : {}),
    ...(category ? { category } : {}),
    official,
  });

  return jsonResponse(result, 200, {
    "cache-control": "public, max-age=60",
  });
}

export async function handleCatalogJson(c: Context<AppEnv>): Promise<Response> {
  const db = createDb(c.env.DB);
  const rows = await loadEnrichedCatalogRows(db);
  const apiBase = c.env.API_BASE_URL.replace(/\/+$/, "");

  const catalogPackages = rows.map((row) => {
    const fallbackDesc =
      getCatalogEnrichment(row.canonical_name)?.default_description ??
      `${row.name} package for the Agni programming language.`;
    return {
      id: row.canonical_name,
      name: row.name,
      version: row.recommended_stable ?? row.latest_preview ?? row.latest_version ?? null,
      category: row.categories[0] ?? "general",
      description: row.description.trim().length > 0 ? row.description : fallbackDesc,
      recommended_stable: row.recommended_stable,
      latest_preview: row.latest_preview,
      keywords: row.keywords,
      categories: row.categories,
      official: row.official,
      url: `${apiBase}/packages/${encodeURIComponent(row.name)}`,
    };
  });

  return jsonResponse(
    {
      schema_version: 1,
      generated_at: new Date().toISOString(),
      packages: catalogPackages,
    },
    200,
    {
      "access-control-allow-origin": "*",
      "cache-control": "public, max-age=300",
    },
  );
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
  return jsonResponse({ packages: enriched }, 200, {
    "cache-control": "private, no-store",
  });
}

async function resolveDependenciesForVersion(
  db: RegistryDb,
  depsJson: string | null | undefined,
): Promise<PackageDependencyInfo[]> {
  let parsedDeps: Array<{
    name: string;
    package?: string;
    req: string;
    registry?: string;
    features?: string[];
    default_features?: boolean;
  }> = [];
  if (depsJson) {
    try {
      const arr = JSON.parse(depsJson);
      if (Array.isArray(arr)) {
        parsedDeps = arr;
      }
    } catch {
      parsedDeps = [];
    }
  }

  const depTargetNames = [...new Set(parsedDeps.map((d) => d.package ?? d.name).filter(Boolean))];
  const existingDepNames = new Set<string>();
  const CHUNK_SIZE = 90;
  for (let i = 0; i < depTargetNames.length; i += CHUNK_SIZE) {
    const chunk = depTargetNames.slice(i, i + CHUNK_SIZE);
    const found = await db
      .select({ name: packages.name })
      .from(packages)
      .where(inArray(packages.name, chunk))
      .all();
    for (const row of found) {
      existingDepNames.add(row.name);
    }
  }

  return parsedDeps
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
}

async function resolveDependents(db: RegistryDb, name: string): Promise<PackageDependentInfo[]> {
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

  const dependents: PackageDependentInfo[] = [];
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
  return dependents;
}

function defaultDocBuildInfo(packageName: string, version: string): DocBuildInfo {
  return {
    package_name: packageName,
    version,
    state: "not_built",
    compiler_version: "",
    generator_version: "",
    index_url: null,
    summary: "",
    updated_at: null,
  };
}

async function fetchDocBuildInfo(
  db: RegistryDb,
  packageName: string,
  version: string,
): Promise<DocBuildInfo> {
  const row = await db
    .select()
    .from(docBuilds)
    .where(and(eq(docBuilds.packageName, packageName), eq(docBuilds.version, version)))
    .get();
  if (!row) {
    return defaultDocBuildInfo(packageName, version);
  }
  return {
    package_name: row.packageName,
    version: row.version,
    state: row.state as DocBuildState,
    compiler_version: row.compilerVersion,
    generator_version: row.generatorVersion,
    index_url: row.indexUrl,
    summary: row.summary,
    updated_at: row.updatedAt,
  };
}

async function fetchPackageDeprecation(
  db: RegistryDb,
  packageName: string,
): Promise<DeprecationInfo | null> {
  const row = await db
    .select()
    .from(packageDeprecations)
    .where(eq(packageDeprecations.packageName, packageName))
    .get();
  if (!row) return null;
  return {
    deprecated: true,
    reason: row.reason,
    replacement_package: row.replacementPackage,
    deprecated_at: row.deprecatedAt,
    updated_at: row.updatedAt,
  };
}

async function fetchPublishedAdvisories(
  db: RegistryDb,
  packageName?: string,
): Promise<AdvisoryInfo[]> {
  const predicate = packageName
    ? and(eq(advisories.packageName, packageName), inArray(advisories.state, ["published", "withdrawn"]))
    : inArray(advisories.state, ["published", "withdrawn"]);
  const rows = await db
    .select()
    .from(advisories)
    .where(predicate)
    .orderBy(desc(advisories.updatedAt), asc(advisories.id))
    .all();
  return rows.map((r) => ({
    id: r.id,
    package_name: r.packageName,
    affected_versions: r.affectedVersions,
    patched_versions: r.patchedVersions,
    severity: r.severity as AdvisoryInfo["severity"],
    title: r.title,
    summary: r.summary,
    reference_url: r.referenceUrl,
    state: r.state as "published" | "withdrawn",
    published_at: r.publishedAt,
    withdrawn_at: r.withdrawnAt,
    updated_at: r.updatedAt,
  }));
}

async function loadPackageContext(db: RegistryDb, rawName: string) {
  const { name } = validatePackageName(rawName);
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

  const [verRows, versionDownloadsMap] = await Promise.all([
    db
      .select({
        version: versions.version,
        archive_sha256: versions.archiveSha256,
        tree_blake3: versions.treeBlake3,
        size_bytes: versions.sizeBytes,
        yanked: versions.yanked,
        yanked_reason: versions.yankedReason,
        manifest_json: versions.manifestJson,
        deps_json: versions.depsJson,
        features_json: versions.featuresJson,
        readme_md: versions.readmeMd,
        published_at: versions.publishedAt,
      })
      .from(versions)
      .where(eq(versions.packageName, name))
      .all(),
    getVersionDownloadTotalsMap(db, name),
  ]);

  const sortedRawVersions = sortVersionsSemVerDesc(verRows);
  const policy = selectReleasePolicy(sortedRawVersions);
  const sortedVersions: PackageVersionSummary[] = sortedRawVersions.map((v) => ({
    version: v.version,
    archive_sha256: v.archive_sha256,
    tree_blake3: v.tree_blake3,
    size_bytes: v.size_bytes,
    yanked: v.yanked === 1,
    yanked_reason: v.yanked_reason,
    downloads: versionDownloadsMap.get(v.version) ?? 0,
    published_at: v.published_at,
  }));

  const [ownerRows, deprecation, pkgAdvisories, dependents, correctionsMap] = await Promise.all([
    db
      .select({ github_login: users.githubLogin, github_id: users.githubId })
      .from(owners)
      .innerJoin(users, eq(users.id, owners.userId))
      .where(eq(owners.packageName, name))
      .orderBy(asc(users.githubLogin))
      .all(),
    fetchPackageDeprecation(db, name),
    fetchPublishedAdvisories(db, name),
    resolveDependents(db, name),
    getActiveDescriptionCorrections(db, [name]),
  ]);

  return {
    pkg,
    sortedRawVersions,
    sortedVersions,
    policy,
    ownerRows,
    official: ownerRows.some((r) => r.github_id === 0),
    deprecation,
    advisories: pkgAdvisories,
    dependents,
    activeCorrection: correctionsMap.get(name) ?? null,
  };
}

export async function queryPackageDetail(env: Env, rawName: string): Promise<PackageDetail | null> {
  const db = createDb(env.DB);
  const ctx = await loadPackageContext(db, rawName);
  if (!ctx) {
    return null;
  }

  const selectedVersion = ctx.policy.default_version;
  const selectedRaw = selectedVersion
    ? ctx.sortedRawVersions.find((v) => v.version === selectedVersion)
    : undefined;

  const meta = extractReleaseMetadata(selectedRaw?.manifest_json);
  const description =
    meta.description.trim().length > 0
      ? meta.description
      : (ctx.activeCorrection ?? ctx.pkg.description);
  const license = selectedRaw && meta.valid ? meta.license : ctx.pkg.license;
  const repository = selectedRaw && meta.valid ? meta.repository : ctx.pkg.repository;
  const homepage = selectedRaw && meta.valid ? meta.homepage : ctx.pkg.homepage;
  const readme_md = selectedRaw ? selectedRaw.readme_md : "";
  const features = selectedRaw ? parseFeaturesJson(selectedRaw.features_json) : {};

  const [dependencies, dlSummary, docs] = await Promise.all([
    resolveDependenciesForVersion(db, selectedRaw?.deps_json),
    getDownloadSummary(db, ctx.pkg.name),
    selectedVersion ? fetchDocBuildInfo(db, ctx.pkg.name, selectedVersion) : Promise.resolve(null),
  ]);

  return {
    selected_version: selectedVersion,
    recommended_stable: ctx.policy.recommended_stable,
    latest_preview: ctx.policy.latest_preview,
    all_yanked: ctx.policy.all_yanked,
    downloads_status: dlSummary.downloads_status,
    deprecation: ctx.deprecation,
    features,
    docs,
    advisories: ctx.advisories,
    package: {
      ...ctx.pkg,
      description,
      license,
      repository,
      homepage,
      readme_md,
      downloads: dlSummary.downloads_total ?? 0,
      official: ctx.official,
    },
    owners: ctx.ownerRows.map((r) => r.github_login),
    dependencies,
    dependents: ctx.dependents,
    versions: ctx.sortedVersions,
  };
}

export async function queryExactReleaseDetail(
  env: Env,
  rawName: string,
  rawVersion: string,
): Promise<ExactReleaseDetail | null> {
  const { name } = validatePackageName(rawName);
  const version = validateVersionString(rawVersion);
  const db = createDb(env.DB);
  const ctx = await loadPackageContext(db, name);
  if (!ctx) {
    return null;
  }

  const releaseRow = ctx.sortedRawVersions.find((v) => v.version === version);
  if (!releaseRow) {
    return null;
  }

  const meta = extractReleaseMetadata(releaseRow.manifest_json);
  const description =
    meta.description.trim().length > 0
      ? meta.description
      : (ctx.activeCorrection ?? ctx.pkg.description);
  const license = meta.valid ? meta.license : ctx.pkg.license;
  const repository = meta.valid ? meta.repository : ctx.pkg.repository;
  const homepage = meta.valid ? meta.homepage : ctx.pkg.homepage;
  const features = parseFeaturesJson(releaseRow.features_json);

  const [dependencies, dlSummary, docs] = await Promise.all([
    resolveDependenciesForVersion(db, releaseRow.deps_json),
    getDownloadSummary(db, name, version),
    fetchDocBuildInfo(db, name, version),
  ]);

  return {
    name: ctx.pkg.name,
    version: releaseRow.version,
    recommended_stable: ctx.policy.recommended_stable,
    latest_preview: ctx.policy.latest_preview,
    all_yanked: ctx.policy.all_yanked,
    yanked: releaseRow.yanked === 1,
    yanked_reason: releaseRow.yanked_reason,
    deprecation: ctx.deprecation,
    description,
    license,
    repository,
    homepage,
    readme_md: releaseRow.readme_md,
    official: ctx.official,
    owners: ctx.ownerRows.map((r) => r.github_login),
    published_at: releaseRow.published_at,
    archive_sha256: releaseRow.archive_sha256,
    tree_blake3: releaseRow.tree_blake3,
    size_bytes: releaseRow.size_bytes,
    downloads_status: dlSummary.downloads_status,
    compatibility: meta.compatibility,
    features,
    dependencies,
    dependents: ctx.dependents,
    docs,
    advisories: ctx.advisories,
    versions: ctx.sortedVersions,
  };
}

export async function handlePackageInfo(c: Context<AppEnv>, rawName: string): Promise<Response> {
  const detail = await queryPackageDetail(c.env, rawName);
  if (!detail) {
    throw new HttpError(404, "not_found", `Package '${rawName}' not found`);
  }
  return jsonResponse(detail, 200, {
    "cache-control": "public, max-age=60",
  });
}

export async function handlePackageVersionDetail(
  c: Context<AppEnv>,
  rawName: string,
  rawVersion: string,
): Promise<Response> {
  const detail = await queryExactReleaseDetail(c.env, rawName, rawVersion);
  if (!detail) {
    throw new HttpError(404, "not_found", `Version '${rawName}@${rawVersion}' not found`);
  }
  return jsonResponse(detail, 200, {
    "cache-control": "public, max-age=60",
  });
}

export async function handlePackageVersionDocs(
  c: Context<AppEnv>,
  rawName: string,
  rawVersion: string,
): Promise<Response> {
  const { name } = validatePackageName(rawName);
  const version = validateVersionString(rawVersion);
  const db = createDb(c.env.DB);
  const ver = await db
    .select({ version: versions.version })
    .from(versions)
    .where(and(eq(versions.packageName, name), eq(versions.version, version)))
    .get();
  if (!ver) {
    throw new HttpError(404, "not_found", `Version '${name}@${version}' not found`);
  }
  const docs = await fetchDocBuildInfo(db, name, version);
  return jsonResponse(docs, 200, {
    "cache-control": "public, max-age=60",
  });
}

export async function handleListAdvisories(c: Context<AppEnv>): Promise<Response> {
  const rawPkg = c.req.query("package");
  let pkgFilter: string | undefined;
  if (rawPkg !== undefined && rawPkg.trim().length > 0) {
    pkgFilter = validatePackageName(rawPkg.trim()).name;
  }
  const db = createDb(c.env.DB);
  const list = await fetchPublishedAdvisories(db, pkgFilter);
  return jsonResponse(
    {
      schema_version: 1,
      generated_at: new Date().toISOString(),
      advisories: list,
    },
    200,
    {
      "cache-control": "public, max-age=300",
    },
  );
}

export async function handleSetDeprecation(c: Context<AppEnv>, rawName: string): Promise<Response> {
  const env = c.env;
  const auth = await authenticateSessionOrBearer(c.req.raw, env, "owner");
  const { name } = validatePackageName(rawName);
  const ipHash = sha256TextHex(clientIp(c.req.raw)).slice(0, 16);
  const db = createDb(env.DB);

  await enforceRateLimit(db, `dep:u:${auth.userId}`, 3600, 60);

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
    reason?: unknown;
    replacement_package?: unknown;
  }>(c.req.raw).catch(() => ({ reason: "", replacement_package: null }));
  const reason = typeof body.reason === "string" ? body.reason.trim().slice(0, 512) : "";
  let replacementPackage: string | null = null;
  if (typeof body.replacement_package === "string" && body.replacement_package.trim().length > 0) {
    replacementPackage = validatePackageName(body.replacement_package.trim()).name;
  } else if (body.replacement_package !== undefined && body.replacement_package !== null) {
    throw new HttpError(400, "invalid_request", "replacement_package must be a valid package name or null");
  }

  const nowIso = new Date().toISOString();
  const detailJson = JSON.stringify({ reason, replacement_package: replacementPackage });
  await db.batch([
    db
      .insert(packageDeprecations)
      .values({
        packageName: name,
        reason,
        replacementPackage,
        deprecatedBy: auth.userId,
        deprecatedAt: nowIso,
        updatedAt: nowIso,
      })
      .onConflictDoUpdate({
        target: packageDeprecations.packageName,
        set: {
          reason,
          replacementPackage,
          deprecatedBy: auth.userId,
          updatedAt: nowIso,
        },
      }),
    auditLogInsert(db, {
      actorUserId: auth.userId,
      tokenId: auth.tokenId,
      action: "pkg.deprecate",
      packageName: name,
      detail: { reason, replacement_package: replacementPackage },
      ipHash,
    }),
    db.insert(auditLogs).values({
      actorUserId: auth.userId,
      tokenId: auth.tokenId,
      actorLabel: auth.githubLogin,
      action: "pkg.deprecate",
      packageName: name,
      detailJson,
      ipHash,
      createdAt: nowIso,
    }),
  ]);

  const saved = await fetchPackageDeprecation(db, name);
  return jsonResponse({
    name,
    deprecated: true,
    reason: saved?.reason ?? reason,
    replacement_package: saved?.replacement_package ?? replacementPackage,
    deprecated_at: saved?.deprecated_at ?? nowIso,
    updated_at: saved?.updated_at ?? nowIso,
  });
}

export async function handleClearDeprecation(c: Context<AppEnv>, rawName: string): Promise<Response> {
  const env = c.env;
  const auth = await authenticateSessionOrBearer(c.req.raw, env, "owner");
  const { name } = validatePackageName(rawName);
  const ipHash = sha256TextHex(clientIp(c.req.raw)).slice(0, 16);
  const db = createDb(env.DB);

  await enforceRateLimit(db, `dep:u:${auth.userId}`, 3600, 60);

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

  const nowIso = new Date().toISOString();
  await db.batch([
    db.delete(packageDeprecations).where(eq(packageDeprecations.packageName, name)),
    auditLogInsert(db, {
      actorUserId: auth.userId,
      tokenId: auth.tokenId,
      action: "pkg.undeprecate",
      packageName: name,
      detail: {},
      ipHash,
    }),
    db.insert(auditLogs).values({
      actorUserId: auth.userId,
      tokenId: auth.tokenId,
      actorLabel: auth.githubLogin,
      action: "pkg.undeprecate",
      packageName: name,
      detailJson: "{}",
      ipHash,
      createdAt: nowIso,
    }),
  ]);

  return jsonResponse({ name, deprecated: false });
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
  r.get("/:name/versions/:version/docs", (c) =>
    handlePackageVersionDocs(c, c.req.param("name"), c.req.param("version")),
  );
  r.get("/:name/versions/:version", (c) =>
    handlePackageVersionDetail(c, c.req.param("name"), c.req.param("version")),
  );
  r.put("/:name/deprecation", (c) => handleSetDeprecation(c, c.req.param("name")));
  r.delete("/:name/deprecation", (c) => handleClearDeprecation(c, c.req.param("name")));
  r.get("/:name/owners", (c) => handleListOwners(c, c.req.param("name")));
  r.post("/:name/owners", (c) => handleAddOwner(c, c.req.param("name")));
  r.delete("/:name/owners/:login", (c) => handleRemoveOwner(c, c.req.param("name"), c.req.param("login")));
  r.get("/:name", (c) => handlePackageInfo(c, c.req.param("name")));
  r.get("/:name/:version/download", (c) => handleDownload(c, c.req.param("name"), c.req.param("version")));
  r.put("/:name/:version", (c) => handlePublish(c, c.req.param("name"), c.req.param("version")));
  r.post("/:name/:version/yank", (c) => handleYank(c, c.req.param("name"), c.req.param("version"), true));
  r.post("/:name/:version/unyank", (c) => handleYank(c, c.req.param("name"), c.req.param("version"), false));
  return r;
}
