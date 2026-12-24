const CONTROL_CHAR_RE = /[\u0000-\u001f\u007f]/;

const EXACT_ROUTES = new Set<string>([
  "/",
  "/install",
  "/tour",
  "/docs",
  "/manual",
  "/std",
  "/errors",
  "/ecosystem",
  "/examples",
  "/releases",
  "/support",
  "/learn",
  "/play",
  "/why",
]);

const SINGLE_SEGMENT_PREFIXES = [
  "/tour/",
  "/docs/",
  "/manual/",
  "/errors/",
  "/ecosystem/",
  "/examples/",
  "/releases/",
];

const MULTI_SEGMENT_PREFIXES = ["/std/", "/v/"];

export function normalizePathname(pathname: string): string {
  if (!pathname || pathname === "/") return "/";
  const trimmed = pathname.endsWith("/") ? pathname.slice(0, -1) : pathname;
  return trimmed || "/";
}

export function isValidSegment(seg: string): boolean {
  if (!seg || CONTROL_CHAR_RE.test(seg)) return false;
  let decoded: string;
  try {
    decoded = decodeURIComponent(seg);
  } catch {
    return false;
  }
  if (!decoded || CONTROL_CHAR_RE.test(decoded)) return false;
  if (decoded === "." || decoded === "..") return false;
  if (decoded.includes("/") || decoded.includes("\\")) return false;
  return true;
}

export function sanitizeInternalSubPath(rawSplat: string | undefined): string {
  if (!rawSplat || typeof rawSplat !== "string") return "/";
  if (CONTROL_CHAR_RE.test(rawSplat) || rawSplat.includes("\\") || rawSplat.includes("//")) {
    return "/";
  }
  if (rawSplat.startsWith("/")) return "/";
  const parts = rawSplat.replace(/\/+$/, "").split("/");
  if (parts.length === 0) return "/";
  const safeParts: string[] = [];
  for (const part of parts) {
    if (!isValidSegment(part)) return "/";
    safeParts.push(encodeURIComponent(decodeURIComponent(part)));
  }
  return `/${safeParts.join("/")}`;
}

export function isKnownSpaRoute(pathname: string): boolean {
  if (!pathname || !pathname.startsWith("/")) return false;
  if (CONTROL_CHAR_RE.test(pathname) || pathname.includes("\\") || pathname.includes("//")) {
    return false;
  }
  const normalized = normalizePathname(pathname);
  if (EXACT_ROUTES.has(normalized)) return true;

  for (const prefix of SINGLE_SEGMENT_PREFIXES) {
    if (normalized.startsWith(prefix)) {
      const rest = normalized.slice(prefix.length);
      return !rest.includes("/") && isValidSegment(rest);
    }
  }

  for (const prefix of MULTI_SEGMENT_PREFIXES) {
    if (normalized.startsWith(prefix)) {
      const rest = normalized.slice(prefix.length);
      if (!rest) return false;
      const segments = rest.split("/");
      return segments.every(isValidSegment);
    }
  }

  return false;
}
