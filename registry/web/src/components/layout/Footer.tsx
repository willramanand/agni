import { Link } from "react-router-dom";
import { AgniLogo } from "../ui/Logo.tsx";

export function Footer() {
  return (
    <footer className="border-t border-border-subtle bg-surface-elevated/60">
      <div className="mx-auto flex max-w-6xl flex-col gap-4 px-4 py-8 sm:flex-row sm:items-center sm:justify-between sm:px-6">
        <div className="flex items-center gap-4">
          <AgniLogo size={26} withWordmark={false} />
          <div>
            <div className="font-display text-sm font-semibold text-text-primary">
              Agni Package Registry
            </div>
            <p className="text-xs text-text-secondary">
              Official package registry for Agni
            </p>
          </div>
        </div>

        <div className="flex flex-wrap items-center gap-5 text-xs text-text-secondary">
          <a href="https://agnilang.org/docs/02-toolchain" className="hover:text-text-primary transition">
            Agni CLI guide
          </a>
          <Link to="/packages" className="hover:text-text-primary transition">
            Directory
          </Link>
          <Link to="/dashboard" className="hover:text-text-primary transition">
            Publisher Portal
          </Link>
          <Link to="/docs/publishing" className="hover:text-text-primary transition">
            Publishing Docs
          </Link>
          <a
            href="/config.json"
            target="_blank"
            rel="noreferrer"
            className="font-mono hover:text-text-primary transition"
          >
            /config.json
          </a>
          <a
            href="/healthz"
            target="_blank"
            rel="noreferrer"
            className="font-mono hover:text-text-primary transition"
          >
            /healthz
          </a>
        </div>
      </div>
    </footer>
  );
}
