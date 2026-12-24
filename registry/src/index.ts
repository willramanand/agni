import { and, desc, eq, sql } from "drizzle-orm";
import { Hono } from "hono";
import {
  createApiAuthRoutes,
  createOAuthRoutes,
  createTokenRoutes,
  handleMe,
  handleWhoami,
} from "./auth.js";
import { sha256TextHex } from "./blake3.js";
import { handleConfigJson } from "./index_gen.js";
import {
  handleCreateTrustedPublisher,
  handleDeleteTrustedPublisher,
  handleListTrustedPublishers,
  handleOidcExchange,
} from "./oidc.js";
import {
  handleAcceptInvitation,
  handleAddOrgMember,
  handleCreateInvitation,
  handleCreateOrg,
  handleListInvitations,
  handleListOrgMembers,
  handleListOrgs,
  handlePackageAudit,
  handleRemoveOrgMember,
  handleTransferOwnership,
} from "./orgs.js";
import {
  createPackageRoutes,
  handleCatalogJson,
  handleListAdvisories,
  handleMyPackages,
} from "./publish.js";
import { enforceRateLimit, pruneExpiredState } from "./rate_limit.js";
import { extractReleaseMetadata, selectReleasePolicy } from "./release_policy.js";
import { createDb, packages, versions } from "./schema.js";
import { handleSourceFile, handleSourceList } from "./source_browser.js";
import type { AppEnv, Env } from "./types.js";
import { clientIp, computeWeakEtag, HttpError, jsonResponse, matchesIfNoneMatch } from "./types.js";
import { validatePackageName, validateVersionString } from "./validate.js";
import {
  handleAppJs,
  handleLogoPng,
  handleWebHome,
  handleWebPackage,
  handleWebPackageVersion,
} from "./web.js";

function getDefaultCache(): Cache | null {
  try {
    const g = globalThis as unknown as { caches?: { default?: Cache } };
    return g.caches?.default ?? null;
  } catch {
    return null;
  }
}

const SPA_CSP =
  "default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline' https://fonts.googleapis.com; font-src 'self' https://fonts.gstatic.com; img-src 'self' data: https:; connect-src 'self'; base-uri 'none'; form-action 'self'; frame-ancestors 'none'";

interface PageSeo {
  title: string;
  description: string;
  canonical: string;
  jsonLd?: Record<string, unknown> | undefined;
}

function escapeSeo(s: string): string {
  return s
    .replace(/&/g, "&amp;")
    .replace(/"/g, "&quot;")
    .replace(/</g, "&lt;")
    .replace(/>/g, "&gt;");
}

async function serveSpaAsset(
  request: Request,
  assets: Fetcher,
  seo?: PageSeo,
  statusOverride?: number,
): Promise<Response> {
  const assetResp = await assets.fetch(request);
  const contentType = assetResp.headers.get("content-type") ?? "";
  const headers = new Headers(assetResp.headers);
  headers.set("x-content-type-options", "nosniff");
  const status = statusOverride ?? assetResp.status;
  if (contentType.includes("text/html")) {
    headers.set("content-security-policy", SPA_CSP);
    headers.set("x-frame-options", "DENY");
    headers.set("referrer-policy", "strict-origin-when-cross-origin");
    if (seo) {
      let html = await assetResp.text();
      html = html.replace(/<title>[^<]*<\/title>/, () => `<title>${escapeSeo(seo.title)}</title>`);
      html = html.replace(
        /<meta\s+name="description"[\s\S]*?\/>/,
        () => `<meta name="description" content="${escapeSeo(seo.description)}" />`,
      );
      const tags = [
        `<link rel="canonical" href="${escapeSeo(seo.canonical)}" />`,
        `<meta property="og:title" content="${escapeSeo(seo.title)}" />`,
        `<meta property="og:description" content="${escapeSeo(seo.description)}" />`,
        `<meta property="og:url" content="${escapeSeo(seo.canonical)}" />`,
        `<meta name="twitter:title" content="${escapeSeo(seo.title)}" />`,
        `<meta name="twitter:description" content="${escapeSeo(seo.description)}" />`,
      ];
      if (seo.jsonLd) {
        tags.push(`<script type="application/ld+json">${JSON.stringify(seo.jsonLd).replace(/</g, "\\u003c")}</script>`);
      }
      html = html.replace("</head>", () => `    ${tags.join("\n    ")}\n  </head>`);
      headers.delete("content-length");
      headers.delete("etag");
      return new Response(request.method === "HEAD" ? null : html, {
        status,
        statusText: statusOverride === 404 ? "Not Found" : assetResp.statusText,
        headers,
      });
    }
  }
  return new Response(assetResp.body, {
    status,
    statusText: statusOverride === 404 ? "Not Found" : assetResp.statusText,
    headers,
  });
}

function isAuthCachePrivatePath(path: string): boolean {
  return (
    path.startsWith("/auth/") ||
    path.startsWith("/api/v1/auth/") ||
    path === "/api/v1/tokens" ||
    path.startsWith("/api/v1/tokens/") ||
    path === "/api/v1/me" ||
    path.startsWith("/api/v1/me/") ||
    path === "/api/v1/whoami" ||
    path === "/api/v1/orgs" ||
    path.startsWith("/api/v1/orgs/") ||
    path.startsWith("/api/v1/invitations/") ||
    path.startsWith("/api/v1/oidc/") ||
    /^\/api\/v1\/packages\/[^/]+\/(invitations|transfer|audit|trusted-publishers)(\/|$)/.test(path)
  );
}

export const app = new Hono<AppEnv>();

app.use("*", async (c, next) => {
  await next();
  if (isAuthCachePrivatePath(c.req.path)) {
    try {
      c.res.headers.set("cache-control", "private, no-store");
    } catch {
      const cloned = new Headers(c.res.headers);
      cloned.set("cache-control", "private, no-store");
      c.res = new Response(c.res.body, {
        status: c.res.status,
        statusText: c.res.statusText,
        headers: cloned,
      });
    }
  }
});

app.get("/logo.png", (c) => handleLogoPng(c.env, c.req.raw));
app.get("/favicon.ico", (c) => handleLogoPng(c.env, c.req.raw));
app.get("/config.json", (c) => handleConfigJson(c.env, c.req.raw));

app.get("/robots.txt", () => {
  return new Response(
    "User-agent: *\nAllow: /\nSitemap: https://pkg.agnilang.org/sitemap.xml\n",
    {
      status: 200,
      headers: {
        "content-type": "text/plain; charset=utf-8",
        "cache-control": "public, max-age=3600",
      },
    },
  );
});

app.get("/sitemap.xml", async (c) => {
  const apiBase = c.env.API_BASE_URL.replace(/\/+$/, "");
  const cache = getDefaultCache();
  const cacheKey = new Request(`${apiBase}/sitemap.xml`, { method: "GET" });
  const cacheControl = "public, max-age=3600";

  if (cache) {
    const cached = await cache.match(cacheKey).catch(() => undefined);
    if (cached) {
      const cachedEtag = cached.headers.get("etag");
      if (cachedEtag && matchesIfNoneMatch(c.req.raw, cachedEtag)) {
        return new Response(null, {
          status: 304,
          headers: { etag: cachedEtag, "cache-control": cacheControl },
        });
      }
      return cached;
    }
  }

  const db = createDb(c.env.DB);
  const rows = await db
    .select({ name: packages.name, updatedAt: packages.updatedAt })
    .from(packages)
    .orderBy(desc(packages.updatedAt))
    .limit(5000)
    .all();
  const today = new Date().toISOString().slice(0, 10);
  const entries = [
    `  <url><loc>https://pkg.agnilang.org/</loc><lastmod>${today}</lastmod></url>`,
    `  <url><loc>https://pkg.agnilang.org/packages</loc><lastmod>${today}</lastmod></url>`,
    ...rows.map((r) => {
      const mod = (r.updatedAt || today).slice(0, 10);
      return `  <url><loc>https://pkg.agnilang.org/packages/${encodeURIComponent(r.name)}</loc><lastmod>${mod}</lastmod></url>`;
    }),
  ];
  const xml = `<?xml version="1.0" encoding="UTF-8"?>\n<urlset xmlns="http://www.sitemaps.org/schemas/sitemap/0.9">\n${entries.join("\n")}\n</urlset>\n`;
  const etag = await computeWeakEtag(xml);
  const response = new Response(xml, {
    status: 200,
    headers: {
      "content-type": "application/xml; charset=utf-8",
      "cache-control": cacheControl,
      etag,
    },
  });
  if (cache) {
    await cache.put(cacheKey, response.clone()).catch(() => undefined);
  }
  if (matchesIfNoneMatch(c.req.raw, etag)) {
    return new Response(null, {
      status: 304,
      headers: { etag, "cache-control": cacheControl },
    });
  }
  return response;
});

app.get("/healthz", async (c) => {
  if (c.req.query("deep") !== "1") {
    return jsonResponse({ ok: true, service: "agni-registry" });
  }
  const apiBase = c.env.API_BASE_URL.replace(/\/+$/, "");
  const cache = getDefaultCache();
  const cacheKey = new Request(`${apiBase}/healthz?deep=1`, { method: "GET" });
  if (cache) {
    const cached = await cache.match(cacheKey).catch(() => undefined);
    if (cached) {
      return cached;
    }
  }
  const db = createDb(c.env.DB);
  const ipHash = sha256TextHex(clientIp(c.req.raw)).slice(0, 16);
  await enforceRateLimit(db, `healthz:${ipHash}`, 60, 10, c.env.RL_PUBLIC);
  await db.run(sql`SELECT 1`);
  const resp = jsonResponse(
    { ok: true, service: "agni-registry", db: "ok" },
    200,
    { "cache-control": "public, max-age=15" },
  );
  if (cache) {
    await cache.put(cacheKey, resp.clone()).catch(() => undefined);
  }
  return resp;
});

app.route("/auth/github", createOAuthRoutes());
app.route("/api/v1/auth", createApiAuthRoutes());
app.get("/api/v1/catalog.json", handleCatalogJson);
app.get("/api/v1/advisories", handleListAdvisories);
app.get("/api/v1/whoami", handleWhoami);
app.get("/api/v1/me", handleMe);
app.get("/api/v1/me/packages", handleMyPackages);
app.route("/api/v1/tokens", createTokenRoutes());
app.get("/api/v1/orgs", handleListOrgs);
app.post("/api/v1/orgs", handleCreateOrg);
app.get("/api/v1/orgs/:slug/members", (c) => handleListOrgMembers(c, c.req.param("slug")));
app.post("/api/v1/orgs/:slug/members", (c) => handleAddOrgMember(c, c.req.param("slug")));
app.delete("/api/v1/orgs/:slug/members/:login", (c) =>
  handleRemoveOrgMember(c, c.req.param("slug"), c.req.param("login")),
);
app.post("/api/v1/invitations/:token/accept", (c) =>
  handleAcceptInvitation(c, c.req.param("token")),
);
app.post("/api/v1/oidc/exchange", handleOidcExchange);
app.get("/api/v1/packages/:name/invitations", (c) =>
  handleListInvitations(c, c.req.param("name")),
);
app.post("/api/v1/packages/:name/invitations", (c) =>
  handleCreateInvitation(c, c.req.param("name")),
);
app.post("/api/v1/packages/:name/transfer", (c) =>
  handleTransferOwnership(c, c.req.param("name")),
);
app.get("/api/v1/packages/:name/audit", (c) => handlePackageAudit(c, c.req.param("name")));
app.get("/api/v1/packages/:name/trusted-publishers", (c) =>
  handleListTrustedPublishers(c, c.req.param("name")),
);
app.post("/api/v1/packages/:name/trusted-publishers", (c) =>
  handleCreateTrustedPublisher(c, c.req.param("name")),
);
app.delete("/api/v1/packages/:name/trusted-publishers/:id", (c) =>
  handleDeleteTrustedPublisher(c, c.req.param("name"), c.req.param("id")),
);
app.get("/api/v1/packages/:name/versions/:version/source", (c) =>
  handleSourceList(c, c.req.param("name"), c.req.param("version")),
);
app.get("/api/v1/packages/:name/versions/:version/source/*", (c) =>
  handleSourceFile(c, c.req.param("name"), c.req.param("version")),
);
app.route("/api/v1/packages", createPackageRoutes());

app.get("/", (c) => {
  if (c.env.ASSETS) {
    return serveSpaAsset(c.req.raw, c.env.ASSETS, {
      title: "Agni Package Registry — pkg.agnilang.org",
      description:
        "Official sparse package registry for the Agni programming language. Discover and publish Agni libraries and frameworks.",
      canonical: "https://pkg.agnilang.org/",
      jsonLd: {
        "@context": "https://schema.org",
        "@type": "WebSite",
        name: "Agni Package Registry",
        url: "https://pkg.agnilang.org/",
        potentialAction: {
          "@type": "SearchAction",
          target: "https://pkg.agnilang.org/packages?q={search_term_string}",
          "query-input": "required name=search_term_string",
        },
      },
    });
  }
  return handleWebHome(c);
});

app.get("/app.js", (c) => {
  if (c.env.ASSETS) {
    return serveSpaAsset(c.req.raw, c.env.ASSETS);
  }
  return handleAppJs();
});

async function servePackageVersionSpaRoute(
  request: Request,
  env: Env,
  rawName: string,
  rawVersion: string,
): Promise<Response> {
  if (!env.ASSETS) {
    return handleWebPackageVersion(env, rawName, rawVersion);
  }
  let validName: string;
  let validVersion: string;
  try {
    validName = validatePackageName(rawName).name;
    validVersion = validateVersionString(rawVersion);
  } catch (err) {
    if (err instanceof HttpError && err.status === 400) {
      return serveSpaAsset(
        request,
        env.ASSETS,
        {
          title: "Version not found — Agni Package Registry",
          description: "The requested package version was not found in the Agni Package Registry.",
          canonical: `https://pkg.agnilang.org/packages/${encodeURIComponent(rawName)}/${encodeURIComponent(rawVersion)}`,
        },
        404,
      );
    }
    throw err;
  }

  const db = createDb(env.DB);
  const row = await db
    .select({
      name: packages.name,
      pkgDescription: packages.description,
      pkgRepository: packages.repository,
      pkgLicense: packages.license,
      version: versions.version,
      manifestJson: versions.manifestJson,
    })
    .from(versions)
    .innerJoin(packages, eq(packages.name, versions.packageName))
    .where(and(eq(versions.packageName, validName), eq(versions.version, validVersion)))
    .get();

  const canonical = `https://pkg.agnilang.org/packages/${encodeURIComponent(validName)}/${encodeURIComponent(validVersion)}`;
  if (!row) {
    return serveSpaAsset(
      request,
      env.ASSETS,
      {
        title: `${validName} ${validVersion} not found — Agni Package Registry`,
        description: `Version ${validVersion} of package ${validName} does not exist in pkg.agnilang.org.`,
        canonical,
      },
      404,
    );
  }

  const meta = extractReleaseMetadata(row.manifestJson);
  const effectiveDesc =
    meta.description.trim().length > 0
      ? meta.description.trim().slice(0, 160)
      : row.pkgDescription.trim().length > 0
        ? row.pkgDescription.trim().slice(0, 160)
        : `Install and explore ${row.name} ${row.version} for the Agni programming language on pkg.agnilang.org.`;
  const repo = meta.valid ? meta.repository : row.pkgRepository;
  const license = meta.valid ? meta.license : row.pkgLicense;

  return serveSpaAsset(request, env.ASSETS, {
    title: `${row.name} ${row.version} — Agni Package Registry`,
    description: effectiveDesc,
    canonical,
    jsonLd: {
      "@context": "https://schema.org",
      "@type": "SoftwareSourceCode",
      name: row.name,
      version: row.version,
      description: effectiveDesc,
      url: canonical,
      programmingLanguage: "Agni",
      ...(repo ? { codeRepository: repo } : {}),
      ...(license ? { license } : {}),
    },
  });
}

app.get("/packages/:name/:version/:tab", (c) =>
  servePackageVersionSpaRoute(c.req.raw, c.env, c.req.param("name"), c.req.param("version")),
);

app.get("/packages/:name/:version", (c) =>
  servePackageVersionSpaRoute(c.req.raw, c.env, c.req.param("name"), c.req.param("version")),
);

app.get("/packages/:name", async (c) => {
  if (c.env.ASSETS) {
    const pkgName = c.req.param("name");
    let validName: string | null = null;
    try {
      validName = validatePackageName(pkgName).name;
    } catch {
      validName = null;
    }
    if (!validName) {
      return serveSpaAsset(
        c.req.raw,
        c.env.ASSETS,
        {
          title: "Package not found — Agni Package Registry",
          description: "The requested package was not found in the Agni Package Registry.",
          canonical: `https://pkg.agnilang.org/packages/${encodeURIComponent(pkgName)}`,
        },
        404,
      );
    }

    const apiBase = c.env.API_BASE_URL.replace(/\/+$/, "");
    const cache = getDefaultCache();
    const cacheKey = new Request(`${apiBase}/packages/${encodeURIComponent(validName)}`, { method: "GET" });
    if (cache && c.req.method === "GET") {
      const cached = await cache.match(cacheKey).catch(() => undefined);
      if (cached) {
        return cached;
      }
    }

    const db = createDb(c.env.DB);
    const row = await db
      .select({
        name: packages.name,
        description: packages.description,
        repository: packages.repository,
        license: packages.license,
      })
      .from(packages)
      .where(eq(packages.name, validName))
      .get();

    const canonical = `https://pkg.agnilang.org/packages/${encodeURIComponent(validName)}`;
    if (!row) {
      return serveSpaAsset(
        c.req.raw,
        c.env.ASSETS,
        {
          title: `${validName} not found — Agni Package Registry`,
          description: `Package ${validName} does not exist in pkg.agnilang.org.`,
          canonical,
        },
        404,
      );
    }

    const verRows = await db
      .select({
        version: versions.version,
        yanked: versions.yanked,
        manifestJson: versions.manifestJson,
      })
      .from(versions)
      .where(eq(versions.packageName, validName))
      .all();
    const policy = selectReleasePolicy(verRows);
    const selectedVer = policy.default_version
      ? verRows.find((v) => v.version === policy.default_version)
      : undefined;
    const meta = extractReleaseMetadata(selectedVer?.manifestJson);

    const rawDesc = meta.description.trim().length > 0 ? meta.description.trim() : row.description.trim();
    const description =
      rawDesc.length > 0
        ? rawDesc.slice(0, 160)
        : `Install and explore the ${row.name} package for the Agni programming language on pkg.agnilang.org.`;
    const repo = selectedVer && meta.valid ? meta.repository : row.repository;
    const license = selectedVer && meta.valid ? meta.license : row.license;

    const rendered = await serveSpaAsset(c.req.raw, c.env.ASSETS, {
      title: `${row.name} — Agni Package Registry`,
      description,
      canonical,
      jsonLd: {
        "@context": "https://schema.org",
        "@type": "SoftwareSourceCode",
        name: row.name,
        ...(policy.default_version ? { version: policy.default_version } : {}),
        description,
        url: canonical,
        programmingLanguage: "Agni",
        ...(repo ? { codeRepository: repo } : {}),
        ...(license ? { license } : {}),
      },
    });
    const headers = new Headers(rendered.headers);
    headers.set("cache-control", "public, max-age=300");
    const response = new Response(rendered.body, {
      status: rendered.status,
      statusText: rendered.statusText,
      headers,
    });
    if (cache && c.req.method === "GET" && response.status === 200) {
      await cache.put(cacheKey, response.clone()).catch(() => undefined);
    }
    return response;
  }
  return handleWebPackage(c.env, c.req.param("name"));
});

app.all("*", (c) => {
  const path = c.req.path;
  const method = c.req.method.toUpperCase();
  if (
    c.env.ASSETS &&
    (method === "GET" || method === "HEAD") &&
    !path.startsWith("/api/") &&
    !path.startsWith("/auth/")
  ) {
    return serveSpaAsset(c.req.raw, c.env.ASSETS);
  }
  return jsonResponse({ error: "not_found", message: `Route ${method} ${path} not found` }, 404);
});

app.onError((err) => {
  if (err instanceof HttpError) {
    return jsonResponse({ error: err.code, message: err.message }, err.status, err.headers);
  }
  if (err instanceof URIError) {
    return jsonResponse({ error: "invalid_request", message: "Malformed URL path encoding" }, 400);
  }
  console.error("unhandled_worker_error", err instanceof Error ? (err.stack ?? err.message) : String(err));
  return jsonResponse({ error: "internal_error", message: "Internal server error" }, 500);
});

export function handleRequest(request: Request, env: Env, ctx?: ExecutionContext): Promise<Response> | Response {
  return app.fetch(request, env, ctx);
}

export default {
  fetch(request: Request, env: Env, ctx: ExecutionContext): Promise<Response> | Response {
    return app.fetch(request, env, ctx);
  },
  scheduled(_controller: ScheduledController, env: Env, ctx: ExecutionContext): void {
    ctx.waitUntil(
      pruneExpiredState(createDb(env.DB)).catch((err) => {
        console.error("scheduled_prune_error", err instanceof Error ? err.message : String(err));
      }),
    );
  },
} satisfies ExportedHandler<Env>;
