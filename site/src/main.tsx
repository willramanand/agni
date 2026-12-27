import { StrictMode } from "react";
import { createRoot, hydrateRoot } from "react-dom/client";
import { App } from "./App.tsx";
import { readEmbeddedInitialData } from "./lib/initial-data.tsx";
import "./styles/globals.css";

function normalizeClientPath(pathname: string): string {
  if (!pathname || pathname === "/") return "/";
  return pathname.endsWith("/") ? pathname.slice(0, -1) || "/" : pathname;
}

const rootEl = document.getElementById("root")!;
const initialData = readEmbeddedInitialData();
const tree = (
  <StrictMode>
    <App initialData={initialData} />
  </StrictMode>
);

const ssrPath = rootEl.dataset.agniSsrPath;
const shouldHydrate =
  rootEl.dataset.agniSsr === "1" &&
  (!ssrPath || ssrPath === normalizeClientPath(window.location.pathname));

if (shouldHydrate) {
  hydrateRoot(rootEl, tree);
} else {
  createRoot(rootEl).render(tree);
}
