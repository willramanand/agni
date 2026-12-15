import { desc, eq, sql } from "drizzle-orm";
import { Hono } from "hono";
import {
  createApiAuthRoutes,
  createOAuthRoutes,
  createTokenRoutes,
  handleMe,
  handleWhoami,
} from "./auth.js";
import { handleConfigJson } from "./index_gen.js";
import { createPackageRoutes, handleMyPackages } from "./publish.js";
import { createDb, packages } from "./schema.js";
import type { AppEnv, Env } from "./types.js";
import { HttpError, jsonResponse } from "./types.js";
import { handleAppJs, handleLogoPng, handleWebHome, handleWebPackage } from "./web.js";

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

async function serveSpaAsset(request: Request, assets: Fetcher, seo?: PageSeo): Promise<Response> {
  const assetResp = await assets.fetch(request);
  const contentType = assetResp.headers.get("content-type") ?? "";
  const headers = new Headers(assetResp.headers);
  headers.set("x-content-type-options", "nosniff");
  if (contentType.includes("text/html")) {
    headers.set("content-security-policy", SPA_CSP);
    headers.set("x-frame-options", "DENY");
    headers.set("referrer-policy", "strict-origin-when-cross-origin");
    if (seo) {
      let html = await assetResp.text();
      html = html.replace(/<title>[^<]*<\/title>/, `<title>${escapeSeo(seo.title)}</title>`);
      html = html.replace(
        /<meta\s+name="description"[\s\S]*?\/>/,
        `<meta name="description" content="${escapeSeo(seo.description)}" />`,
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
      html = html.replace("</head>", `    ${tags.join("\n    ")}\n  </head>`);
      headers.delete("content-length");
      return new Response(request.method === "HEAD" ? null : html, {
        status: assetResp.status,
        statusText: assetResp.statusText,
        headers,
      });
    }
  }
  return new Response(assetResp.body, {
    status: assetResp.status,
    statusText: assetResp.statusText,
    headers,
  });
}

export const app = new Hono<AppEnv>();

app.get("/logo.png", (c) => handleLogoPng(c.env));
app.get("/favicon.ico", (c) => handleLogoPng(c.env));
app.get("/config.json", (c) => handleConfigJson(c.env));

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
  const db = createDb(c.env.DB);
  const rows = await db
    .select({ name: packages.name, updatedAt: packages.updatedAt })
    .from(packages)
    .orderBy(desc(packages.updatedAt))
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
  return new Response(xml, {
    status: 200,
    headers: {
      "content-type": "application/xml; charset=utf-8",
      "cache-control": "public, max-age=3600",
    },
  });
});

app.get("/healthz", async (c) => {
  await createDb(c.env.DB).run(sql`SELECT 1`);
  return jsonResponse({ ok: true, service: "agni-registry" });
});

app.route("/auth/github", createOAuthRoutes());
app.route("/api/v1/auth", createApiAuthRoutes());
app.get("/api/v1/whoami", handleWhoami);
app.get("/api/v1/me", handleMe);
app.get("/api/v1/me/packages", handleMyPackages);
app.route("/api/v1/tokens", createTokenRoutes());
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

app.get("/packages/:name", async (c) => {
  if (c.env.ASSETS) {
    const pkgName = c.req.param("name");
    const db = createDb(c.env.DB);
    const row = await db
      .select({
        name: packages.name,
        description: packages.description,
        repository: packages.repository,
        license: packages.license,
      })
      .from(packages)
      .where(eq(packages.name, pkgName))
      .get();
    const title = row ? `${row.name} — Agni Package Registry` : `${pkgName} — Agni Package Registry`;
    const description =
      row && row.description.trim().length > 0
        ? row.description.trim().slice(0, 160)
        : `Install and explore the ${pkgName} package for the Agni programming language on pkg.agnilang.org.`;
    const canonical = `https://pkg.agnilang.org/packages/${encodeURIComponent(pkgName)}`;
    return serveSpaAsset(c.req.raw, c.env.ASSETS, {
      title,
      description,
      canonical,
      jsonLd: row
        ? {
            "@context": "https://schema.org",
            "@type": "SoftwareSourceCode",
            name: row.name,
            description,
            url: canonical,
            programmingLanguage: "Agni",
            ...(row.repository ? { codeRepository: row.repository } : {}),
            ...(row.license ? { license: row.license } : {}),
          }
        : undefined,
    });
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
} satisfies ExportedHandler<Env>;
