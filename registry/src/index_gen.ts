import { eq } from "drizzle-orm";
import { createDb, versions } from "./schema.js";
import { compareSemVer, parseSemVer } from "./semver.js";
import type { Env } from "./types.js";
import { HttpError } from "./types.js";

export function sparseIndexKey(name: string): string {
  if (name.length === 1) {
    return `index/1/${name}`;
  }
  if (name.length === 2) {
    return `index/2/${name}`;
  }
  if (name.length === 3) {
    return `index/3/${name.charAt(0)}/${name}`;
  }
  return `index/${name.slice(0, 2)}/${name.slice(2, 4)}/${name}`;
}

export function archiveKey(name: string, version: string, archiveSha256: string): string {
  return `archives/${name}/${version}/${archiveSha256}.tar.gz`;
}

export interface IndexVersionRow {
  package_name: string;
  version: string;
  archive_sha256: string;
  tree_blake3: string;
  deps_json: string;
  features_json: string;
  yanked: number;
  published_at: string;
}

export function buildSparseIndexNdjson(pkgName: string, rows: readonly IndexVersionRow[]): string {
  const sorted = [...rows].sort((a, b) => {
    const sa = parseSemVer(a.version);
    const sb = parseSemVer(b.version);
    if (sa && sb) {
      return compareSemVer(sa, sb);
    }
    return a.version < b.version ? -1 : a.version > b.version ? 1 : 0;
  });

  const lines: string[] = [];
  for (const r of sorted) {
    const lineObj = {
      name: pkgName,
      vers: r.version,
      deps: JSON.parse(r.deps_json) as unknown,
      cksum: r.archive_sha256,
      tree_blake3: r.tree_blake3,
      features: JSON.parse(r.features_json) as unknown,
      yanked: r.yanked === 1,
      published_at: r.published_at,
    };
    lines.push(JSON.stringify(lineObj));
  }
  return lines.length === 0 ? "" : `${lines.join("\n")}\n`;
}

async function purgeEdgeUrl(env: Env, url: string): Promise<void> {
  if (!env.CF_CACHE_PURGE_TOKEN || !env.CF_ZONE_ID) {
    return;
  }
  try {
    await fetch(
      `https://api.cloudflare.com/client/v4/zones/${encodeURIComponent(env.CF_ZONE_ID)}/purge_cache`,
      {
        method: "POST",
        headers: {
          authorization: `Bearer ${env.CF_CACHE_PURGE_TOKEN}`,
          "content-type": "application/json",
        },
        body: JSON.stringify({ files: [url] }),
      },
    );
  } catch {
    // Best-effort edge purge: TTL=60s bounds stale reads even on purge failure.
  }
}

function buildConfigPayload(env: Env): string {
  const staticBase = env.STATIC_BASE_URL.replace(/\/+$/, "");
  const apiBase = env.API_BASE_URL.replace(/\/+$/, "");
  return JSON.stringify(
    {
      dl: `${staticBase}/archives`,
      api: `${apiBase}/api/v1`,
      index: `${staticBase}/index`,
    },
    null,
    2,
  );
}

/** Serves registry discovery metadata (`dl`, `api`, `index`) from R2 or computed env defaults. */
export async function handleConfigJson(env: Env): Promise<Response> {
  const cached = await env.STATIC_BUCKET.get("config.json");
  const body = cached !== null ? await cached.text() : buildConfigPayload(env);
  if (cached === null) {
    await ensureConfigJson(env);
  }
  return new Response(body, {
    status: 200,
    headers: {
      "content-type": "application/json; charset=utf-8",
      "cache-control": "public, max-age=300",
      "x-content-type-options": "nosniff",
    },
  });
}

export async function ensureConfigJson(env: Env): Promise<void> {
  const existing = await env.STATIC_BUCKET.head("config.json");
  if (existing !== null) {
    return;
  }
  const payload = buildConfigPayload(env);
  try {
    const putRes = await env.STATIC_BUCKET.put("config.json", payload, {
      httpMetadata: {
        contentType: "application/json; charset=utf-8",
        cacheControl: "public, max-age=300",
      },
      onlyIf: { etagDoesNotMatch: "*" },
    });
    if (putRes !== null) {
      return;
    }
  } catch (err) {
    if ((await env.STATIC_BUCKET.head("config.json")) !== null) {
      return;
    }
    throw err;
  }
  if ((await env.STATIC_BUCKET.head("config.json")) === null) {
    throw new HttpError(500, "index_error", "Failed to initialize registry config.json");
  }
}

/**
 * Re-reads `versions` from D1 and updates R2 sparse index using optimistic CAS
 * (`head()` -> `etagMatches`, or `etagDoesNotMatch: "*"` on initial creation) so concurrent
 * publishes/yanks never overwrite one another's index lines.
 */
export async function writeSparseIndexCas(env: Env, pkgName: string): Promise<void> {
  await ensureConfigJson(env);
  const key = sparseIndexKey(pkgName);
  const maxAttempts = 5;

  const db = createDb(env.DB);

  for (let attempt = 0; attempt < maxAttempts; attempt++) {
    const headObj = await env.STATIC_BUCKET.head(key);
    const rows = await db
      .select({
        package_name: versions.packageName,
        version: versions.version,
        archive_sha256: versions.archiveSha256,
        tree_blake3: versions.treeBlake3,
        deps_json: versions.depsJson,
        features_json: versions.featuresJson,
        yanked: versions.yanked,
        published_at: versions.publishedAt,
      })
      .from(versions)
      .where(eq(versions.packageName, pkgName))
      .all();

    const ndjson = buildSparseIndexNdjson(pkgName, rows);
    const putOptions: R2PutOptions = {
      httpMetadata: {
        contentType: "application/x-ndjson; charset=utf-8",
        cacheControl: "public, max-age=60, stale-while-revalidate=300",
      },
      onlyIf: headObj !== null ? { etagMatches: headObj.etag } : { etagDoesNotMatch: "*" },
    };

    try {
      const wrote = await env.STATIC_BUCKET.put(key, ndjson, putOptions);
      if (wrote !== null) {
        const staticBase = env.STATIC_BASE_URL.replace(/\/+$/, "");
        await purgeEdgeUrl(env, `${staticBase}/${key}`);
        return;
      }
    } catch {
      // Retry CAS conflict (R2 precondition failure may either return null or throw 412).
    }
  }

  throw new HttpError(503, "index_conflict", "Concurrent sparse index update conflict; retry request");
}
