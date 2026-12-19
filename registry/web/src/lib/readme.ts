import type { Root, RootContent } from "hast";
import type { PackageDetailResponse } from "../api/types.ts";
import { isSafeHttpUrl } from "./format.ts";

type Source = Pick<PackageDetailResponse["package"], "name" | "repository" | "official">;

// Official archives ship absolute links. Resolve relative references left in older
// READMEs against the published tag, never against the registry's own /packages/ URL.
export function readmeUrl(raw: string | undefined, pkg: Source, version?: string, image = false) {
  if (!raw) return;
  if (isSafeHttpUrl(raw)) return raw;
  if (!image && raw.startsWith("#")) return `#readme-${raw.slice(1)}`;
  if (/^[/?]|^[a-z][a-z\d+.-]*:|\\/i.test(raw)) return;

  const repo = pkg.repository.match(/^https:\/\/github\.com\/([\w.-]+\/[\w.-]+?)(?:\.git)?\/?$/i)?.[1];
  if (!repo) return;
  let ref = "HEAD";
  let dir = "";
  if (repo.toLowerCase() === "willramanand/agni-packages") {
    if (!pkg.official || !version) return;
    ref = `packages-v${encodeURIComponent(version)}`;
    const binding = /^rhift_(d3d12|vulkan)$/.exec(pkg.name);
    dir = binding ? `packages/rhift/bindings/${binding[1]}/` : `packages/${encodeURIComponent(pkg.name)}/`;
  }
  const kind = raw.split(/[?#]/)[0]?.endsWith("/") ? "tree" : "blob";
  const root = image ? `https://raw.githubusercontent.com/${repo}/${ref}/`
    : `https://github.com/${repo}/${kind}/${ref}/`;
  const resolved = new URL(raw, root + dir);
  if (resolved.href.startsWith(root)) return resolved.href;
}

function plainText(node: RootContent): string {
  if (node.type === "text") return node.value;
  return node.type === "element" ? node.children.map(plainText).join("") : "";
}

// Use a fresh set per Markdown document. Inline code and emphasis contribute their text.
export function readmeHeadings() {
  return (root: Root) => {
    const seen = new Map<string, number>();
    function visit(node: RootContent) {
      if (node.type !== "element") return;
      if (/^h[1-6]$/.test(node.tagName)) {
        const slug = plainText(node).trim().toLowerCase()
          .replace(/[^\p{L}\p{N}\p{M}\s_-]/gu, "").replace(/\s/g, "-");
        let id = `readme-${slug}`;
        const base = id;
        let suffix = seen.get(base) ?? 0;
        while (seen.has(id)) id = `${base}-${++suffix}`;
        seen.set(base, suffix);
        if (id !== base) seen.set(id, 0);
        node.properties.id = id;
      } else {
        node.children.forEach(visit);
      }
    }
    root.children.forEach(visit);
  };
}
