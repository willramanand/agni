interface LogoProps {
  size?: number;
  withWordmark?: boolean;
  variant?: "registry" | "language";
}

export function AgniLogo({ size = 36, withWordmark = true, variant = "registry" }: LogoProps) {
  return (
    <span className="inline-flex items-center gap-2.5 select-none">
      {variant === "language" ? (
        <img
          src="/agni-flame.svg"
          alt=""
          aria-hidden="true"
          width={size}
          height={size}
          className="shrink-0 object-contain"
          style={{ width: size, height: size }}
        />
      ) : (
        <>
          <img
            src="/agni-registry-light.svg"
            alt=""
            aria-hidden="true"
            width={size}
            height={size}
            className="block dark:hidden shrink-0 object-contain"
            style={{ width: size, height: size }}
          />
          <img
            src="/agni-registry-dark.svg"
            alt=""
            aria-hidden="true"
            width={size}
            height={size}
            className="hidden dark:block shrink-0 object-contain"
            style={{ width: size, height: size }}
          />
        </>
      )}
      {withWordmark ? (
        <span className="flex flex-col leading-none">
          <span className="font-display text-lg font-bold tracking-tight text-text-primary">
            agni<span className="agni-gradient-text">.pkg</span>
          </span>
          <span className="text-[10px] font-mono uppercase tracking-[0.18em] text-text-muted">
            registry
          </span>
        </span>
      ) : null}
    </span>
  );
}
