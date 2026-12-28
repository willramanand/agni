import { useEffect, useState } from "react";
import { BrowserRouter, Navigate, Route, Routes, useLocation, useParams } from "react-router-dom";
import { isValidSegment, resolveSiteRoute } from "../worker/routes.ts";
import { Footer } from "./components/Footer.tsx";
import { Header } from "./components/Header.tsx";
import { SearchModal } from "./components/SearchModal.tsx";
import { ThemeProvider } from "./context/ThemeContext.tsx";
import { InitialDataProvider, type InitialRouteData } from "./lib/initial-data.tsx";
import { applyDocumentHead, buildPageHead } from "./lib/seo.ts";
import { BenchmarksMethodologyPage } from "./pages/BenchmarksMethodologyPage.tsx";
import { BenchmarksPage } from "./pages/BenchmarksPage.tsx";
import { DocsPage } from "./pages/DocsPage.tsx";
import { EcosystemPage } from "./pages/EcosystemPage.tsx";
import { ErrorsPage } from "./pages/ErrorsPage.tsx";
import { ExamplesPage } from "./pages/ExamplesPage.tsx";
import { HomePage } from "./pages/HomePage.tsx";
import { InstallPage } from "./pages/InstallPage.tsx";
import { LearnPage } from "./pages/LearnPage.tsx";
import { NotFoundPage } from "./pages/NotFoundPage.tsx";
import { PlayPage } from "./pages/PlayPage.tsx";
import { ReleasesPage } from "./pages/ReleasesPage.tsx";
import { StdPage } from "./pages/StdPage.tsx";
import { SupportPage } from "./pages/SupportPage.tsx";
import { TourPage } from "./pages/TourPage.tsx";
import { VersionedPage } from "./pages/VersionedPage.tsx";
import { WhyAgniPage } from "./pages/WhyAgniPage.tsx";

function RouteHeadSync() {
  const { pathname } = useLocation();

  useEffect(() => {
    let decision = resolveSiteRoute(pathname);
    if (decision.status === 301) {
      decision = resolveSiteRoute(decision.targetPath);
    }
    if (decision.status === 200 && "page" in decision) {
      applyDocumentHead(buildPageHead({ status: 200, page: decision.page }));
    } else if (decision.status === 200 && "versioned" in decision) {
      applyDocumentHead(buildPageHead({ status: 200, versioned: decision.versioned }));
    } else {
      applyDocumentHead(buildPageHead({ status: 404, pathname }));
    }
  }, [pathname]);

  return null;
}

function ManualRedirect() {
  const { slug } = useParams();
  if (!slug || !isValidSegment(slug)) {
    return <Navigate to="/docs" replace />;
  }
  return <Navigate to={`/docs/${slug}`} replace />;
}

export function AppShell() {
  const [searchOpen, setSearchOpen] = useState(false);

  useEffect(() => {
    function onKeyDown(e: KeyboardEvent) {
      if ((e.metaKey || e.ctrlKey) && e.key.toLowerCase() === "k") {
        e.preventDefault();
        setSearchOpen((prev) => !prev);
      } else if (
        e.key === "/" &&
        !searchOpen &&
        document.activeElement?.tagName !== "INPUT" &&
        document.activeElement?.tagName !== "TEXTAREA" &&
        document.activeElement?.tagName !== "SELECT" &&
        !(document.activeElement instanceof HTMLElement && document.activeElement.isContentEditable)
      ) {
        e.preventDefault();
        setSearchOpen(true);
      }
    }
    window.addEventListener("keydown", onKeyDown);
    return () => window.removeEventListener("keydown", onKeyDown);
  }, [searchOpen]);

  return (
    <ThemeProvider>
      <RouteHeadSync />
      <div className="flex min-h-screen flex-col bg-surface text-text-primary">
        <a
          href="#main-content"
          className="sr-only focus:not-sr-only focus:fixed focus:left-4 focus:top-4 focus:z-50 focus:rounded-lg focus:bg-agni-orange focus:px-4 focus:py-2 focus:text-sm focus:font-semibold focus:text-white focus:shadow-lg"
        >
          Skip to main content
        </a>
        <Header onOpenSearch={() => setSearchOpen(true)} />
        <div className="flex-1">
          <Routes>
            <Route path="/" element={<HomePage onOpenSearch={() => setSearchOpen(true)} />} />
            <Route path="/install" element={<InstallPage />} />
            <Route path="/tour" element={<TourPage />} />
            <Route path="/tour/:slug" element={<TourPage />} />
            <Route path="/docs" element={<DocsPage />} />
            <Route path="/docs/:slug" element={<DocsPage />} />
            <Route path="/manual" element={<Navigate to="/docs" replace />} />
            <Route path="/manual/:slug" element={<ManualRedirect />} />
            <Route path="/std" element={<StdPage />} />
            <Route path="/std/*" element={<StdPage />} />
            <Route path="/errors" element={<ErrorsPage />} />
            <Route path="/errors/:code" element={<ErrorsPage />} />
            <Route path="/ecosystem" element={<EcosystemPage />} />
            <Route path="/ecosystem/:slug" element={<EcosystemPage />} />
            <Route path="/examples" element={<ExamplesPage />} />
            <Route path="/examples/:slug" element={<ExamplesPage />} />
            <Route path="/releases" element={<ReleasesPage />} />
            <Route path="/releases/:version" element={<ReleasesPage />} />
            <Route path="/benchmarks" element={<BenchmarksPage />} />
            <Route path="/benchmarks/methodology" element={<BenchmarksMethodologyPage />} />
            <Route path="/benchmarks/runs/:runId" element={<BenchmarksPage />} />
            <Route path="/support" element={<SupportPage />} />
            <Route path="/learn" element={<LearnPage />} />
            <Route path="/play" element={<PlayPage />} />
            <Route path="/why" element={<WhyAgniPage />} />
            <Route path="/v/:version" element={<VersionedPage />} />
            <Route path="/v/:version/*" element={<VersionedPage />} />
            <Route path="*" element={<NotFoundPage onOpenSearch={() => setSearchOpen(true)} />} />
          </Routes>
        </div>
        <Footer />
        <SearchModal open={searchOpen} onClose={() => setSearchOpen(false)} />
      </div>
    </ThemeProvider>
  );
}

export function App({ initialData = null }: { initialData?: InitialRouteData | null }) {
  return (
    <BrowserRouter>
      <InitialDataProvider data={initialData}>
        <AppShell />
      </InitialDataProvider>
    </BrowserRouter>
  );
}
