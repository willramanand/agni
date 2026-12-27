import { Link } from "react-router-dom";
import { CURRENT_RELEASE_VERSION } from "../data/releases.ts";

interface SnapshotBannerProps {
  version: string;
  targetPath?: string;
}

export function SnapshotBanner({ version, targetPath = "/" }: SnapshotBannerProps) {
  const isCurrent = version === CURRENT_RELEASE_VERSION;

  return (
    <div
      role="status"
      className={`border-b px-4 py-2.5 text-xs ${
        isCurrent
          ? "border-agni-orange/30 bg-agni-orange/10 text-text-primary"
          : "border-border-subtle bg-surface-muted text-text-primary"
      }`}
    >
      <div className="mx-auto flex max-w-7xl flex-wrap items-center justify-between gap-2 sm:px-2">
        <p>
          {isCurrent ? (
            <>
              Viewing the <strong>current snapshot (v{version})</strong>.
            </>
          ) : (
            <>
              You requested historical version <strong>v{version}</strong>. Full archived HTML
              snapshots are not hosted separately here; current docs track{" "}
              <strong>v{CURRENT_RELEASE_VERSION}</strong>.
            </>
          )}
        </p>
        <div className="flex items-center gap-3">
          <Link to="/releases" className="font-semibold text-agni-orange hover:underline">
            All releases
          </Link>
          {!isCurrent ? (
            <Link to={targetPath} className="font-semibold text-agni-orange hover:underline">
              Open current page →
            </Link>
          ) : null}
        </div>
      </div>
    </div>
  );
}
