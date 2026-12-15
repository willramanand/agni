import type { ReactNode } from "react";

export type BadgeTone = "brand" | "stable" | "yanked" | "semver" | "neutral";

interface BadgeProps {
  tone?: BadgeTone;
  children: ReactNode;
  className?: string;
}

const TONE_CLASSES: Record<BadgeTone, string> = {
  brand: "agni-gradient-border text-text-primary font-mono",
  stable:
    "border border-emerald-500/30 bg-emerald-500/10 text-emerald-700 dark:text-emerald-300 font-medium",
  yanked:
    "border border-amber-500/35 bg-amber-500/12 text-amber-700 dark:text-amber-300 font-medium",
  semver:
    "border border-amber-500/35 bg-amber-500/10 text-amber-800 dark:text-amber-300 font-mono",
  neutral:
    "border border-border-subtle bg-surface-muted text-text-secondary font-medium",
};

export function Badge({ tone = "neutral", children, className = "" }: BadgeProps) {
  return (
    <span
      className={`inline-flex items-center gap-1 rounded-full px-2.5 py-0.5 text-xs leading-5 ${TONE_CLASSES[tone]} ${className}`}
    >
      {children}
    </span>
  );
}
