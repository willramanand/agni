import { eq, lte, sql } from "drizzle-orm";
import type { RegistryDb } from "./schema.js";
import { auditLog, deviceFlows, oauthCodes, oauthStates, oidcNonces, rateLimits } from "./schema.js";
import type { RateLimitBinding } from "./types.js";
import { HttpError } from "./types.js";

const STALE_RATE_LIMIT_SECS = 48 * 3600;

export async function enforceRateLimit(
  db: RegistryDb,
  bucketKey: string,
  windowSecs: number,
  maxRequests: number,
  binding?: RateLimitBinding | undefined,
): Promise<void> {
  const nowSec = Math.floor(Date.now() / 1000);
  const windowStart = Math.floor(nowSec / windowSecs) * windowSecs;
  const retryAfter = Math.max(1, windowStart + windowSecs - nowSec);

  if (binding) {
    const { success } = await binding.limit({ key: bucketKey });
    if (!success) {
      throw new HttpError(
        429,
        "rate_limited",
        `Rate limit exceeded; retry after ${retryAfter}s`,
        { "retry-after": String(retryAfter) },
      );
    }
    if (windowSecs <= 60) {
      return;
    }
  }

  // SELECT first so already-exhausted buckets reject without incurring a D1 write.
  const existing = await db
    .select({ windowStart: rateLimits.windowStart, count: rateLimits.count })
    .from(rateLimits)
    .where(eq(rateLimits.bucketKey, bucketKey))
    .get();

  if (existing && existing.windowStart === windowStart && existing.count >= maxRequests) {
    throw new HttpError(
      429,
      "rate_limited",
      `Rate limit exceeded; retry after ${retryAfter}s`,
      { "retry-after": String(retryAfter) },
    );
  }

  const updated = await db
    .insert(rateLimits)
    .values({ bucketKey, windowStart, count: 1 })
    .onConflictDoUpdate({
      target: rateLimits.bucketKey,
      set: {
        count: sql`CASE WHEN ${rateLimits.windowStart} = excluded.window_start THEN ${rateLimits.count} + 1 ELSE 1 END`,
        windowStart: sql`excluded.window_start`,
      },
    })
    .returning({ count: rateLimits.count })
    .get();

  if (updated && updated.count > maxRequests) {
    throw new HttpError(
      429,
      "rate_limited",
      `Rate limit exceeded; retry after ${retryAfter}s`,
      { "retry-after": String(retryAfter) },
    );
  }
}

export async function pruneExpiredState(
  db: RegistryDb,
  nowSec = Math.floor(Date.now() / 1000),
): Promise<{
  deletedStates: number;
  deletedCodes: number;
  deletedFlows: number;
  deletedLimits: number;
  deletedNonces: number;
}> {
  const staleLimitCutoff = nowSec - STALE_RATE_LIMIT_SECS;
  const [statesRes, codesRes, flowsRes, limitsRes, noncesRes] = await Promise.all([
    db.delete(oauthStates).where(lte(oauthStates.expiresAt, nowSec)).run(),
    db.delete(oauthCodes).where(lte(oauthCodes.expiresAt, nowSec)).run(),
    db.delete(deviceFlows).where(lte(deviceFlows.expiresAt, nowSec)).run(),
    db.delete(rateLimits).where(lte(rateLimits.windowStart, staleLimitCutoff)).run(),
    db.delete(oidcNonces).where(lte(oidcNonces.expiresAt, nowSec)).run(),
  ]);
  return {
    deletedStates: statesRes.meta.changes ?? 0,
    deletedCodes: codesRes.meta.changes ?? 0,
    deletedFlows: flowsRes.meta.changes ?? 0,
    deletedLimits: limitsRes.meta.changes ?? 0,
    deletedNonces: noncesRes.meta.changes ?? 0,
  };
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
