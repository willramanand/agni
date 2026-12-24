import { utf8ToBytes } from "@noble/hashes/utils.js";
import { applyD1Migrations, env } from "cloudflare:test";
import { vi } from "vitest";

export interface TarBuildEntry {
  name: string;
  nameBytes?: Uint8Array;
  content?: Uint8Array | string;
  typeflag?: string; // '0' file, '5' dir, '2' symlink, '1' hardlink, 'x' pax, 'g' pax global
  sizeOverride?: number;
}

function writeAscii(buf: Uint8Array, start: number, len: number, value: string): void {
  const enc = utf8ToBytes(value);
  const n = Math.min(len, enc.byteLength);
  buf.set(enc.subarray(0, n), start);
}

function writeOctal(buf: Uint8Array, start: number, len: number, value: number): void {
  const s = value.toString(8).padStart(len - 1, "0");
  writeAscii(buf, start, len - 1, s);
  buf[start + len - 1] = 0;
}

export function buildRawTar(entries: readonly TarBuildEntry[]): Uint8Array {
  const blocks: Uint8Array[] = [];
  for (const entry of entries) {
    const rawContent =
      entry.content === undefined
        ? new Uint8Array(0)
        : typeof entry.content === "string"
          ? utf8ToBytes(entry.content)
          : entry.content;
    const typeflag = entry.typeflag ?? "0";
    const size = entry.sizeOverride ?? (typeflag === "5" ? 0 : rawContent.byteLength);

    const hdr = new Uint8Array(512);
    // Split ustar prefix if needed and <= 255
    if (entry.nameBytes) {
      hdr.set(entry.nameBytes.subarray(0, 100), 0);
    } else if (entry.name.length <= 100) {
      writeAscii(hdr, 0, 100, entry.name);
    } else {
      const slash = entry.name.lastIndexOf("/", 155);
      if (slash > 0 && entry.name.length - slash - 1 <= 100) {
        writeAscii(hdr, 345, 155, entry.name.slice(0, slash));
        writeAscii(hdr, 0, 100, entry.name.slice(slash + 1));
      } else {
        writeAscii(hdr, 0, 100, entry.name);
      }
    }
    writeAscii(hdr, 100, 8, typeflag === "5" ? "0000755\0" : "0000644\0");
    writeAscii(hdr, 108, 8, "0000000\0");
    writeAscii(hdr, 116, 8, "0000000\0");
    writeOctal(hdr, 124, 12, size);
    writeOctal(hdr, 136, 12, 0);
    for (let i = 148; i < 156; i++) {
      hdr[i] = 0x20;
    }
    hdr[156] = typeflag.charCodeAt(0);
    writeAscii(hdr, 257, 6, "ustar\0");
    writeAscii(hdr, 263, 2, "00");

    let sum = 0;
    for (let i = 0; i < 512; i++) {
      sum += hdr[i]!;
    }
    writeAscii(hdr, 148, 7, sum.toString(8).padStart(6, "0") + "\0");
    hdr[155] = 0x20;
    blocks.push(hdr);

    if (rawContent.byteLength > 0) {
      const padded = Math.ceil(rawContent.byteLength / 512) * 512;
      const body = new Uint8Array(padded);
      body.set(rawContent, 0);
      blocks.push(body);
    }
  }
  // Two 512B EOF zero blocks.
  blocks.push(new Uint8Array(1024));

  let total = 0;
  for (const b of blocks) total += b.byteLength;
  const out = new Uint8Array(total);
  let off = 0;
  for (const b of blocks) {
    out.set(b, off);
    off += b.byteLength;
  }
  return out;
}

export async function gzipBytes(raw: Uint8Array): Promise<Uint8Array<ArrayBuffer>> {
  const stream = new ReadableStream<Uint8Array>({
    start(controller) {
      controller.enqueue(raw);
      controller.close();
    },
  }).pipeThrough(
    new CompressionStream("gzip") as unknown as TransformStream<Uint8Array, Uint8Array>,
  );
  const reader = stream.getReader();
  const chunks: Uint8Array[] = [];
  let total = 0;
  while (true) {
    const { done, value } = await reader.read();
    if (done) break;
    if (value) {
      chunks.push(value);
      total += value.byteLength;
    }
  }
  const out = new Uint8Array(new ArrayBuffer(total));
  let off = 0;
  for (const ch of chunks) {
    out.set(ch, off);
    off += ch.byteLength;
  }
  return out;
}

export async function buildPackageTarGz(entries: readonly TarBuildEntry[]): Promise<Uint8Array<ArrayBuffer>> {
  return gzipBytes(buildRawTar(entries));
}

export async function setupCleanDbAndStorage(): Promise<void> {
  await applyD1Migrations(env.DB, env.TEST_MIGRATIONS);
  await env.DB.batch([
    env.DB.prepare("DELETE FROM oidc_nonces"),
    env.DB.prepare("DELETE FROM trusted_publishers"),
    env.DB.prepare("DELETE FROM owner_invitations"),
    env.DB.prepare("DELETE FROM org_members"),
    env.DB.prepare("DELETE FROM organizations"),
    env.DB.prepare("DELETE FROM audit_logs"),
    env.DB.prepare("DELETE FROM advisories"),
    env.DB.prepare("DELETE FROM package_deprecations"),
    env.DB.prepare("DELETE FROM doc_builds"),
    env.DB.prepare("DELETE FROM download_buckets"),
    env.DB.prepare("DELETE FROM catalog_corrections"),
    env.DB.prepare("DELETE FROM audit_log"),
    env.DB.prepare("DELETE FROM rate_limits"),
    env.DB.prepare("DELETE FROM device_flows"),
    env.DB.prepare("DELETE FROM oauth_codes"),
    env.DB.prepare("DELETE FROM oauth_states"),
    env.DB.prepare("DELETE FROM reverse_deps"),
    env.DB.prepare("DELETE FROM owners"),
    env.DB.prepare("DELETE FROM versions"),
    env.DB.prepare("DELETE FROM packages"),
    env.DB.prepare("DELETE FROM tokens"),
    env.DB.prepare("DELETE FROM users"),
  ]);
  const list = await env.STATIC_BUCKET.list();
  if (list.objects.length > 0) {
    await env.STATIC_BUCKET.delete(list.objects.map((o: R2Object) => o.key));
  }
  const cache = typeof caches !== "undefined" ? (caches as unknown as { default?: Cache }).default : undefined;
  if (cache) {
    await Promise.allSettled([
      cache.delete(new Request("https://pkg.agnilang.org/logo.png", { method: "GET" })),
      cache.delete(new Request("https://pkg.agnilang.org/favicon.ico", { method: "GET" })),
    ]);
  }
}

export async function seedUserAndToken(
  githubId: number,
  githubLogin: string,
  scopes: ("publish" | "yank" | "owner")[] = ["publish", "yank", "owner"],
  githubCreatedAt: string | null = null,
): Promise<{ userId: number; token: string; tokenId: number }> {
  const now = new Date().toISOString();
  await env.DB.prepare(
    `INSERT INTO users (github_id, github_login, display_name, github_created_at, created_at, updated_at)
     VALUES (?1, ?2, ?2, ?3, ?4, ?4)
     ON CONFLICT(github_id) DO UPDATE SET github_login = excluded.github_login, github_created_at = excluded.github_created_at`,
  )
    .bind(githubId, githubLogin, githubCreatedAt, now)
    .run();
  const user = await env.DB.prepare("SELECT id FROM users WHERE github_id = ?1")
    .bind(githubId)
    .first<{ id: number }>();
  if (!user) throw new Error("failed to seed user");

  const { mintApiToken } = await import("../src/auth.js");
  const minted = await mintApiToken(env, user.id, "test-token", scopes, 30, "test-ip");
  return { userId: user.id, token: minted.token, tokenId: minted.id };
}

export function mockGitHubFetch(
  responder: (url: string, init?: RequestInit) => Response | Promise<Response> | null,
): void {
  vi.restoreAllMocks();
  vi.spyOn(globalThis, "fetch").mockImplementation(async (input, init) => {
    const url = typeof input === "string" ? input : input instanceof URL ? input.toString() : input.url;
    const res = await responder(url, init);
    if (res) return res;
    throw new Error(`unexpected outbound fetch in test: ${url}`);
  });
}

export function mockGitHubOAuth(githubId: number, login: string): void {
  mockGitHubFetch((url) => {
    if (url === "https://github.com/login/oauth/access_token") {
      return new Response(
        JSON.stringify({ access_token: `ghu_mock_${login}`, token_type: "bearer", scope: "read:user" }),
        { status: 200, headers: { "content-type": "application/json" } },
      );
    }
    if (url === "https://api.github.com/user") {
      return new Response(JSON.stringify({ id: githubId, login, name: login }), {
        status: 200,
        headers: { "content-type": "application/json" },
      });
    }
    return null;
  });
}
