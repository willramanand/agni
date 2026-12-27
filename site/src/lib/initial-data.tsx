import { createContext, useContext, type ReactNode } from "react";
import type { DocChapter } from "../generated/manifest.ts";
import type { StdModuleDoc } from "../generated/std-manifest.ts";
import type { TourLesson } from "../generated/tour-manifest.ts";

export interface InitialRouteData {
  pathname: string;
  chapter?: DocChapter | null;
  lesson?: TourLesson | null;
  stdModule?: StdModuleDoc | null;
}

const InitialDataContext = createContext<InitialRouteData | null>(null);

export function InitialDataProvider({
  data,
  children,
}: {
  data: InitialRouteData | null;
  children: ReactNode;
}) {
  return <InitialDataContext.Provider value={data}>{children}</InitialDataContext.Provider>;
}

export function useInitialRouteData(): InitialRouteData | null {
  return useContext(InitialDataContext);
}

export function readEmbeddedInitialData(): InitialRouteData | null {
  if (typeof document === "undefined") return null;
  const el = document.getElementById("__AGNI_INITIAL_DATA__");
  if (!el || !el.textContent) return null;
  try {
    const parsed = JSON.parse(el.textContent) as InitialRouteData;
    if (parsed && typeof parsed.pathname === "string") return parsed;
  } catch {
    // ignore malformed embedded data
  }
  return null;
}
