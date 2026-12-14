import type { ReactNode } from "react";
import { ToastContainer } from "../ui/ToastContainer.tsx";
import { Footer } from "./Footer.tsx";
import { Header } from "./Header.tsx";

export function AppShell({ children }: { children: ReactNode }) {
  return (
    <div className="flex min-h-screen flex-col bg-surface text-text-primary">
      <Header />
      <main className="flex-1">{children}</main>
      <Footer />
      <ToastContainer />
    </div>
  );
}
