import { HttpError } from "./types.js";

export async function enforceRateLimit(
  db: D1Database,
  bucketKey: string,
  windowSecs: number,
  maxRequests: number,
): Promise<void> {
  const nowSec = Math.floor(Date.now() / 1000);
  const windowStart = Math.floor(nowSec / windowSecs) * windowSecs;

  await db
    .prepare(
      `INSERT INTO rate_limits (bucket_key, window_start, count)
       VALUES (?1, ?2, 1)
       ON CONFLICT(bucket_key) DO UPDATE SET
         count = CASE WHEN rate_limits.window_start = excluded.window_start THEN rate_limits.count + 1 ELSE 1 END,
         window_start = excluded.window_start`,
    )
    .bind(bucketKey, windowStart)
    .run();

  const row = await db
    .prepare("SELECT count FROM rate_limits WHERE bucket_key = ?1")
    .bind(bucketKey)
    .first<{ count: number }>();

  if (row && row.count > maxRequests) {
    const retryAfter = Math.max(1, windowStart + windowSecs - nowSec);
    throw new HttpError(
      429,
      "rate_limited",
      `Rate limit exceeded; retry after ${retryAfter}s`,
      { "retry-after": String(retryAfter) },
    );
  }
}

export interface AuditEntry {
  actorUserId?: number | null;
  tokenId?: number | null;
  action: string;
  packageName?: string | null;
  version?: string | null;
  detail?: Record<string, unknown>;
  ipHash?: string;
}

export function auditLogStatement(db: D1Database, entry: AuditEntry): D1PreparedStatement {
  return db
    .prepare(
      `INSERT INTO audit_log (actor_user_id, token_id, action, package_name, version, detail_json, ip_hash, created_at)
       VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8)`,
    )
    .bind(
      entry.actorUserId ?? null,
      entry.tokenId ?? null,
      entry.action,
      entry.packageName ?? null,
      entry.version ?? null,
      JSON.stringify(entry.detail ?? {}),
      entry.ipHash ?? "",
      new Date().toISOString(),
    );
}
