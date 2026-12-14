import { eq, sql } from "drizzle-orm";
import type { RegistryDb } from "./schema.js";
import { auditLog, rateLimits } from "./schema.js";
import { HttpError } from "./types.js";

export async function enforceRateLimit(
  db: RegistryDb,
  bucketKey: string,
  windowSecs: number,
  maxRequests: number,
): Promise<void> {
  const nowSec = Math.floor(Date.now() / 1000);
  const windowStart = Math.floor(nowSec / windowSecs) * windowSecs;

  await db
    .insert(rateLimits)
    .values({ bucketKey, windowStart, count: 1 })
    .onConflictDoUpdate({
      target: rateLimits.bucketKey,
      set: {
        count: sql`CASE WHEN ${rateLimits.windowStart} = excluded.window_start THEN ${rateLimits.count} + 1 ELSE 1 END`,
        windowStart: sql`excluded.window_start`,
      },
    });

  const row = await db
    .select({ count: rateLimits.count })
    .from(rateLimits)
    .where(eq(rateLimits.bucketKey, bucketKey))
    .get();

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

export function auditLogInsert(db: RegistryDb, entry: AuditEntry) {
  return db.insert(auditLog).values({
    actorUserId: entry.actorUserId ?? null,
    tokenId: entry.tokenId ?? null,
    action: entry.action,
    packageName: entry.packageName ?? null,
    version: entry.version ?? null,
    detailJson: JSON.stringify(entry.detail ?? {}),
    ipHash: entry.ipHash ?? "",
    createdAt: new Date().toISOString(),
  });
}
