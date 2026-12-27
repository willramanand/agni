import type { RoutePage } from "../generated/route-inventory.ts";

export const SITE_ORIGIN = "https://agnilang.org";
export const OG_IMAGE_URL = "https://agnilang.org/og-card.png";

export type SeoDecision =
  | { status: 200; page: RoutePage }
  | { status: 200; versioned: { pathname: string; version: string; subPath?: string } }
  | { status: 404; pathname?: string };

export interface PageHead {
  title: string;
  description: string;
  canonical?: string;
  robots?: string;
  og?: {
    siteName: string;
    type: "website" | "article";
    title: string;
    description: string;
    url: string;
    image: string;
    imageWidth: number;
    imageHeight: number;
    imageAlt: string;
  };
  twitter?: {
    card: "summary_large_image";
    title: string;
    description: string;
    image: string;
  };
  jsonLd?: unknown;
}

function escapeHtml(value: string): string {
  return value
    .replace(/&/g, "&amp;")
    .replace(/"/g, "&quot;")
    .replace(/</g, "&lt;")
    .replace(/>/g, "&gt;");
}

function serializeJsonLd(data: unknown): string {
  return JSON.stringify(data).replace(/</g, "\\u003c");
}

function buildBreadcrumbList(page: RoutePage): Record<string, unknown> {
  return {
    "@type": "BreadcrumbList",
    itemListElement: page.breadcrumbs.map((crumb, index) => ({
      "@type": "ListItem",
      position: index + 1,
      name: crumb.label,
      item: `${SITE_ORIGIN}${crumb.path}`,
    })),
  };
}

function buildMainEntity(page: RoutePage, canonical: string): Record<string, unknown> {
  if (page.kind === "hub") {
    return {
      "@type": "CollectionPage",
      "@id": `${canonical}#page`,
      url: canonical,
      name: page.heading,
      description: page.description,
      inLanguage: "en",
    };
  }
  if (page.kind === "tool") {
    return {
      "@type": "WebPage",
      "@id": `${canonical}#page`,
      url: canonical,
      name: page.heading,
      description: page.description,
      inLanguage: "en",
    };
  }
  if (page.kind === "example") {
    const entity: Record<string, unknown> = {
      "@type": "SoftwareSourceCode",
      "@id": `${canonical}#example`,
      name: page.heading,
      description: page.description,
      programmingLanguage: "Agni",
      url: canonical,
    };
    if (page.sourceUrl) {
      entity.codeRepository = page.sourceUrl;
    }
    return entity;
  }
  return {
    "@type": "TechArticle",
    "@id": `${canonical}#article`,
    headline: page.title,
    name: page.heading,
    description: page.description,
    url: canonical,
    inLanguage: "en",
    image: OG_IMAGE_URL,
  };
}

export function buildPageHead(decision: SeoDecision): PageHead {
  if (decision.status === 404) {
    return {
      title: "Page Not Found — Agni",
      description: "The requested Agni page could not be found.",
      robots: "noindex",
    };
  }

  if ("versioned" in decision) {
    const { version, subPath } = decision.versioned;
    const suffix = subPath && subPath !== "/" ? ` (${subPath})` : "";
    return {
      title: `v${version} Snapshot — Agni`,
      description: `Version wayfinding for Agni v${version}${suffix}. Compare with the current documentation or inspect the pinned GitHub tag.`,
      robots: "noindex",
    };
  }

  const { page } = decision;
  const canonical = `${SITE_ORIGIN}${page.path}`;

  if (page.kind === "home") {
    return {
      title: page.title,
      description: page.description,
      canonical,
      og: {
        siteName: "Agni",
        type: "website",
        title: page.title,
        description: page.description,
        url: canonical,
        image: OG_IMAGE_URL,
        imageWidth: 1200,
        imageHeight: 630,
        imageAlt: "Agni — Systems Programming Language",
      },
      twitter: {
        card: "summary_large_image",
        title: page.title,
        description: page.description,
        image: OG_IMAGE_URL,
      },
      jsonLd: {
        "@context": "https://schema.org",
        "@graph": [
          {
            "@type": "WebSite",
            "@id": `${SITE_ORIGIN}/#website`,
            url: `${SITE_ORIGIN}/`,
            name: "Agni",
            alternateName: "Agni Programming Language",
            inLanguage: "en",
            about: { "@id": `${SITE_ORIGIN}/#language` },
          },
          {
            "@type": "ComputerLanguage",
            "@id": `${SITE_ORIGIN}/#language`,
            name: "Agni",
            url: `${SITE_ORIGIN}/`,
            description:
              "Agni is a systems programming language that compiles to native code with LLVM.",
          },
          {
            "@type": "SoftwareSourceCode",
            "@id": `${SITE_ORIGIN}/#toolchain-source`,
            name: "Agni compiler and toolchain",
            codeRepository: "https://github.com/willramanand/agni",
            about: { "@id": `${SITE_ORIGIN}/#language` },
          },
        ],
      },
    };
  }

  const ogType: "website" | "article" =
    page.kind === "hub" || page.kind === "tool" ? "website" : "article";

  const mainEntity = buildMainEntity(page, canonical);
  const graph: Record<string, unknown>[] = [];
  if (page.breadcrumbs.length > 1) {
    graph.push(buildBreadcrumbList(page));
  }
  graph.push(mainEntity);

  const jsonLd =
    graph.length > 1
      ? { "@context": "https://schema.org", "@graph": graph }
      : { "@context": "https://schema.org", ...mainEntity };

  return {
    title: page.title,
    description: page.description,
    canonical,
    robots: page.index ? undefined : "noindex",
    og: {
      siteName: "Agni",
      type: ogType,
      title: page.title,
      description: page.description,
      url: canonical,
      image: OG_IMAGE_URL,
      imageWidth: 1200,
      imageHeight: 630,
      imageAlt: page.heading,
    },
    twitter: {
      card: "summary_large_image",
      title: page.title,
      description: page.description,
      image: OG_IMAGE_URL,
    },
    jsonLd,
  };
}

export function renderHeadHtml(head: PageHead): string {
  const tags: string[] = [
    `<title data-agni-seo="1">${escapeHtml(head.title)}</title>`,
    `<meta data-agni-seo="1" name="description" content="${escapeHtml(head.description)}" />`,
  ];

  if (head.robots) {
    tags.push(`<meta data-agni-seo="1" name="robots" content="${escapeHtml(head.robots)}" />`);
  }
  if (head.canonical) {
    tags.push(`<link data-agni-seo="1" rel="canonical" href="${escapeHtml(head.canonical)}" />`);
  }
  if (head.og) {
    tags.push(
      `<meta data-agni-seo="1" property="og:site_name" content="${escapeHtml(head.og.siteName)}" />`,
      `<meta data-agni-seo="1" property="og:type" content="${escapeHtml(head.og.type)}" />`,
      `<meta data-agni-seo="1" property="og:title" content="${escapeHtml(head.og.title)}" />`,
      `<meta data-agni-seo="1" property="og:description" content="${escapeHtml(head.og.description)}" />`,
      `<meta data-agni-seo="1" property="og:url" content="${escapeHtml(head.og.url)}" />`,
      `<meta data-agni-seo="1" property="og:image" content="${escapeHtml(head.og.image)}" />`,
      `<meta data-agni-seo="1" property="og:image:width" content="${head.og.imageWidth}" />`,
      `<meta data-agni-seo="1" property="og:image:height" content="${head.og.imageHeight}" />`,
      `<meta data-agni-seo="1" property="og:image:alt" content="${escapeHtml(head.og.imageAlt)}" />`,
    );
  }
  if (head.twitter) {
    tags.push(
      `<meta data-agni-seo="1" name="twitter:card" content="${escapeHtml(head.twitter.card)}" />`,
      `<meta data-agni-seo="1" name="twitter:title" content="${escapeHtml(head.twitter.title)}" />`,
      `<meta data-agni-seo="1" name="twitter:description" content="${escapeHtml(head.twitter.description)}" />`,
      `<meta data-agni-seo="1" name="twitter:image" content="${escapeHtml(head.twitter.image)}" />`,
    );
  }
  if (head.jsonLd !== undefined) {
    tags.push(
      `<script data-agni-seo="1" type="application/ld+json">${serializeJsonLd(head.jsonLd)}</script>`,
    );
  }

  return tags.join("\n    ");
}

function appendManagedMeta(headEl: HTMLHeadElement, attrs: Record<string, string>) {
  const meta = document.createElement("meta");
  meta.setAttribute("data-agni-seo", "1");
  for (const [k, v] of Object.entries(attrs)) {
    meta.setAttribute(k, v);
  }
  headEl.appendChild(meta);
}

export function applyDocumentHead(head: PageHead): void {
  if (typeof document === "undefined") return;
  const headEl = document.head;

  document.title = head.title;

  let descEl = headEl.querySelector<HTMLMetaElement>('meta[name="description"]');
  if (!descEl) {
    descEl = document.createElement("meta");
    descEl.setAttribute("name", "description");
    descEl.setAttribute("data-agni-seo", "1");
    headEl.appendChild(descEl);
  }
  descEl.setAttribute("content", head.description);

  // Remove all previously managed SEO tags except the single title and description elements.
  for (const node of headEl.querySelectorAll("[data-agni-seo]")) {
    if (node.tagName === "TITLE" || node === descEl) continue;
    node.remove();
  }

  if (head.robots) {
    appendManagedMeta(headEl, { name: "robots", content: head.robots });
  }
  if (head.canonical) {
    const link = document.createElement("link");
    link.setAttribute("data-agni-seo", "1");
    link.setAttribute("rel", "canonical");
    link.setAttribute("href", head.canonical);
    headEl.appendChild(link);
  }
  if (head.og) {
    appendManagedMeta(headEl, { property: "og:site_name", content: head.og.siteName });
    appendManagedMeta(headEl, { property: "og:type", content: head.og.type });
    appendManagedMeta(headEl, { property: "og:title", content: head.og.title });
    appendManagedMeta(headEl, { property: "og:description", content: head.og.description });
    appendManagedMeta(headEl, { property: "og:url", content: head.og.url });
    appendManagedMeta(headEl, { property: "og:image", content: head.og.image });
    appendManagedMeta(headEl, { property: "og:image:width", content: String(head.og.imageWidth) });
    appendManagedMeta(headEl, { property: "og:image:height", content: String(head.og.imageHeight) });
    appendManagedMeta(headEl, { property: "og:image:alt", content: head.og.imageAlt });
  }
  if (head.twitter) {
    appendManagedMeta(headEl, { name: "twitter:card", content: head.twitter.card });
    appendManagedMeta(headEl, { name: "twitter:title", content: head.twitter.title });
    appendManagedMeta(headEl, { name: "twitter:description", content: head.twitter.description });
    appendManagedMeta(headEl, { name: "twitter:image", content: head.twitter.image });
  }
  if (head.jsonLd !== undefined) {
    const script = document.createElement("script");
    script.setAttribute("data-agni-seo", "1");
    script.setAttribute("type", "application/ld+json");
    script.textContent = serializeJsonLd(head.jsonLd);
    headEl.appendChild(script);
  }
}
