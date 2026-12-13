import { SELF } from "cloudflare:test";
import { beforeEach, describe, expect, it } from "vitest";
import { buildPackageTarGz, seedUserAndToken, setupCleanDbAndStorage } from "./helpers.js";

describe("registry web UI and static assets", () => {
  beforeEach(async () => {
    await setupCleanDbAndStorage();
  });

  it("serves embedded Clynx PNG logo at /logo.png and /favicon.ico", async () => {
    for (const path of ["/logo.png", "/favicon.ico"]) {
      const resp = await SELF.fetch(`https://pkg.willram.dev${path}`);
      expect(resp.status).toBe(200);
      expect(resp.headers.get("content-type")).toBe("image/png");
      const bytes = new Uint8Array(await resp.arrayBuffer());
      expect(bytes.byteLength).toBe(147973);
      expect(Array.from(bytes.subarray(0, 8))).toEqual([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]);
    }

    const appJs = await SELF.fetch("https://pkg.willram.dev/app.js");
    expect(appJs.status).toBe(200);
    expect(appJs.headers.get("content-type")).toContain("application/javascript");
  });

  it("renders landing page, package detail with yanked badge + SHA-256, and 404 on unknown package", async () => {
    const alice = await seedUserAndToken(3001, "alice", ["publish", "yank"]);

    const gz1 = await buildPackageTarGz([
      {
        name: "clynx.toml",
        content:
          '[package]\nname = "knot"\nversion = "0.1.0"\ndescription = "Fast auth crate"\nlicense = "MIT"\n',
      },
      { name: "src/lib.cx", content: "module lib;\n" },
    ]);
    const r1 = await SELF.fetch("https://pkg.willram.dev/api/v1/packages/knot/0.1.0", {
      method: "PUT",
      headers: { authorization: `Bearer ${alice.token}` },
      body: gz1,
    });
    expect(r1.status).toBe(201);
    const { archive_sha256: sha1 } = (await r1.json()) as { archive_sha256: string };

    const gz2 = await buildPackageTarGz([
      {
        name: "clynx.toml",
        content:
          '[package]\nname = "knot"\nversion = "0.2.0"\ndescription = "Fast auth crate"\nlicense = "MIT"\n',
      },
      { name: "src/lib.cx", content: "module lib;\n" },
    ]);
    const r2 = await SELF.fetch("https://pkg.willram.dev/api/v1/packages/knot/0.2.0", {
      method: "PUT",
      headers: { authorization: `Bearer ${alice.token}` },
      body: gz2,
    });
    expect(r2.status).toBe(201);

    const yankResp = await SELF.fetch("https://pkg.willram.dev/api/v1/packages/knot/0.1.0/yank", {
      method: "POST",
      headers: { authorization: `Bearer ${alice.token}`, "content-type": "application/json" },
      body: JSON.stringify({ reason: "superseded by 0.2.0" }),
    });
    expect(yankResp.status).toBe(200);

    const home = await SELF.fetch("https://pkg.willram.dev/");
    expect(home.status).toBe(200);
    expect(home.headers.get("content-type")).toContain("text/html");
    expect(home.headers.get("content-security-policy")).toContain(
      "default-src 'self'; img-src 'self' data:; style-src 'unsafe-inline'",
    );
    const homeHtml = await home.text();
    expect(homeHtml).toContain("/logo.png");
    expect(homeHtml).toContain('id="pkg-search"');
    expect(homeHtml).toContain("clynx add knot");

    const detail = await SELF.fetch("https://pkg.willram.dev/packages/knot");
    expect(detail.status).toBe(200);
    expect(detail.headers.get("content-security-policy")).toContain(
      "default-src 'self'; img-src 'self' data:; style-src 'unsafe-inline'",
    );
    const detailHtml = await detail.text();
    expect(detailHtml).toContain("clynx add knot");
    expect(detailHtml).toContain(sha1);
    expect(detailHtml).toContain("YANKED");
    expect(detailHtml).toContain("superseded by 0.2.0");
    expect(detailHtml).toContain("0.2.0");

    const notFound = await SELF.fetch("https://pkg.willram.dev/packages/missing_pkg");
    expect(notFound.status).toBe(404);
    expect(await notFound.text()).toContain("Package not found");
  });

  it("strictly escapes HTML/XSS payloads in package descriptions, yank reasons, URLs, and queries", async () => {
    const alice = await seedUserAndToken(3002, "alice", ["publish", "yank"]);
    const xssPayload = `<script>alert('xss')</script><img src=x onerror="alert(1)"> & more`;
    const toml = `[package]
name = "xss_test"
version = "0.1.0"
description = ${JSON.stringify(xssPayload)}
repository = "javascript:alert(1)"
license = "MIT<script>"
`;
    const gz = await buildPackageTarGz([
      { name: "clynx.toml", content: toml },
      { name: "src/lib.cx", content: "module lib;\n" },
    ]);
    const pub = await SELF.fetch("https://pkg.willram.dev/api/v1/packages/xss_test/0.1.0", {
      method: "PUT",
      headers: { authorization: `Bearer ${alice.token}` },
      body: gz,
    });
    expect(pub.status).toBe(201);

    const home = await SELF.fetch("https://pkg.willram.dev/?q=%3Cscript%3Ebad()%3C/script%3E");
    const homeHtml = await home.text();
    expect(homeHtml).not.toContain("<script>bad()");
    expect(homeHtml).toContain("&lt;script&gt;bad()&lt;/script&gt;");

    const allHome = await SELF.fetch("https://pkg.willram.dev/");
    const allHomeHtml = await allHome.text();
    expect(allHomeHtml).not.toContain("<script>alert");
    expect(allHomeHtml).not.toContain("onerror=\"alert");
    expect(allHomeHtml).toContain("&lt;script&gt;alert(&#39;xss&#39;)&lt;/script&gt;");
    expect(allHomeHtml).toContain("&quot;alert(1)&quot;");
    expect(allHomeHtml).toContain("&amp; more");

    const detail = await SELF.fetch("https://pkg.willram.dev/packages/xss_test");
    const detailHtml = await detail.text();
    expect(detailHtml).not.toContain("<script>alert");
    expect(detailHtml).not.toContain("javascript:alert(1)");
    expect(detailHtml).toContain("&lt;script&gt;alert(&#39;xss&#39;)&lt;/script&gt;");
  });
});
