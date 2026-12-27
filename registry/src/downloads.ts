import { and, eq, inArray, sql } from "drizzle-orm";
import type { RegistryDb } from "./schema.js";
import { downloadBuckets, packages, versions } from "./schema.js";
import { canonicalPackageName } from "./validate.js";

export type DownloadsStatus = "available" | "unavailable";

export interface ArchiveAccessLogRecord {
  timestamp: string;
  method: string;
  status: number;
  path: string;
  bytes_sent?: number;
  full_response?: boolean;
  range_header?: string | null;
  is_probe?: boolean;
}

export interface ImportedBucketRow {
  bucket_date: string;
  package_name: string;
  version: string;
  download_count: number;
}

export interface ImportDownloadBucketsResult {
  accepted: number;
  excluded: number;
  replaced_dates: string[];
  buckets_written: number;
  buckets: ImportedBucketRow[];
}

const ARCHIVE_PATH_RE =
  /^\/archives\/([a-z][a-z0-9_-]*)\/([0-9A-Za-z._-]+)\/([a-f0-9]{64})\.tar\.gz$/;

function parseUtcBucketDate(timestamp: string): string | null {
  const ms = Date.parse(timestamp);
  if (!Number.isFinite(ms)) return null;
  return new Date(ms).toISOString().slice(0, 10);
}

/**
 * Idempotent UTC daily aggregate importer for direct static archive access logs.
 *
 * - Counts only final HTTP 200 full GET archive responses for known canonical package+version.
 * - Excludes redirects (302/301), HEAD, 304, 206 partial/range, failures, index/docs/probes.
 * - Replaces complete UTC day buckets atomically so late data overwrites prior day totals.
 * - Stores zero raw client identifiers (no IP, user-agent, cookie, or request ID).
 */
export async function importDownloadBuckets(
  db: RegistryDb,
  records: readonly ArchiveAccessLogRecord[],
  options: { source?: string; replaceDates?: readonly string[]; nowIso?: string } = {},
): Promise<ImportDownloadBucketsResult> {
  const source = options.source ?? "edge_log";
  const nowIso = options.nowIso ?? new Date().toISOString();

  // First pass: parse candidate records without storing any client identifiers.
  interface CandidateHit {
    bucketDate: string;
    rawName: string;
    canonicalName: string;
    version: string;
    sha256: string;
  }

  const candidates: CandidateHit[] = [];
  let excluded = 0;

  for (const rec of records) {
    if (
      rec.method.toUpperCase() !== "GET" ||
      rec.status !== 200 ||
      rec.full_response === false ||
      rec.is_probe === true ||
      (typeof rec.range_header === "string" && rec.range_header.trim().length > 0)
    ) {
      excluded++;
      continue;
    }

    const bucketDate = parseUtcBucketDate(rec.timestamp);
    if (!bucketDate) {
      excluded++;
      continue;
    }

    const pathname = rec.path.split("?")[0] ?? "";
    const match = ARCHIVE_PATH_RE.exec(pathname);
    if (!match) {
      excluded++;
      continue;
    }

    const rawName = match[1]!;
    const version = match[2]!;
    const sha256 = match[3]!.toLowerCase();
    candidates.push({
      bucketDate,
      rawName,
      canonicalName: canonicalPackageName(rawName),
      version,
      sha256,
    });
  }

  // Resolve known canonical packages and their published versions + checksums.
  const uniqueCanonicals = [...new Set(candidates.map((c) => c.canonicalName))];
  const knownVersions = new Map<string, { packageName: string; archiveSha256: string }>();
  const CHUNK_SIZE = 90;

  for (let i = 0; i < uniqueCanonicals.length; i += CHUNK_SIZE) {
    const chunk = uniqueCanonicals.slice(i, i + CHUNK_SIZE);
    const rows = await db
      .select({
        canonicalName: packages.canonicalName,
        packageName: versions.packageName,
        version: versions.version,
        archiveSha256: versions.archiveSha256,
      })
      .from(versions)
      .innerJoin(packages, eq(packages.name, versions.packageName))
      .where(inArray(packages.canonicalName, chunk))
      .all();

    for (const row of rows) {
      knownVersions.set(`${row.canonicalName}\0${row.version}`, {
        packageName: row.packageName,
        archiveSha256: row.archiveSha256.toLowerCase(),
      });
    }
  }

  // Aggregate accepted counts by (bucket_date, package_name, version).
  const counts = new Map<string, ImportedBucketRow>();
  const touchedDates = new Set<string>(
    (options.replaceDates ?? []).filter((d) => /^\d{4}-\d{2}-\d{2}$/.test(d)),
  );
  let accepted = 0;

  for (const hit of candidates) {
    const known = knownVersions.get(`${hit.canonicalName}\0${hit.version}`);
    if (!known || known.archiveSha256 !== hit.sha256) {
      excluded++;
      continue;
    }
    accepted++;
    touchedDates.add(hit.bucketDate);
    const key = `${hit.bucketDate}\0${known.packageName}\0${hit.version}`;
    const existing = counts.get(key);
    if (existing) {
      existing.download_count += 1;
    } else {
      counts.set(key, {
        bucket_date: hit.bucketDate,
        package_name: known.packageName,
        version: hit.version,
        download_count: 1,
      });
    }
  }

  const replacedDates = [...touchedDates].sort();
  const buckets = [...counts.values()].sort((a, b) =>
    a.bucket_date !== b.bucket_date
      ? a.bucket_date < b.bucket_date
        ? -1
        : 1
      : a.package_name !== b.package_name
        ? a.package_name < b.package_name
          ? -1
          : 1
        : a.version < b.version
          ? -1
          : a.version > b.version
            ? 1
            : 0,
  );

  if (replacedDates.length > 0) {
    const statements = [
      ...replacedDates.map((d) => db.delete(downloadBuckets).where(eq(downloadBuckets.bucketDate, d))),
      ...buckets.map((b) =>
        db.insert(downloadBuckets).values({
          bucketDate: b.bucket_date,
          packageName: b.package_name,
          version: b.version,
          downloadCount: b.download_count,
          source,
          importedAt: nowIso,
        }),
      ),
    ];
    // Execute atomically as a batch.
    await db.batch(statements as [typeof statements[0], ...typeof statements[0][]]);
  }

  return {
    accepted,
    excluded,
    replaced_dates: replacedDates,
    buckets_written: buckets.length,
    buckets,
  };
}

export interface DownloadSummary {
  downloads_status: DownloadsStatus;
  downloads_total: number | null;
  bucket_days: number;
}

/**
 * Returns verified daily-bucket download status for a package (or exact package+version).
 * Defaults to `"unavailable"` when no verified daily buckets exist.
 */
export async function getDownloadSummary(
  db: RegistryDb,
  packageName: string,
  version?: string,
): Promise<DownloadSummary> {
  const whereClause =
    version !== undefined
      ? and(eq(downloadBuckets.packageName, packageName), eq(downloadBuckets.version, version))
      : eq(downloadBuckets.packageName, packageName);

  const row = await db
    .select({
      bucket_days: sql<number>`COUNT(DISTINCT ${downloadBuckets.bucketDate})`,
      total: sql<number | null>`SUM(${downloadBuckets.downloadCount})`,
    })
    .from(downloadBuckets)
    .where(whereClause)
    .get();

  const days = Number(row?.bucket_days ?? 0);
  if (days === 0 || row?.total === null || row?.total === undefined) {
    return { downloads_status: "unavailable", downloads_total: null, bucket_days: 0 };
  }
  return {
    downloads_status: "available",
    downloads_total: Number(row.total),
    bucket_days: days,
  };
}

/** Batch lookup of verified download totals per package name (chunked <= 90 binds). */
export async function getPackageDownloadTotalsMap(
  db: RegistryDb,
  packageNames: readonly string[],
): Promise<Map<string, number>> {
  const out = new Map<string, number>();
  if (packageNames.length === 0) return out;
  const CHUNK_SIZE = 90;
  for (let i = 0; i < packageNames.length; i += CHUNK_SIZE) {
    const chunk = packageNames.slice(i, i + CHUNK_SIZE);
    const rows = await db
      .select({
        packageName: downloadBuckets.packageName,
        total: sql<number>`SUM(${downloadBuckets.downloadCount})`,
      })
      .from(downloadBuckets)
      .where(inArray(downloadBuckets.packageName, chunk))
      .groupBy(downloadBuckets.packageName)
      .all();
    for (const row of rows) {
      out.set(row.packageName, Number(row.total ?? 0));
    }
  }
  return out;
}

/** Lookup of verified daily-bucket download totals per version for a single package. */
export async function getVersionDownloadTotalsMap(
  db: RegistryDb,
  packageName: string,
): Promise<Map<string, number>> {
  const out = new Map<string, number>();
  const rows = await db
    .select({
      version: downloadBuckets.version,
      total: sql<number>`SUM(${downloadBuckets.downloadCount})`,
    })
    .from(downloadBuckets)
    .where(eq(downloadBuckets.packageName, packageName))
    .groupBy(downloadBuckets.version)
    .all();
  for (const row of rows) {
    out.set(row.version, Number(row.total ?? 0));
  }
  return out;
}
