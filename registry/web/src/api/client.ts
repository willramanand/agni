export class ApiError extends Error {
  readonly status: number;
  readonly code: string;

  constructor(status: number, code: string, message: string) {
    super(message);
    this.status = status;
    this.code = code;
  }
}

let inMemoryCsrf: string | null = null;

export function setCsrfToken(token: string | null): void {
  inMemoryCsrf = token;
}

export function readCsrfCookie(): string | null {
  if (typeof document === "undefined") {
    return inMemoryCsrf;
  }
  const cookies = document.cookie.split(";");
  for (const part of cookies) {
    const eq = part.indexOf("=");
    if (eq <= 0) continue;
    const key = part.slice(0, eq).trim();
    if (key === "clynx_csrf") {
      return decodeURIComponent(part.slice(eq + 1).trim());
    }
  }
  return inMemoryCsrf;
}

export async function apiFetch<T>(
  path: string,
  init: RequestInit = {},
): Promise<T> {
  const method = (init.method ?? "GET").toUpperCase();
  const headers = new Headers(init.headers);
  if (init.body !== undefined && !headers.has("content-type")) {
    headers.set("content-type", "application/json");
  }
  if (method !== "GET" && method !== "HEAD" && method !== "OPTIONS") {
    const csrf = readCsrfCookie();
    if (csrf && !headers.has("x-csrf-token")) {
      headers.set("x-csrf-token", csrf);
    }
  }

  const resp = await fetch(path, {
    ...init,
    credentials: "same-origin",
    headers,
  });

  const text = await resp.text();
  let parsed: unknown = null;
  if (text.length > 0) {
    try {
      parsed = JSON.parse(text);
    } catch {
      parsed = null;
    }
  }

  if (!resp.ok) {
    const errObj =
      parsed && typeof parsed === "object"
        ? (parsed as { error?: unknown; message?: unknown })
        : {};
    const code = typeof errObj.error === "string" ? errObj.error : `http_${resp.status}`;
    const message =
      typeof errObj.message === "string"
        ? errObj.message
        : `Request failed with status ${resp.status}`;
    throw new ApiError(resp.status, code, message);
  }

  return parsed as T;
}
