import { isValidElement, useState, type ReactNode } from "react";
import ReactMarkdown from "react-markdown";
import { Link } from "react-router-dom";
import remarkGfm from "remark-gfm";
import type { TocItem } from "../generated/manifest.ts";
import { highlightCode } from "../lib/highlight.tsx";

function flattenText(node: ReactNode): string {
  if (typeof node === "string" || typeof node === "number") return String(node);
  if (Array.isArray(node)) return node.map(flattenText).join("");
  if (isValidElement<{ children?: ReactNode }>(node)) {
    return flattenText(node.props.children);
  }
  return "";
}

function slugifyHeading(text: string): string {
  return text
    .toLowerCase()
    .replace(/`([^`]+)`/g, "$1")
    .replace(/[^a-z0-9\s-]/g, "")
    .trim()
    .replace(/\s+/g, "-");
}

function CodeBlock({ className, rawCode }: { className?: string; rawCode: string }) {
  const [copied, setCopied] = useState(false);
  const metaRaw = (className ?? "").replace(/^language-/, "").trim();
  const [lang = "text", ...flags] = metaRaw.split(/\s+/);
  const badgeText = flags.join(" ");

  async function handleCopy() {
    try {
      await navigator.clipboard.writeText(rawCode);
      setCopied(true);
      window.setTimeout(() => setCopied(false), 1600);
    } catch {
      // ignore clipboard errors
    }
  }

  return (
    <div className="my-5 w-full min-w-0 overflow-hidden rounded-xl border border-neutral-700 bg-neutral-900">
      <div className="flex items-center justify-between gap-2 border-b border-neutral-700 bg-neutral-800 px-3.5 py-2">
        <div className="flex items-center gap-2 min-w-0">
          <span className="font-mono text-[11px] font-semibold uppercase tracking-wider text-agni-orange">
            {lang || "code"}
          </span>
          {badgeText ? (
            <span className="truncate rounded border border-neutral-600 bg-neutral-900/80 px-1.5 py-0.5 font-mono text-[10px] text-neutral-300">
              {badgeText}
            </span>
          ) : null}
        </div>
        <button
          type="button"
          onClick={() => void handleCopy()}
          className="inline-flex shrink-0 items-center gap-1 rounded-md border border-neutral-600 bg-neutral-800 px-2 py-0.5 text-[11px] font-medium text-neutral-200 hover:border-agni-orange hover:text-white transition"
        >
          {copied ? "Copied" : "Copy"}
        </button>
      </div>
      <pre className="w-full overflow-x-auto p-4 font-mono text-xs sm:text-[13px] leading-relaxed text-neutral-100">
        <code>{highlightCode(rawCode, lang)}</code>
      </pre>
    </div>
  );
}

export function DocMarkdown({
  content,
  toc = [],
  basePath = "/docs",
}: {
  content: string;
  toc?: readonly TocItem[];
  basePath?: string;
}) {
  // Use the generator's IDs even when React renders a heading more than once.
  const headingIds = new Map(toc.map(({ line, id }) => [line, id]));

  function headingId(line: number | undefined, children: ReactNode): string {
    return headingIds.get(line ?? 0) ?? (slugifyHeading(flattenText(children)) || "section");
  }

  return (
    <div className="doc-prose min-w-0 max-w-none text-text-secondary leading-7">
      <ReactMarkdown
        remarkPlugins={[remarkGfm]}
        components={{
          h1: ({ children }) => (
            <h1 className="font-display text-3xl sm:text-4xl font-bold tracking-tight text-text-primary mb-5">
              {children}
            </h1>
          ),
          h2: ({ node, children }) => {
            const id = headingId(node?.position?.start.line, children);
            return (
              <h2
                id={id}
                className="group scroll-mt-24 mt-10 mb-3 border-b border-border-subtle pb-2 font-display text-xl sm:text-2xl font-bold text-text-primary"
              >
                <a href={`#${id}`} className="hover:text-agni-orange transition">
                  {children}
                </a>
              </h2>
            );
          },
          h3: ({ node, children }) => {
            const id = headingId(node?.position?.start.line, children);
            return (
              <h3
                id={id}
                className="group scroll-mt-24 mt-7 mb-2.5 font-display text-lg font-semibold text-text-primary"
              >
                <a href={`#${id}`} className="hover:text-agni-orange transition">
                  {children}
                </a>
              </h3>
            );
          },
          h4: ({ children }) => (
            <h4 className="mt-5 mb-2 font-display text-base font-semibold text-text-primary">
              {children}
            </h4>
          ),
          p: ({ children }) => <p className="my-3.5 text-[15px] leading-7">{children}</p>,
          ul: ({ children }) => <ul className="my-3.5 list-disc space-y-1.5 pl-6 text-[15px]">{children}</ul>,
          ol: ({ children }) => <ol className="my-3.5 list-decimal space-y-1.5 pl-6 text-[15px]">{children}</ol>,
          li: ({ children }) => <li className="leading-7">{children}</li>,
          blockquote: ({ children }) => (
            <blockquote className="my-5 rounded-r-xl border-l-2 border-agni-orange bg-surface-elevated/70 px-4 py-3 text-sm text-text-secondary">
              {children}
            </blockquote>
          ),
          hr: () => <hr className="my-8 border-border-subtle" />,
          a: ({ href, children }) => {
            // Resolve actual links only. Examples, literal URLs and ABI names stay verbatim.
            const normalizedBase = basePath.replace(/\/+$/, "");
            const target = href
              ?.replace(/^\.\.\/manual\/README\.md(?=#|$)/, "/docs")
              .replace(/^\.\.\/manual\/([0-9]{2}-[a-z0-9-]+)\.md(?=#|$)/, "/docs/$1")
              .replace(/^\.\.\/tour\/README\.md(?=#|$)/, "/tour")
              .replace(/^\.\.\/tour\/([0-9]{2}-[a-z0-9-]+)\.md(?=#|$)/, "/tour/$1")
              .replace(/^\.\.\/std-index\.md(?=#|$)/, "/docs/std-index")
              .replace(
                /^\.\.\/(agents\/(?:(?!\.\.)[a-zA-Z0-9._/-])+\.md)(?=#|$)/,
                "https://github.com/willramanand/agni/blob/main/docs/$1",
              )
              .replace(
                /^\.\.\/(Agni_Language_Spec\.md)(?=#|$)/,
                "https://github.com/willramanand/agni/blob/main/docs/$1",
              )
              .replace(/^([0-9]{2}-[a-z0-9-]+)\.md(?=#|$)/, `${normalizedBase}/$1`)
              .replace(/^README\.md(?=#|$)/, normalizedBase);
            if (target?.startsWith("/") && !target.startsWith("//")) {
              return (
                <Link
                  to={target}
                  className="font-medium text-agni-orange underline decoration-agni-orange/40 underline-offset-2 hover:text-agni-crimson transition"
                >
                  {children}
                </Link>
              );
            }
            return (
              <a
                href={target}
                target={target?.startsWith("http") ? "_blank" : undefined}
                rel={target?.startsWith("http") ? "noreferrer" : undefined}
                className="font-medium text-agni-orange underline decoration-agni-orange/40 underline-offset-2 hover:text-agni-crimson transition"
              >
                {children}
              </a>
            );
          },
          table: ({ children }) => (
            <div className="my-5 overflow-x-auto rounded-xl border border-border-subtle">
              <table className="w-full border-collapse text-left text-sm">{children}</table>
            </div>
          ),
          thead: ({ children }) => (
            <thead className="bg-surface-muted/80 text-xs font-semibold uppercase tracking-wider text-text-primary">
              {children}
            </thead>
          ),
          th: ({ children }) => <th className="border-b border-border-subtle px-4 py-2.5">{children}</th>,
          td: ({ children }) => <td className="border-b border-border-subtle/60 px-4 py-2.5 align-top">{children}</td>,
          pre: ({ children }) => {
            if (isValidElement<{ className?: string; children?: ReactNode }>(children)) {
              const rawCode = flattenText(children.props.children).replace(/\n$/, "");
              return <CodeBlock className={children.props.className} rawCode={rawCode} />;
            }
            return <pre className="my-4 overflow-x-auto rounded-xl bg-neutral-900 p-4 text-xs">{children}</pre>;
          },
          code: ({ className, children }) => {
            if (className) {
              return <code className={className}>{children}</code>;
            }
            return (
              <code className="rounded-md border border-border-subtle/80 bg-surface-muted px-1.5 py-0.5 font-mono text-[13px] text-text-primary">
                {children}
              </code>
            );
          },
        }}
      >
        {content}
      </ReactMarkdown>
    </div>
  );
}
