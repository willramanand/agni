import { createContext, useContext, useEffect, useRef, useState, type ReactNode } from "react";

type Theme = "dark" | "light";

interface ThemeContextValue {
  theme: Theme;
  toggle: () => void;
}

const ThemeContext = createContext<ThemeContextValue>({ theme: "dark", toggle: () => {} });

export function ThemeProvider({ children }: { children: ReactNode }) {
  // Always start with deterministic "dark" so SSR markup and initial hydration match.
  const [theme, setTheme] = useState<Theme>("dark");
  const userToggledRef = useRef(false);

  useEffect(() => {
    // Sync from document class already set before paint by /theme-init.js without clobbering localStorage.
    const detected: Theme = document.documentElement.classList.contains("dark") ? "dark" : "light";
    setTheme((prev) => (prev === detected ? prev : detected));
  }, []);

  useEffect(() => {
    if (!userToggledRef.current) return;
    if (theme === "dark") {
      document.documentElement.classList.add("dark");
    } else {
      document.documentElement.classList.remove("dark");
    }
    try {
      localStorage.setItem("agni_theme", theme);
    } catch {
      // ignore storage errors
    }
  }, [theme]);

  const toggle = () => {
    userToggledRef.current = true;
    setTheme((prev) => (prev === "dark" ? "light" : "dark"));
  };

  return <ThemeContext.Provider value={{ theme, toggle }}>{children}</ThemeContext.Provider>;
}

export function useTheme() {
  return useContext(ThemeContext);
}
