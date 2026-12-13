import {
  handleAuthExchange,
  handleCreateToken,
  handleDevicePoll,
  handleDeviceStart,
  handleGitHubCallback,
  handleGitHubStart,
  handleListTokens,
  handleRevokeToken,
  handleWhoami,
} from "./auth.js";
import { handleConfigJson } from "./index_gen.js";
import {
  handleAddOwner,
  handleListOwners,
  handlePackageInfo,
  handlePublish,
  handleRemoveOwner,
  handleSearchPackages,
  handleYank,
} from "./publish.js";
import type { Env } from "./types.js";
import { HttpError, jsonResponse } from "./types.js";
import { handleAppJs, handleLogoPng, handleWebHome, handleWebPackage } from "./web.js";

function decodeSegment(raw: string): string {
  try {
    return decodeURIComponent(raw);
  } catch {
    throw new HttpError(400, "invalid_request", "Malformed URL path encoding");
  }
}

export async function handleRequest(request: Request, env: Env): Promise<Response> {
  const url = new URL(request.url);
  const path = url.pathname;
  const method = request.method.toUpperCase();

  if (method === "GET" && path === "/") {
    return handleWebHome(request, env);
  }
  if (method === "GET" && (path === "/logo.png" || path === "/favicon.ico")) {
    return handleLogoPng(env);
  }
  if (method === "GET" && path === "/config.json") {
    return handleConfigJson(env);
  }
  if (method === "GET" && path === "/app.js") {
    return handleAppJs();
  }
  const webPkgMatch = /^\/packages\/([^/]+)$/.exec(path);
  if (webPkgMatch && method === "GET") {
    return handleWebPackage(env, decodeSegment(webPkgMatch[1]!));
  }

  if (method === "GET" && path === "/healthz") {
    await env.DB.prepare("SELECT 1").first();
    return jsonResponse({ ok: true, service: "clynx-registry" });
  }

  // GitHub OAuth endpoints
  if (method === "GET" && path === "/auth/github/start") {
    return handleGitHubStart(request, env);
  }
  if (method === "GET" && path === "/auth/github/callback") {
    return handleGitHubCallback(request, env);
  }
  if (method === "POST" && path === "/api/v1/auth/exchange") {
    return handleAuthExchange(request, env);
  }
  if (method === "POST" && path === "/api/v1/auth/device/start") {
    return handleDeviceStart(request, env);
  }
  if (method === "POST" && path === "/api/v1/auth/device/poll") {
    return handleDevicePoll(request, env);
  }

  // Token endpoints
  if (method === "GET" && path === "/api/v1/whoami") {
    return handleWhoami(request, env);
  }
  if (method === "POST" && path === "/api/v1/tokens") {
    return handleCreateToken(request, env);
  }
  if (method === "GET" && path === "/api/v1/tokens") {
    return handleListTokens(request, env);
  }
  const tokenDelMatch = /^\/api\/v1\/tokens\/([^/]+)$/.exec(path);
  if (tokenDelMatch && method === "DELETE") {
    return handleRevokeToken(request, env, decodeSegment(tokenDelMatch[1]!));
  }

  // Package discovery endpoints
  if (method === "GET" && path === "/api/v1/packages") {
    return handleSearchPackages(request, env);
  }

  const pkgMatch = /^\/api\/v1\/packages\/([^/]+)$/.exec(path);
  if (pkgMatch && method === "GET") {
    return handlePackageInfo(env, decodeSegment(pkgMatch[1]!));
  }

  const ownersBaseMatch = /^\/api\/v1\/packages\/([^/]+)\/owners$/.exec(path);
  if (ownersBaseMatch) {
    const pkgName = decodeSegment(ownersBaseMatch[1]!);
    if (method === "GET") {
      return handleListOwners(env, pkgName);
    }
    if (method === "POST") {
      return handleAddOwner(request, env, pkgName);
    }
  }

  const ownerDelMatch = /^\/api\/v1\/packages\/([^/]+)\/owners\/([^/]+)$/.exec(path);
  if (ownerDelMatch && method === "DELETE") {
    return handleRemoveOwner(
      request,
      env,
      decodeSegment(ownerDelMatch[1]!),
      decodeSegment(ownerDelMatch[2]!),
    );
  }

  const publishMatch = /^\/api\/v1\/packages\/([^/]+)\/([^/]+)$/.exec(path);
  if (publishMatch && method === "PUT") {
    return handlePublish(
      request,
      env,
      decodeSegment(publishMatch[1]!),
      decodeSegment(publishMatch[2]!),
    );
  }

  const yankMatch = /^\/api\/v1\/packages\/([^/]+)\/([^/]+)\/(yank|unyank)$/.exec(path);
  if (yankMatch && method === "POST") {
    return handleYank(
      request,
      env,
      decodeSegment(yankMatch[1]!),
      decodeSegment(yankMatch[2]!),
      yankMatch[3] === "yank",
    );
  }

  throw new HttpError(404, "not_found", `Route ${method} ${path} not found`);
}

export default {
  async fetch(request: Request, env: Env): Promise<Response> {
    try {
      return await handleRequest(request, env);
    } catch (err) {
      if (err instanceof HttpError) {
        return jsonResponse({ error: err.code, message: err.message }, err.status, err.headers);
      }
      console.error("unhandled_worker_error", err instanceof Error ? err.stack ?? err.message : String(err));
      return jsonResponse({ error: "internal_error", message: "Internal server error" }, 500);
    }
  },
} satisfies ExportedHandler<Env>;
