import { sql } from "drizzle-orm";
import { Hono } from "hono";
import { createApiAuthRoutes, createOAuthRoutes, createTokenRoutes, handleWhoami } from "./auth.js";
import { handleConfigJson } from "./index_gen.js";
import { createPackageRoutes } from "./publish.js";
import { createDb } from "./schema.js";
import type { AppEnv, Env } from "./types.js";
import { HttpError, jsonResponse } from "./types.js";
import { handleAppJs, handleLogoPng, handleWebHome, handleWebPackage } from "./web.js";

function decodeSegment(raw: string): string {
  try {
    return decodeURIComponent(raw);
  } catch {
    throw new HttpError(400, "invalid_request", "Malformed URL path encoding");
  }
}

export const app = new Hono<AppEnv>();

app.get("/", handleWebHome);
app.get("/logo.png", (c) => handleLogoPng(c.env));
app.get("/favicon.ico", (c) => handleLogoPng(c.env));
app.get("/config.json", (c) => handleConfigJson(c.env));
app.get("/app.js", () => handleAppJs());
app.get("/packages/:name", (c) => handleWebPackage(c.env, decodeSegment(c.req.param("name"))));

app.get("/healthz", async (c) => {
  await createDb(c.env.DB).run(sql`SELECT 1`);
  return jsonResponse({ ok: true, service: "clynx-registry" });
});

app.route("/auth/github", createOAuthRoutes());
app.route("/api/v1/auth", createApiAuthRoutes());
app.get("/api/v1/whoami", handleWhoami);
app.route("/api/v1/tokens", createTokenRoutes(decodeSegment));
app.route("/api/v1/packages", createPackageRoutes(decodeSegment));

app.notFound((c) =>
  jsonResponse({ error: "not_found", message: `Route ${c.req.method.toUpperCase()} ${c.req.path} not found` }, 404),
);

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
