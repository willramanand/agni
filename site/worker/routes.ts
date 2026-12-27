import {
  KNOWN_RELEASE_VERSIONS,
  ROUTE_BY_PATH,
  ROUTE_REDIRECTS,
  type RoutePage,
} from "../src/generated/route-inventory.ts";
import { checkVersionedPath } from "../src/generated/release-snapshots.ts";

const CONTROL_CHAR_RE = /[\u0000-\u001f\u007f]/;

const SUPPORTED_VERSIONED_PREFIXES = new Set<string>([
  "/docs",
  "/tour",
  "/std",
  "/errors",
  "/examples",
  "/ecosystem",
  "/releases",
  "/install",
  "/learn",
  "/why",
  "/support",
  "/play",
]);

const SINGLE_SEGMENT_VERSIONED_FAMILIES = new Set<string>([
  "/install",
  "/learn",
  "/why",
  "/support",
  "/play",
]);

const SNAPSHOT_INDEXED_FAMILIES = new Set<string>(["/docs", "/std", "/errors"]);
const ERROR_CODE_RE = /^[A-Z]\d{4}$/;

function isValidVersionedSubPathShape(firstSeg: string, subPath: string): boolean {
  if (subPath === firstSeg) return true;
  if (firstSeg === "/std") {
    return subPath.length > "/std/".length;
  }
  const rest = subPath.slice(firstSeg.length + 1);
  if (!rest || rest.includes("/")) return false;
  if (firstSeg === "/errors") {
    return ERROR_CODE_RE.test(rest);
  }
  return true;
}

export interface VersionedRouteInfo {
  pathname: string;
  version: string;
  subPath: string;
}

export type RouteDecision =
  | { status: 200; page: RoutePage; fileKey: string }
  | { status: 200; versioned: VersionedRouteInfo; fileKey: "versioned" }
  | { status: 301; targetPath: string }
  | { status: 400 }
  | { status: 404 };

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

function normalizeStdInputSlug(raw: string): string {
  return raw
    .trim()
    .replace(/^\/+|\/+$/g, "")
    .replace(/^std::/, "")
    .replace(/^std\//, "")
    .replace(/::/g, "/");
}

function hasValidSegments(pathname: string): boolean {
  if (!pathname.startsWith("/")) return false;
  if (CONTROL_CHAR_RE.test(pathname) || pathname.includes("\\") || pathname.includes("//")) {
    return false;
  }
  if (pathname === "/") return true;
  const trimmed = pathname.endsWith("/") ? pathname.slice(0, -1) : pathname;
  const segments = trimmed.slice(1).split("/");
  return segments.every(isValidSegment);
}

function resolveVersionedRoute(pathname: string): RouteDecision {
  const rest = pathname.slice("/v/".length);
  if (!rest) return { status: 404 };
  const slashIdx = rest.indexOf("/");
  const version = slashIdx === -1 ? rest : rest.slice(0, slashIdx);
  if (!Object.hasOwn(KNOWN_RELEASE_VERSIONS, version)) {
    return { status: 404 };
  }

  const subPath = slashIdx === -1 ? "/" : `/${rest.slice(slashIdx + 1)}`;
  if (subPath === "/") {
    return {
      status: 200,
      versioned: { pathname, version, subPath: "/" },
      fileKey: "versioned",
    };
  }

  const nextSlash = subPath.indexOf("/", 1);
  const firstSeg = nextSlash === -1 ? subPath : subPath.slice(0, nextSlash);
  if (!SUPPORTED_VERSIONED_PREFIXES.has(firstSeg)) {
    return { status: 404 };
  }

  if (SINGLE_SEGMENT_VERSIONED_FAMILIES.has(firstSeg)) {
    if (subPath !== firstSeg) return { status: 404 };
    return {
      status: 200,
      versioned: { pathname, version, subPath },
      fileKey: "versioned",
    };
  }

  if (SNAPSHOT_INDEXED_FAMILIES.has(firstSeg)) {
    if (!isValidVersionedSubPathShape(firstSeg, subPath)) {
      return { status: 404 };
    }
    const check = checkVersionedPath(version, subPath);
    if (check.status === "present" || (check.status === "index" && subPath === firstSeg)) {
      return {
        status: 200,
        versioned: { pathname, version, subPath },
        fileKey: "versioned",
      };
    }
    return { status: 404 };
  }

  // Remaining families: /tour, /examples, /ecosystem, /releases.
  if (
    subPath === firstSeg ||
    (isValidVersionedSubPathShape(firstSeg, subPath) && Object.hasOwn(ROUTE_BY_PATH, subPath))
  ) {
    return {
      status: 200,
      versioned: { pathname, version, subPath },
      fileKey: "versioned",
    };
  }

  return { status: 404 };
}

function resolveNormalizedPath(pathname: string): RouteDecision {
  if (pathname === "/__pages" || pathname.startsWith("/__pages/")) {
    return { status: 404 };
  }

  if (Object.hasOwn(ROUTE_BY_PATH, pathname)) {
    const page = ROUTE_BY_PATH[pathname]!;
    return { status: 200, page, fileKey: page.fileKey };
  }

  if (Object.hasOwn(ROUTE_REDIRECTS, pathname)) {
    return { status: 301, targetPath: ROUTE_REDIRECTS[pathname]! };
  }

  if (pathname.startsWith("/std/")) {
    const rawRest = pathname.slice("/std/".length);
    const decodedRest = rawRest
      .split("/")
      .map((seg) => decodeURIComponent(seg))
      .join("/");
    const norm = normalizeStdInputSlug(decodedRest);
    if (norm) {
      const target = `/std/${norm}`;
      if (target !== pathname && Object.hasOwn(ROUTE_BY_PATH, target)) {
        return { status: 301, targetPath: target };
      }
    }
    return { status: 404 };
  }

  if (pathname.startsWith("/v/")) {
    return resolveVersionedRoute(pathname);
  }

  return { status: 404 };
}

export function resolveSiteRoute(rawPathname: string, _search?: string): RouteDecision {
  if (!rawPathname || !rawPathname.startsWith("/")) {
    return { status: 400 };
  }
  if (!hasValidSegments(rawPathname)) {
    return { status: 400 };
  }
  if (rawPathname === "/__pages" || rawPathname.startsWith("/__pages/")) {
    return { status: 404 };
  }

  if (rawPathname !== "/" && rawPathname.endsWith("/")) {
    const trimmed = rawPathname.slice(0, -1);
    const inner = resolveNormalizedPath(trimmed);
    if (inner.status === 200) {
      return { status: 301, targetPath: trimmed };
    }
    if (inner.status === 301) {
      return inner;
    }
    return { status: 404 };
  }

  return resolveNormalizedPath(rawPathname);
}

export function isKnownSpaRoute(pathname: string): boolean {
  const decision = resolveSiteRoute(pathname);
  return decision.status === 200 || decision.status === 301;
}
