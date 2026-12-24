import { useEffect, useState } from "react";
import { BrowserRouter, Route, Routes } from "react-router-dom";
import { Footer } from "./components/Footer.tsx";
import { Header } from "./components/Header.tsx";
import { SearchModal } from "./components/SearchModal.tsx";
import { ThemeProvider } from "./context/ThemeContext.tsx";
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

function Shell() {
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
    <div className="flex min-h-screen flex-col bg-surface text-text-primary">
      <Header onOpenSearch={() => setSearchOpen(true)} />
      <div className="flex-1">
        <Routes>
          <Route path="/" element={<HomePage onOpenSearch={() => setSearchOpen(true)} />} />
          <Route path="/install" element={<InstallPage />} />
          <Route path="/tour" element={<TourPage />} />
          <Route path="/tour/:slug" element={<TourPage />} />
          <Route path="/docs" element={<DocsPage />} />
          <Route path="/docs/:slug" element={<DocsPage />} />
          <Route path="/manual" element={<DocsPage />} />
          <Route path="/manual/:slug" element={<DocsPage />} />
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
  );
}

export function App() {
  return (
    <ThemeProvider>
      <BrowserRouter>
        <Shell />
      </BrowserRouter>
    </ThemeProvider>
  );
}
