export interface RateLimitBinding {
  limit(options: { key: string }): Promise<{ success: boolean }>;
}

export interface Env {
  DB: D1Database;
  STATIC_BUCKET: R2Bucket;
  STATIC_BASE_URL: string;
  API_BASE_URL: string;
  GITHUB_CLIENT_ID?: string;
  GITHUB_CLIENT_SECRET?: string;
  SESSION_SECRET?: string;
  CF_CACHE_PURGE_TOKEN?: string;
  CF_ZONE_ID?: string;
  TRUSTED_PUBLISHING_ENABLED?: string;
  ASSETS?: Fetcher | undefined;
  RL_PUBLIC?: RateLimitBinding | undefined;
  RL_AUTH?: RateLimitBinding | undefined;
  RL_PUBLISH?: RateLimitBinding | undefined;
}

export type AppEnv = {
  Bindings: Env;
};

export class HttpError extends Error {
  readonly status: number;
  readonly code: string;
  readonly headers: Record<string, string>;

  constructor(
    status: number,
    code: string,
    message: string,
    headers: Record<string, string> = {},
  ) {
    super(message);
    this.status = status;
    this.code = code;
    this.headers = headers;
  }
}

export function jsonResponse(
  body: unknown,
  status = 200,
  extraHeaders: Record<string, string> = {},
): Response {
  const headers = new Headers({
    "content-type": "application/json; charset=utf-8",
    "x-content-type-options": "nosniff",
    "cache-control": "no-store",
    ...extraHeaders,
  });
  return new Response(JSON.stringify(body), { status, headers });
}

export function htmlResponse(
  html: string,
  status = 200,
  extraHeaders: Record<string, string> = {},
): Response {
  const headers = new Headers({
    "content-type": "text/html; charset=utf-8",
    "x-content-type-options": "nosniff",
    "x-frame-options": "DENY",
    "content-security-policy": "default-src 'none'; style-src 'unsafe-inline'; base-uri 'none'; form-action 'self'",
    "cache-control": "no-store",
    ...extraHeaders,
  });
  return new Response(html, { status, headers });
}

export async function readBodyBounded(request: Request, maxBytes: number): Promise<Uint8Array> {
  const cl = request.headers.get("content-length");
  if (cl !== null) {
    const parsed = Number(cl);
    if (!Number.isFinite(parsed) || parsed < 0) {
      throw new HttpError(400, "invalid_request", "Invalid Content-Length header");
    }
    if (parsed > maxBytes) {
      throw new HttpError(413, "payload_too_large", `Request body exceeds ${maxBytes} byte limit`);
    }
  }
  if (!request.body) {
    return new Uint8Array(0);
  }
  const reader = request.body.getReader();
  const chunks: Uint8Array[] = [];
  let total = 0;
  while (true) {
    const { done, value } = await reader.read();
    if (done) {
      break;
    }
    if (!value) {
      continue;
    }
    total += value.byteLength;
    if (total > maxBytes) {
      await reader.cancel();
      throw new HttpError(413, "payload_too_large", `Request body exceeds ${maxBytes} byte limit`);
    }
    chunks.push(value);
  }
  const out = new Uint8Array(total);
  let offset = 0;
  for (const chunk of chunks) {
    out.set(chunk, offset);
    offset += chunk.byteLength;
  }
  return out;
}

export async function parseJsonBodyBounded<T>(request: Request, maxBytes = 64 * 1024): Promise<T> {
  const raw = await readBodyBounded(request, maxBytes);
  if (raw.byteLength === 0) {
    throw new HttpError(400, "invalid_request", "Expected non-empty JSON request body");
  }
  try {
    return JSON.parse(new TextDecoder("utf-8", { fatal: true }).decode(raw)) as T;
  } catch {
    throw new HttpError(400, "invalid_request", "Malformed JSON request body");
  }
}

export function clientIp(request: Request): string {
  return (
    request.headers.get("cf-connecting-ip") ??
    request.headers.get("x-forwarded-for")?.split(",")[0]?.trim() ??
    "127.0.0.1"
  );
}

export function escapeHtml(s: string): string {
  return s
    .replace(/&/g, "&amp;")
    .replace(/</g, "&lt;")
    .replace(/>/g, "&gt;")
    .replace(/"/g, "&quot;")
    .replace(/'/g, "&#39;");
}

export async function computeWeakEtag(body: string | Uint8Array): Promise<string> {
  const raw = typeof body === "string" ? new TextEncoder().encode(body) : body;
  const buf = new Uint8Array(raw.byteLength);
  buf.set(raw);
  const digest = await crypto.subtle.digest("SHA-256", buf);
  const bytes = new Uint8Array(digest);
  let hex = "";
  for (let i = 0; i < 8; i++) {
    hex += bytes[i]!.toString(16).padStart(2, "0");
  }
  return `"${hex}"`;
}

export function matchesIfNoneMatch(request: Request, etag: string): boolean {
  const header = request.headers.get("if-none-match");
  if (!header) {
    return false;
  }
  const normalizedTarget = etag.trim().replace(/^W\//, "");
  for (const part of header.split(",")) {
    const candidate = part.trim();
    if (candidate === "*") {
      return true;
    }
    if (candidate.replace(/^W\//, "") === normalizedTarget) {
      return true;
    }
  }
  return false;
}
