import { renderToString } from "react-dom/server";
import { StaticRouter } from "react-router-dom";
import { AppShell } from "./App.tsx";
import { loadChapter } from "./generated/manifest.ts";
import { loadStdModule } from "./generated/std-manifest.ts";
import { loadTourLesson } from "./generated/tour-manifest.ts";
import { InitialDataProvider, type InitialRouteData } from "./lib/initial-data.tsx";

export async function loadRouteDataForPrerender(
  pathname: string,
): Promise<InitialRouteData | null> {
  if (pathname.startsWith("/docs/")) {
    const slug = pathname.slice("/docs/".length);
    if (slug && !slug.includes("/")) {
      const chapter = await loadChapter(slug);
      return chapter ? { pathname, chapter } : null;
    }
  }
  if (pathname.startsWith("/tour/")) {
    const slug = pathname.slice("/tour/".length);
    if (slug && !slug.includes("/")) {
      const lesson = await loadTourLesson(slug);
      return lesson ? { pathname, lesson } : null;
    }
  }
  if (pathname.startsWith("/std/")) {
    const rest = pathname.slice("/std/".length);
    if (rest) {
      const stdModule = await loadStdModule(rest);
      return stdModule ? { pathname, stdModule } : null;
    }
  }
  return null;
}

export function renderRoute(pathname: string, initialData: InitialRouteData | null): string {
  return renderToString(
    <StaticRouter location={pathname}>
      <InitialDataProvider data={initialData}>
        <AppShell />
      </InitialDataProvider>
    </StaticRouter>,
  );
}
