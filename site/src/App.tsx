import { useEffect, useState } from "react";
import { BrowserRouter, Navigate, Route, Routes } from "react-router-dom";
import { Footer } from "./components/Footer.tsx";
import { Header } from "./components/Header.tsx";
import { SearchModal } from "./components/SearchModal.tsx";
import { ThemeProvider } from "./context/ThemeContext.tsx";
import { DocsPage } from "./pages/DocsPage.tsx";
import { ErrorsPage } from "./pages/ErrorsPage.tsx";
import { HomePage } from "./pages/HomePage.tsx";
import { InstallPage } from "./pages/InstallPage.tsx";
import { StdPage } from "./pages/StdPage.tsx";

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
        document.activeElement?.tagName !== "TEXTAREA"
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
          <Route path="/docs" element={<DocsPage />} />
          <Route path="/docs/:slug" element={<DocsPage />} />
          <Route path="/std" element={<StdPage />} />
          <Route path="/std/*" element={<StdPage />} />
          <Route path="/errors" element={<ErrorsPage />} />
          <Route path="/errors/:code" element={<ErrorsPage />} />
          <Route path="*" element={<Navigate to="/" replace />} />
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
