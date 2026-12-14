import { useId } from "react";

interface LogoProps {
  size?: number;
  withWordmark?: boolean;
}

export function ClynxLogo({ size = 34, withWordmark = true }: LogoProps) {
  const gradId = useId();
  const accentId = useId();

  return (
    <span className="inline-flex items-center gap-2.5 select-none">
      <svg
        width={size}
        height={size}
        viewBox="0 0 40 40"
        fill="none"
        aria-hidden="true"
        className="shrink-0"
      >
        <defs>
          <linearGradient id={gradId} x1="4" y1="4" x2="36" y2="36" gradientUnits="userSpaceOnUse">
            <stop offset="0%" stopColor="#C424E6" />
            <stop offset="55%" stopColor="#5608D6" />
            <stop offset="100%" stopColor="#00C4E6" />
          </linearGradient>
          <linearGradient id={accentId} x1="14" y1="12" x2="34" y2="28" gradientUnits="userSpaceOnUse">
            <stop offset="0%" stopColor="#00C4E6" />
            <stop offset="100%" stopColor="#C424E6" />
          </linearGradient>
        </defs>
        {/* Faceted hexagonal C frame */}
        <path
          d="M27.5 8.5 20 4 6.5 11.8v16.4L20 36l7.5-4.3-2.6-4.4-4.9 2.8-8.6-5v-10.2l8.6-5 4.9 2.9 2.6-4.3Z"
          fill={`url(#${gradId})`}
        />
        {/* Interlocked geometric chain links */}
        <path
          d="M21 15.2h6.8l3.7 4.8-3.7 4.8H21l2.8-3.2h2.7l1.3-1.6-1.3-1.6h-2.7L21 15.2Z"
          fill={`url(#${accentId})`}
        />
        <path
          d="M15.4 17.4h7.2l1.6 2.6-1.6 2.6h-7.2l-1.6-2.6 1.6-2.6Z"
          stroke={`url(#${gradId})`}
          strokeWidth="2.1"
          fill="var(--bg-surface)"
        />
      </svg>
      {withWordmark ? (
        <span className="flex flex-col leading-none">
          <span className="font-display text-lg font-bold tracking-tight text-text-primary">
            clynx<span className="clynx-gradient-text">.pkg</span>
          </span>
          <span className="text-[10px] font-mono uppercase tracking-[0.18em] text-text-muted">
            registry
          </span>
        </span>
      ) : null}
    </span>
  );
}
