import { useState } from "react";
import { useToast } from "../../context/ToastContext.tsx";
import { CheckIcon, CopyIcon } from "./Icons.tsx";

interface CodeCopyBarProps {
  command: string;
  label?: string;
  promptPrefix?: string;
  compact?: boolean;
  className?: string;
}

export function CodeCopyBar({
  command,
  label,
  promptPrefix = "$",
  compact = false,
  className = "",
}: CodeCopyBarProps) {
  const [copied, setCopied] = useState(false);
  const { pushToast } = useToast();

  async function handleCopy() {
    try {
      if (navigator.clipboard && typeof navigator.clipboard.writeText === "function") {
        await navigator.clipboard.writeText(command);
      }
      setCopied(true);
      pushToast("Copied to clipboard", "success", command);
      window.setTimeout(() => setCopied(false), 1800);
    } catch {
      pushToast("Copy failed", "error", "Copy text manually from the code block.");
    }
  }

  return (
    <div className={`min-w-0 w-full space-y-1.5 ${className}`}>
      {label ? (
        <div className="text-[11px] font-mono uppercase tracking-wider text-text-muted">{label}</div>
      ) : null}
      <div
        className={`code-surface flex min-w-0 items-center justify-between gap-2 sm:gap-3 rounded-xl ${
          compact ? "px-3 py-2 text-xs" : "px-3 sm:px-4 py-2.5 text-xs sm:text-sm"
        }`}
      >
        <code className="flex min-w-0 flex-1 items-center gap-2 overflow-x-auto font-mono text-text-primary whitespace-nowrap">
          {promptPrefix ? (
            <span className="select-none font-semibold text-clynx-cyan">{promptPrefix}</span>
          ) : null}
          <span>{command}</span>
        </code>
        <button
          type="button"
          onClick={() => void handleCopy()}
          aria-label={`Copy ${command}`}
          className="inline-flex shrink-0 items-center gap-1.5 rounded-lg border border-border-subtle bg-surface-elevated px-2.5 py-1 text-xs font-medium text-text-secondary hover:text-text-primary hover:border-clynx-violet/60 transition"
        >
          {copied ? (
            <>
              <CheckIcon className="h-3.5 w-3.5 text-emerald-500" />
              <span>Copied</span>
            </>
          ) : (
            <>
              <CopyIcon className="h-3.5 w-3.5" />
              <span>Copy</span>
            </>
          )}
        </button>
      </div>
    </div>
  );
}
