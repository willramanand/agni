import type { Config } from "tailwindcss";

export default {
  darkMode: "class",
  content: ["./index.html", "./src/**/*.{ts,tsx}"],
  theme: {
    extend: {
      colors: {
        clynx: {
          magenta: "rgb(var(--rgb-clynx-magenta) / <alpha-value>)",
          violet: "rgb(var(--rgb-clynx-violet) / <alpha-value>)",
          cyan: "rgb(var(--rgb-clynx-cyan) / <alpha-value>)",
        },
        magenta: "rgb(var(--rgb-clynx-magenta) / <alpha-value>)",
        violet: "rgb(var(--rgb-clynx-violet) / <alpha-value>)",
        cyan: "rgb(var(--rgb-clynx-cyan) / <alpha-value>)",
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
        brand: "0 10px 30px -10px rgba(86, 8, 214, 0.35), 0 4px 14px -4px rgba(0, 196, 230, 0.25)",
      },
    },
  },
  plugins: [],
} satisfies Config;
