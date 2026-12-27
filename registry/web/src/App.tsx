import { QueryClient, QueryClientProvider } from "@tanstack/react-query";
import { BrowserRouter, Route, Routes } from "react-router-dom";
import { AppShell } from "./components/layout/AppShell.tsx";
import { ErrorBoundary } from "./components/ui/ErrorBoundary.tsx";
import { ThemeProvider } from "./context/ThemeContext.tsx";
import { ToastProvider } from "./context/ToastContext.tsx";
import { DashboardPage } from "./pages/DashboardPage.tsx";
import { HomePage } from "./pages/HomePage.tsx";
import { NotFoundPage } from "./pages/NotFoundPage.tsx";
import { PackageDetailPage } from "./pages/PackageDetailPage.tsx";
import { PackagesPage } from "./pages/PackagesPage.tsx";
import { PublishingDocsPage } from "./pages/PublishingDocsPage.tsx";

const queryClient = new QueryClient({
  defaultOptions: {
    queries: {
      refetchOnWindowFocus: false,
      retry: 1,
    },
  },
});

export function AppRoutes() {
  return (
    <AppShell>
      <ErrorBoundary>
        <Routes>
          <Route path="/" element={<HomePage />} />
          <Route path="/packages" element={<PackagesPage />} />
          <Route path="/packages/:name" element={<PackageDetailPage />} />
          <Route path="/packages/:name/:version" element={<PackageDetailPage />} />
          <Route path="/packages/:name/:version/:tab" element={<PackageDetailPage />} />
          <Route path="/dashboard" element={<DashboardPage />} />
          <Route path="/docs/publishing" element={<PublishingDocsPage />} />
          <Route path="*" element={<NotFoundPage />} />
        </Routes>
      </ErrorBoundary>
    </AppShell>
  );
}

export function App() {
  return (
    <ThemeProvider>
      <ToastProvider>
        <QueryClientProvider client={queryClient}>
          <BrowserRouter>
            <AppRoutes />
          </BrowserRouter>
        </QueryClientProvider>
      </ToastProvider>
    </ThemeProvider>
  );
}
