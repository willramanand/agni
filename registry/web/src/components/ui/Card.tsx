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
        accent ? "clynx-gradient-border" : "border border-border-subtle"
      } ${
        interactive
          ? "transition duration-150 hover:-translate-y-0.5 hover:border-clynx-violet/60 hover:shadow-lg hover:shadow-clynx-violet/10"
          : ""
      } ${className}`}
    >
      {children}
    </div>
  );
}
