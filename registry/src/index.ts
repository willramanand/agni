import { sql } from "drizzle-orm";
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
import { createDb } from "./schema.js";
import type { AppEnv, Env } from "./types.js";
import { HttpError, jsonResponse } from "./types.js";
import { handleAppJs, handleLogoPng, handleWebHome, handleWebPackage } from "./web.js";

const SPA_CSP =
  "default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline' https://fonts.googleapis.com; font-src 'self' https://fonts.gstatic.com; img-src 'self' data: https:; connect-src 'self'; base-uri 'none'; form-action 'self'; frame-ancestors 'none'";

async function serveSpaAsset(request: Request, assets: Fetcher): Promise<Response> {
  const assetResp = await assets.fetch(request);
  const contentType = assetResp.headers.get("content-type") ?? "";
  const headers = new Headers(assetResp.headers);
  headers.set("x-content-type-options", "nosniff");
  if (contentType.includes("text/html")) {
    headers.set("content-security-policy", SPA_CSP);
    headers.set("x-frame-options", "DENY");
    headers.set("referrer-policy", "strict-origin-when-cross-origin");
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

app.get("/healthz", async (c) => {
  await createDb(c.env.DB).run(sql`SELECT 1`);
  return jsonResponse({ ok: true, service: "clynx-registry" });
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
    return serveSpaAsset(c.req.raw, c.env.ASSETS);
  }
  return handleWebHome(c);
});

app.get("/app.js", (c) => {
  if (c.env.ASSETS) {
    return serveSpaAsset(c.req.raw, c.env.ASSETS);
  }
  return handleAppJs();
});

app.get("/packages/:name", (c) => {
  if (c.env.ASSETS) {
    return serveSpaAsset(c.req.raw, c.env.ASSETS);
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
