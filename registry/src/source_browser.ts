import { and, eq } from "drizzle-orm";
import type { Context } from "hono";
import type { TreeFileEntry } from "./blake3.js";
import { sha256TextHex } from "./blake3.js";
import { archiveKey } from "./index_gen.js";
import { enforceRateLimit } from "./rate_limit.js";
import { createDb, versions } from "./schema.js";
import { gunzipBounded, parseAndValidateTar } from "./tar.js";
import type { AppEnv, Env } from "./types.js";
import { clientIp, HttpError, jsonResponse } from "./types.js";
import { validatePackageName, validateVersionString } from "./validate.js";

const IMMUTABLE_CACHE_HEADERS = {
  "cache-control": "public, max-age=31536000, immutable",
};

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

export const MAX_SOURCE_TEXT_BYTES = 256 * 1024;

function isBinaryContent(bytes: Uint8Array): boolean {
  for (let i = 0; i < bytes.byteLength; i++) {
    if (bytes[i] === 0) {
      return true;
    }
  }
  try {
    new TextDecoder("utf-8", { fatal: true }).decode(bytes);
    return false;
  } catch {
    return true;
  }
}

function decodeTextCapped(bytes: Uint8Array, maxBytes: number): { content: string; truncated: boolean } {
  if (bytes.byteLength <= maxBytes) {
    return {
      content: new TextDecoder("utf-8", { fatal: true }).decode(bytes),
      truncated: false,
    };
  }
  let end = maxBytes;
  // Back off from UTF-8 continuation bytes so we never cut a multibyte codepoint in half.
  while (end > 0 && (bytes[end]! & 0xc0) === 0x80) {
    end--;
  }
  return {
    content: new TextDecoder("utf-8", { fatal: true }).decode(bytes.subarray(0, end)),
    truncated: true,
  };
}

function validateSourceFilePath(rawSubpath: string): string {
  if (rawSubpath.length === 0 || rawSubpath.length > 512) {
    throw new HttpError(400, "invalid_path", "Source file path must be 1..512 characters");
  }
  if (rawSubpath.startsWith("/") || rawSubpath.endsWith("/")) {
    throw new HttpError(400, "invalid_path", "Absolute or trailing-slash source paths are forbidden");
  }
  let decoded: string;
  try {
    decoded = decodeURIComponent(rawSubpath);
  } catch {
    throw new HttpError(400, "invalid_path", "Malformed percent-encoding in source file path");
  }
  if (decoded.startsWith("/") || decoded.endsWith("/")) {
    throw new HttpError(400, "invalid_path", "Absolute or trailing-slash source paths are forbidden");
  }
  for (let i = 0; i < decoded.length; i++) {
    const code = decoded.charCodeAt(i);
    if (code <= 0x1f || code === 0x7f || code === 0x5c /* \ */) {
      throw new HttpError(400, "invalid_path", "Source path contains forbidden control or backslash characters");
    }
  }
  const segments = decoded.split("/");
  for (const seg of segments) {
    if (seg.length === 0 || seg === "." || seg === "..") {
      throw new HttpError(400, "invalid_path", "Path traversal segments are forbidden");
    }
  }
  return segments.join("/");
}

async function loadArchiveEntries(
  env: Env,
  name: string,
  version: string,
): Promise<{ archiveSha256: string; files: TreeFileEntry[] }> {
  const db = createDb(env.DB);
  const ver = await db
    .select({ archiveSha256: versions.archiveSha256 })
    .from(versions)
    .where(and(eq(versions.packageName, name), eq(versions.version, version)))
    .get();
  if (!ver) {
    throw new HttpError(404, "not_found", `Version '${name}@${version}' not found`);
  }

  const key = archiveKey(name, version, ver.archiveSha256);
  const obj = await env.STATIC_BUCKET.get(key);
  if (!obj) {
    throw new HttpError(404, "not_found", `Archive for '${name}@${version}' not found`);
  }
  const compressed = new Uint8Array(await obj.arrayBuffer());
  const tarBytes = await gunzipBounded(compressed);
  const files = parseAndValidateTar(tarBytes);
  files.sort((a, b) => (a.path < b.path ? -1 : a.path > b.path ? 1 : 0));
  return { archiveSha256: ver.archiveSha256, files };
}

export async function handleSourceList(
  c: Context<AppEnv>,
  rawName: string,
  rawVersion: string,
): Promise<Response> {
  const { name } = validatePackageName(rawName);
  const version = validateVersionString(rawVersion);
  const db = createDb(c.env.DB);
  const ipHash = sha256TextHex(clientIp(c.req.raw)).slice(0, 16);
  await enforceRateLimit(db, `src:${ipHash}`, 60, 120, c.env.RL_PUBLIC);

  const apiBase = c.env.API_BASE_URL.replace(/\/+$/, "");
  const cache = getDefaultCache();
  const cacheKey = new Request(
    `${apiBase}/api/v1/packages/${encodeURIComponent(name)}/versions/${encodeURIComponent(version)}/source`,
    { method: "GET" },
  );
  if (cache) {
    const cached = await cache.match(cacheKey).catch(() => undefined);
    if (cached) {
      return cached;
    }
  }

  const { archiveSha256, files } = await loadArchiveEntries(c.env, name, version);

  const summary = files.map((f) => ({
    path: f.path,
    size_bytes: f.bytes.byteLength,
    is_binary: isBinaryContent(f.bytes),
  }));

  const resp = jsonResponse(
    {
      package_name: name,
      version,
      archive_sha256: archiveSha256,
      files: summary,
    },
    200,
    IMMUTABLE_CACHE_HEADERS,
  );
  if (cache) {
    await scheduleBackground(c, cache.put(cacheKey, resp.clone()));
  }
  return resp;
}

export async function handleSourceFile(
  c: Context<AppEnv>,
  rawName: string,
  rawVersion: string,
): Promise<Response> {
  const { name } = validatePackageName(rawName);
  const version = validateVersionString(rawVersion);

  // Extract raw subpath using anchored route prefix (safe even when package name is "source").
  const pathname = new URL(c.req.raw.url).pathname;
  const routeMatch = /^\/api\/v1\/packages\/[^/]+\/versions\/[^/]+\/source\/(.*)$/.exec(pathname);
  const rawSubpath = routeMatch ? routeMatch[1]! : "";
  const cleanPath = validateSourceFilePath(rawSubpath);

  const db = createDb(c.env.DB);
  const ipHash = sha256TextHex(clientIp(c.req.raw)).slice(0, 16);
  await enforceRateLimit(db, `src:${ipHash}`, 60, 120, c.env.RL_PUBLIC);

  const apiBase = c.env.API_BASE_URL.replace(/\/+$/, "");
  const encodedPath = cleanPath.split("/").map(encodeURIComponent).join("/");
  const cache = getDefaultCache();
  const cacheKey = new Request(
    `${apiBase}/api/v1/packages/${encodeURIComponent(name)}/versions/${encodeURIComponent(version)}/source/${encodedPath}`,
    { method: "GET" },
  );
  if (cache) {
    const cached = await cache.match(cacheKey).catch(() => undefined);
    if (cached) {
      return cached;
    }
  }

  const { files } = await loadArchiveEntries(c.env, name, version);
  const match = files.find((f) => f.path === cleanPath);
  if (!match) {
    throw new HttpError(404, "not_found", `File '${cleanPath}' not found in '${name}@${version}'`);
  }

  const sizeBytes = match.bytes.byteLength;
  let resp: Response;
  if (isBinaryContent(match.bytes)) {
    resp = jsonResponse(
      {
        path: match.path,
        size_bytes: sizeBytes,
        is_binary: true,
        content: null,
        truncated: false,
      },
      200,
      IMMUTABLE_CACHE_HEADERS,
    );
  } else {
    const { content, truncated } = decodeTextCapped(match.bytes, MAX_SOURCE_TEXT_BYTES);
    resp = jsonResponse(
      {
        path: match.path,
        size_bytes: sizeBytes,
        is_binary: false,
        content,
        truncated,
      },
      200,
      IMMUTABLE_CACHE_HEADERS,
    );
  }
  if (cache) {
    await scheduleBackground(c, cache.put(cacheKey, resp.clone()));
  }
  return resp;
}
