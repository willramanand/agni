import type { Config } from "tailwindcss";

export default {
  darkMode: "class",
  content: ["./index.html", "./src/**/*.{ts,tsx}"],
  theme: {
    extend: {
      colors: {
        agni: {
          gold: "rgb(var(--rgb-agni-gold) / <alpha-value>)",
          orange: "rgb(var(--rgb-agni-orange) / <alpha-value>)",
          ember: "rgb(var(--rgb-agni-ember) / <alpha-value>)",
          crimson: "rgb(var(--rgb-agni-crimson) / <alpha-value>)",
        },
        surface: {
          DEFAULT: "rgb(var(--rgb-surface) / <alpha-value>)",
          elevated: "rgb(var(--rgb-surface-elevated) / <alpha-value>)",
          muted: "rgb(var(--rgb-surface-muted) / <alpha-value>)",
          subtle: "rgb(var(--rgb-surface-muted) / <alpha-value>)",
        },
        text: {
          primary: "rgb(var(--rgb-text-primary) / <alpha-value>)",
          secondary: "rgb(var(--rgb-text-secondary) / <alpha-value>)",
          muted: "rgb(var(--rgb-text-muted) / <alpha-value>)",
        },
        border: {
          subtle: "rgb(var(--rgb-border-subtle) / <alpha-value>)",
        },
        ink: {
          DEFAULT: "rgb(var(--rgb-text-primary) / <alpha-value>)",
          muted: "rgb(var(--rgb-text-muted) / <alpha-value>)",
        },
        line: "rgb(var(--rgb-border-subtle) / <alpha-value>)",
      },
      fontFamily: {
        display: ['"Space Grotesk"', "ui-sans-serif", "system-ui", "sans-serif"],
        sans: ["Inter", "ui-sans-serif", "system-ui", "sans-serif"],
        mono: ['"JetBrains Mono"', "ui-monospace", "SFMono-Regular", "Menlo", "monospace"],
      },
      boxShadow: {
        brand: "0 10px 30px -10px rgba(249, 115, 22, 0.35), 0 4px 14px -4px rgba(220, 38, 38, 0.25)",
      },
    },
  },
  plugins: [],
} satisfies Config;
