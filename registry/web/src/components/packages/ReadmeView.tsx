import { useCopyFeedback } from "../../lib/useCopyFeedback";
import type { ReactNode } from "react";
import ReactMarkdown from "react-markdown";
import remarkGfm from "remark-gfm";
import { useToast } from "../../context/ToastContext.tsx";
import type { PackageDetailResponse } from "../../api/types.ts";
import { readmeHeadings, readmeUrl } from "../../lib/readme.ts";
import { highlightCode } from "../../lib/highlight.tsx";
import { CheckIcon, CopyIcon } from "../ui/Icons.tsx";

function extractText(node: ReactNode): string {
  if (typeof node === "string" || typeof node === "number") {
    return String(node);
  }
  if (Array.isArray(node)) {
    return node.map(extractText).join("");
  }
  if (node && typeof node === "object" && "props" in node) {
    const props = (node as { props?: { children?: ReactNode } }).props;
    return extractText(props?.children);
  }
  return "";
}

function CodeBlock({ language, code }: { language: string; code: string }) {
  const [copied, setCopied] = useCopyFeedback<boolean>(false, 1600);
  const { pushToast } = useToast();

  async function handleCopy() {
    try {
      if (navigator.clipboard && typeof navigator.clipboard.writeText === "function") {
        await navigator.clipboard.writeText(code);
      }
      setCopied(true);
      pushToast("Code copied", "success");
    } catch {
      pushToast("Copy failed", "error");
    }
  }

  return (
    <div className="my-4 w-full min-w-0 overflow-hidden rounded-xl border border-neutral-700 bg-neutral-900">
      <div className="flex items-center justify-between gap-2 border-b border-neutral-700 bg-neutral-800 px-3.5 py-2">
        <span className="font-mono text-[11px] uppercase tracking-wider text-neutral-400">
          {language || "code"}
        </span>
        <button
          type="button"
          onClick={() => void handleCopy()}
          className="inline-flex items-center gap-1 rounded-md border border-neutral-600 bg-neutral-800 px-2 py-0.5 text-[11px] font-medium text-neutral-200 hover:text-white hover:border-agni-orange transition"
        >
          {copied ? (
            <>
              <CheckIcon className="h-3 w-3 text-emerald-400" />
              <span>Copied</span>
            </>
          ) : (
            <>
              <CopyIcon className="h-3 w-3" />
              <span>Copy</span>
            </>
          )}
        </button>
      </div>
      <pre className="w-full overflow-x-auto p-4 font-mono text-xs sm:text-[13px] leading-relaxed text-neutral-100">
        <code>{highlightCode(code, language)}</code>
      </pre>
    </div>
  );
}

interface ReadmeProps {
  markdown: string;
  pkg: PackageDetailResponse["package"];
  version?: string;
}

export function ReadmeView({ markdown, pkg, version }: ReadmeProps) {
  return (
    <article className="min-w-0 break-words text-sm leading-relaxed text-text-secondary">
      <ReactMarkdown
        remarkPlugins={[remarkGfm]}
        rehypePlugins={[readmeHeadings]}
        components={{
          h1: ({ children, id }) => (
            <h1 id={id} className="scroll-mt-20 font-display text-2xl font-bold text-text-primary border-b border-border-subtle pb-2 mb-4 mt-6 first:mt-0">
              {children}
            </h1>
          ),
          h2: ({ children, id }) => (
            <h2 id={id} className="scroll-mt-20 font-display text-xl font-bold text-text-primary border-b border-border-subtle/70 pb-1.5 mb-3 mt-7 first:mt-0">
              {children}
            </h2>
          ),
          h3: ({ children, id }) => (
            <h3 id={id} className="scroll-mt-20 font-display text-base font-bold text-text-primary mb-2 mt-5">
              {children}
            </h3>
          ),
          h4: ({ children, id }) => (
            <h4 id={id} className="scroll-mt-20 font-display text-sm font-bold text-text-primary mb-1.5 mt-4">
              {children}
            </h4>
          ),
          p: ({ children }) => <p className="my-3 leading-relaxed">{children}</p>,
          ul: ({ children }) => <ul className="my-3 list-disc pl-5 space-y-1.5">{children}</ul>,
          ol: ({ children }) => <ol className="my-3 list-decimal pl-5 space-y-1.5">{children}</ol>,
          li: ({ children }) => <li className="leading-relaxed">{children}</li>,
          blockquote: ({ children }) => (
            <blockquote className="my-4 border-l-2 border-agni-orange pl-4 italic text-text-muted">
              {children}
            </blockquote>
          ),
          hr: () => <hr className="my-6 border-border-subtle" />,
          a: ({ href: raw, children }) => {
            const href = readmeUrl(raw, pkg, version);
            if (!href) {
              return <span className="text-text-primary">{children}</span>;
            }
            const external = !href.startsWith("#");
            return (
              <a
                href={href}
                target={external ? "_blank" : undefined}
                rel={external ? "noreferrer noopener" : undefined}
                className="font-medium text-agni-orange underline decoration-agni-orange/40 underline-offset-2 hover:text-agni-crimson transition break-words"
              >
                {children}
              </a>
            );
          },
          img: ({ src: raw, alt }) => {
            const src = readmeUrl(typeof raw === "string" ? raw : undefined, pkg, version, true);
            if (!src) {
              return null;
            }
            return (
              <img
                src={src}
                alt={alt ?? ""}
                loading="lazy"
                className="my-3 max-w-full h-auto rounded-lg"
              />
            );
          },
          table: ({ children }) => (
            <div className="my-4 w-full overflow-x-auto rounded-xl border border-border-subtle">
              <table className="w-full text-left text-xs sm:text-sm border-collapse">
                {children}
              </table>
            </div>
          ),
          thead: ({ children }) => (
            <thead className="border-b border-border-subtle bg-surface-muted/60 text-xs font-mono uppercase tracking-wider text-text-muted">
              {children}
            </thead>
          ),
          tbody: ({ children }) => <tbody className="divide-y divide-border-subtle">{children}</tbody>,
          th: ({ children }) => <th className="px-3.5 py-2.5 font-semibold text-text-primary">{children}</th>,
          td: ({ children }) => <td className="px-3.5 py-2.5 text-text-secondary">{children}</td>,
          pre: ({ children }) => {
            let language = "";
            let code = "";
            if (children && typeof children === "object" && "props" in children) {
              const props = (children as { props?: { className?: string; children?: ReactNode } }).props;
              const match = /language-([a-zA-Z0-9_+-]+)/.exec(props?.className ?? "");
              if (match) {
                language = match[1] ?? "";
              }
              code = extractText(props?.children).replace(/\n$/, "");
            } else {
              code = extractText(children).replace(/\n$/, "");
            }
            return <CodeBlock language={language} code={code} />;
          },
          code: ({ className, children }) => {
            const isBlock = Boolean(className && className.includes("language-"));
            if (isBlock) {
              return <code className={className}>{children}</code>;
            }
            return (
              <code className="rounded bg-surface-muted px-1.5 py-0.5 font-mono text-[0.85em] text-text-primary break-words">
                {children}
              </code>
            );
          },
        }}
      >
        {markdown}
      </ReactMarkdown>
    </article>
  );
}
