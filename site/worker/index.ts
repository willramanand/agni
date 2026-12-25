import { PUBLIC_STATIC_FILES } from "../src/generated/route-inventory.ts";
import { resolveSiteRoute } from "./routes.ts";

export interface Env {
  ASSETS: {
    fetch(request: Request): Promise<Response>;
  };
}

const PROD_HOST = "agnilang.org";
const WWW_HOST = "www.agnilang.org";
const PROD_ORIGIN = `https://${PROD_HOST}`;
const ASSET_ORIGIN = "https://assets.local";
const CONTROL_CHAR_RE = /[\u0000-\u001f\u007f]/;
const STATIC_EXT_RE =
  /\.(?:js|mjs|cjs|css|png|jpe?g|webp|gif|avif|svg|ico|woff2?|ttf|otf|json|xml|txt|sh|ps1|map|webmanifest)$/i;

const BAD_REQUEST_HTML =
  '<!doctype html><html lang="en"><head><meta charset="utf-8" /><meta name="robots" content="noindex" /><title>Bad Request — Agni</title></head><body><h1>400 Bad Request</h1><p>The request path is malformed.</p><p><a href="/">Return to Agni home</a></p></body></html>';

const NOT_FOUND_FALLBACK_HTML =
  '<!doctype html><html lang="en"><head><meta charset="utf-8" /><meta name="robots" content="noindex" /><title>Page Not Found — Agni</title></head><body><h1>Page Not Found</h1><p>The requested Agni page could not be found.</p><p><a href="/">Return to Agni home</a></p></body></html>';

function buildConditionalHeaders(request: Request): Headers {
  const headers = new Headers();
  const inm = request.headers.get("if-none-match");
  if (inm) headers.set("if-none-match", inm);
  const ims = request.headers.get("if-modified-since");
  if (ims) headers.set("if-modified-since", ims);
  return headers;
}

function isSafeAssetPath(pathname: string): boolean {
  if (!pathname.startsWith("/") || CONTROL_CHAR_RE.test(pathname)) return false;
  if (pathname.includes("\\") || pathname.includes("//")) return false;
  const parts = pathname.slice(1).split("/");
  for (const seg of parts) {
    if (!seg) return false;
    let decoded: string;
    try {
      decoded = decodeURIComponent(seg);
    } catch {
      return false;
    }
    if (!decoded || CONTROL_CHAR_RE.test(decoded) || decoded === "." || decoded === "..") {
      return false;
    }
    if (decoded.includes("/") || decoded.includes("\\")) return false;
  }
  return true;
}

function finalizeHtmlResponse(
  request: Request,
  assetRes: Response,
  status: number,
  cacheControl: string,
  forceNoindex: boolean,
): Response {
  const headers = new Headers();
  headers.set("content-type", "text/html; charset=utf-8");
  headers.set("cache-control", cacheControl);
  headers.set("x-content-type-options", "nosniff");
  const etag = assetRes.headers.get("etag");
  if (etag) headers.set("etag", etag);
  const lastModified = assetRes.headers.get("last-modified");
  if (lastModified) headers.set("last-modified", lastModified);
  if (forceNoindex) headers.set("x-robots-tag", "noindex");

  if (status === 304) {
    return new Response(null, { status: 304, headers });
  }
  return new Response(request.method === "HEAD" ? null : assetRes.body, {
    status,
    statusText: status === 404 ? "Not Found" : "OK",
    headers,
  });
}

export async function handleSiteRequest(request: Request, env: Env): Promise<Response> {
  if (request.method !== "GET" && request.method !== "HEAD") {
    return new Response("Method Not Allowed", {
      status: 405,
      headers: {
        allow: "GET, HEAD",
        "content-type": "text/plain; charset=utf-8",
        "x-content-type-options": "nosniff",
      },
    });
  }

  const url = new URL(request.url);
  const isProdHost = url.hostname === PROD_HOST;
  const isWwwHost = url.hostname === WWW_HOST;
  const isPreview = !isProdHost && !isWwwHost;
  const redirectOrigin = isProdHost || isWwwHost ? PROD_ORIGIN : url.origin;

  // Consolidate www -> apex in a single hop, resolving any path redirect simultaneously.
  if (isWwwHost) {
    const decision = resolveSiteRoute(url.pathname, url.search);
    if (decision.status === 400) {
      return new Response(request.method === "HEAD" ? null : BAD_REQUEST_HTML, {
        status: 400,
        headers: {
          "content-type": "text/html; charset=utf-8",
          "cache-control": "no-store",
          "x-robots-tag": "noindex",
          "x-content-type-options": "nosniff",
        },
      });
    }
    const targetPath = decision.status === 301 ? decision.targetPath : url.pathname;
    return new Response(null, {
      status: 301,
      headers: {
        location: `${PROD_ORIGIN}${targetPath}${url.search}`,
        "x-content-type-options": "nosniff",
      },
    });
  }

  // Static passthrough for known public files and /assets/*.
  const isStaticFile = Object.hasOwn(PUBLIC_STATIC_FILES, url.pathname);
  const isHashedAsset = url.pathname.startsWith("/assets/");
  if (isStaticFile || isHashedAsset) {
    if (!isSafeAssetPath(url.pathname)) {
      return new Response(request.method === "HEAD" ? null : "Bad Request", {
        status: 400,
        headers: {
          "content-type": "text/plain; charset=utf-8",
          "cache-control": "no-store",
          "x-content-type-options": "nosniff",
        },
      });
    }
    const assetReq = new Request(`${ASSET_ORIGIN}${url.pathname}`, {
      method: request.method,
      headers: buildConditionalHeaders(request),
    });
    const assetRes = await env.ASSETS.fetch(assetReq);
    if (assetRes.status !== 200 && assetRes.status !== 304) {
      return new Response(request.method === "HEAD" ? null : "Not Found", {
        status: 404,
        headers: {
          "content-type": "text/plain; charset=utf-8",
          "cache-control": "public, max-age=60",
          "x-content-type-options": "nosniff",
        },
      });
    }
    const headers = new Headers(assetRes.headers);
    headers.set("x-content-type-options", "nosniff");
    if (assetRes.status === 304) {
      return new Response(null, { status: 304, headers });
    }
    return new Response(request.method === "HEAD" ? null : assetRes.body, {
      status: assetRes.status,
      statusText: assetRes.statusText,
      headers,
    });
  }

  // Return plain 404 for unknown static-asset-like paths outside /assets/ (never HTML shell).
  if (STATIC_EXT_RE.test(url.pathname)) {
    return new Response(request.method === "HEAD" ? null : "Not Found", {
      status: 404,
      headers: {
        "content-type": "text/plain; charset=utf-8",
        "cache-control": "public, max-age=60",
        "x-content-type-options": "nosniff",
      },
    });
  }

  // Document routes.
  const decision = resolveSiteRoute(url.pathname, url.search);

  if (decision.status === 301) {
    return new Response(null, {
      status: 301,
      headers: {
        location: `${redirectOrigin}${decision.targetPath}${url.search}`,
        "x-content-type-options": "nosniff",
      },
    });
  }

  if (decision.status === 400) {
    return new Response(request.method === "HEAD" ? null : BAD_REQUEST_HTML, {
      status: 400,
      headers: {
        "content-type": "text/html; charset=utf-8",
        "cache-control": "no-store",
        "x-robots-tag": "noindex",
        "x-content-type-options": "nosniff",
      },
    });
  }

  if (decision.status === 404) {
    // Do NOT forward conditional headers so 404 responses always include the error body (never 304).
    const assetReq = new Request(`${ASSET_ORIGIN}/__pages/404.html`, {
      method: request.method,
    });
    const assetRes = await env.ASSETS.fetch(assetReq);
    if (assetRes.status !== 200) {
      return new Response(request.method === "HEAD" ? null : NOT_FOUND_FALLBACK_HTML, {
        status: 404,
        statusText: "Not Found",
        headers: {
          "content-type": "text/html; charset=utf-8",
          "cache-control": "public, max-age=60",
          "x-robots-tag": "noindex",
          "x-content-type-options": "nosniff",
        },
      });
    }
    return finalizeHtmlResponse(request, assetRes, 404, "public, max-age=60", true);
  }

  // Status 200 canonical or versioned wayfinding page.
  const assetReq = new Request(`${ASSET_ORIGIN}/__pages/${decision.fileKey}.html`, {
    method: request.method,
    headers: buildConditionalHeaders(request),
  });
  const assetRes = await env.ASSETS.fetch(assetReq);
  if (assetRes.status !== 200 && assetRes.status !== 304) {
    return new Response(
      request.method === "HEAD" ? null : "Service Unavailable: missing prerendered page.",
      {
        status: 503,
        statusText: "Service Unavailable",
        headers: {
          "content-type": "text/plain; charset=utf-8",
          "cache-control": "no-store",
          "x-content-type-options": "nosniff",
        },
      },
    );
  }

  const isVersioned = "versioned" in decision;
  const forceNoindex = isVersioned || isPreview;
  return finalizeHtmlResponse(
    request,
    assetRes,
    assetRes.status,
    "public, max-age=300, stale-while-revalidate=600",
    forceNoindex,
  );
}

export default {
  fetch: handleSiteRequest,
};
