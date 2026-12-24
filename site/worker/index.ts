import { ROUTE_META } from "../src/generated/route-meta.ts";
import { isKnownSpaRoute, normalizePathname } from "./routes.ts";

interface Env {
  ASSETS: {
    fetch(request: Request): Promise<Response>;
  };
}

function escapeAttr(s: string): string {
  return s
    .replace(/&/g, "&amp;")
    .replace(/"/g, "&quot;")
    .replace(/</g, "&lt;")
    .replace(/>/g, "&gt;");
}

function injectSeoHtml(html: string, pathname: string, isNotFound: boolean): string {
  const normalized = normalizePathname(pathname);
  const meta = isNotFound
    ? {
        title: "Page Not Found — Agni",
        description: "The requested Agni documentation page could not be found.",
        kind: "article" as const,
      }
    : (ROUTE_META[normalized] ?? ROUTE_META["/"]!);
  const canonical = `https://agnilang.org${normalized === "/" ? "/" : normalized}`;
  const ogImage = "https://agnilang.org/og-card.png";

  const jsonLd =
    !isNotFound && meta.kind === "home"
      ? {
          "@context": "https://schema.org",
          "@type": "SoftwareApplication",
          name: "Agni Programming Language",
          applicationCategory: "DeveloperApplication",
          operatingSystem: "Windows x64, Linux x64",
          url: "https://agnilang.org/",
          description: meta.description,
          sameAs: ["https://github.com/willramanand/agni", "https://pkg.agnilang.org/"],
        }
      : {
          "@context": "https://schema.org",
          "@type": "TechArticle",
          headline: meta.title,
          description: meta.description,
          url: canonical,
          image: ogImage,
          publisher: {
            "@type": "Organization",
            name: "Agni",
            url: "https://agnilang.org/",
          },
        };

  const headTags = [
    isNotFound
      ? `<meta name="robots" content="noindex" />`
      : `<link rel="canonical" href="${escapeAttr(canonical)}" />`,
    `<meta property="og:site_name" content="Agni" />`,
    `<meta property="og:type" content="${meta.kind === "home" && !isNotFound ? "website" : "article"}" />`,
    `<meta property="og:title" content="${escapeAttr(meta.title)}" />`,
    `<meta property="og:description" content="${escapeAttr(meta.description)}" />`,
    `<meta property="og:url" content="${escapeAttr(canonical)}" />`,
    `<meta property="og:image" content="${ogImage}" />`,
    `<meta property="og:image:width" content="1200" />`,
    `<meta property="og:image:height" content="630" />`,
    `<meta name="twitter:card" content="summary_large_image" />`,
    `<meta name="twitter:title" content="${escapeAttr(meta.title)}" />`,
    `<meta name="twitter:description" content="${escapeAttr(meta.description)}" />`,
    `<meta name="twitter:image" content="${ogImage}" />`,
    `<script type="application/ld+json">${JSON.stringify(jsonLd).replace(/</g, "\\u003c")}</script>`,
  ].join("\n    ");

  let out = html.replace(/<title>[^<]*<\/title>/, `<title>${escapeAttr(meta.title)}</title>`);
  out = out.replace(
    /<meta\s+name="description"\s+content="[^"]*"\s*\/>/,
    `<meta name="description" content="${escapeAttr(meta.description)}" />`,
  );
  out = out.replace("</head>", `    ${headTags}\n  </head>`);
  return out;
}

export default {
  async fetch(request: Request, env: Env): Promise<Response> {
    const url = new URL(request.url);
    if (url.hostname === "www.agnilang.org") {
      url.hostname = "agnilang.org";
      return Response.redirect(url.toString(), 301);
    }

    const res = await env.ASSETS.fetch(request);
    const ct = res.headers.get("content-type") ?? "";
    if (
      ct.includes("text/html") &&
      (request.method === "GET" || request.method === "HEAD")
    ) {
      const isNotFound = !isKnownSpaRoute(url.pathname);
      const html = await res.text();
      const injected = injectSeoHtml(html, url.pathname, isNotFound);
      const headers = new Headers(res.headers);
      headers.delete("content-length");
      headers.delete("etag");
      headers.set("x-content-type-options", "nosniff");
      return new Response(request.method === "HEAD" ? null : injected, {
        status: isNotFound ? 404 : res.status,
        statusText: isNotFound ? "Not Found" : res.statusText,
        headers,
      });
    }
    return res;
  },
};
