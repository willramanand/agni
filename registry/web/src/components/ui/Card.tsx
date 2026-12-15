import type { ReactNode } from "react";

interface CardProps {
  children: ReactNode;
  className?: string;
  accent?: boolean;
  interactive?: boolean;
}

export function Card({
  children,
  className = "",
  accent = false,
  interactive = false,
}: CardProps) {
  return (
    <div
      className={`rounded-xl bg-surface-elevated ${
        accent ? "agni-gradient-border" : "border border-border-subtle"
      } ${
        interactive
          ? "transition duration-150 hover:-translate-y-0.5 hover:border-agni-orange/60 hover:shadow-lg hover:shadow-agni-orange/10"
          : ""
      } ${className}`}
    >
      {children}
    </div>
  );
}
