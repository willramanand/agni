import { Link } from "react-router-dom";
import { ClynxLogo } from "../ui/Logo.tsx";

export function Footer() {
  return (
    <footer className="border-t border-border-subtle bg-surface-elevated/60">
      <div className="mx-auto flex max-w-6xl flex-col gap-4 px-4 py-8 sm:flex-row sm:items-center sm:justify-between sm:px-6">
        <div className="flex items-center gap-4">
          <ClynxLogo size={26} withWordmark={false} />
          <div>
            <div className="font-display text-sm font-semibold text-text-primary">
              Clynx Package Registry
            </div>
            <p className="text-xs text-text-secondary">
              Sparse index protocol · SHA-256 &amp; BLAKE3 verified archives · MIT Licensed
            </p>
          </div>
        </div>

        <div className="flex flex-wrap items-center gap-5 text-xs text-text-secondary">
          <Link to="/packages" className="hover:text-text-primary transition">
            Directory
          </Link>
          <Link to="/dashboard" className="hover:text-text-primary transition">
            Publisher Portal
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
