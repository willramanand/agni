import { Link } from "react-router-dom";
import type { PackageSummary } from "../../api/types.ts";
import { formatDate } from "../../lib/format.ts";
import { Badge } from "../ui/Badge.tsx";
import { Card } from "../ui/Card.tsx";
import { PackageIcon } from "../ui/Icons.tsx";

interface PackageCardProps {
  pkg: PackageSummary;
}

export function PackageCard({ pkg }: PackageCardProps) {
  return (
    <Link to={`/packages/${encodeURIComponent(pkg.name)}`} className="block h-full focus:outline-none">
      <Card interactive className="flex h-full flex-col justify-between p-5">
        <div>
          <div className="flex items-start justify-between gap-2">
            <div className="flex items-center gap-2.5 min-w-0">
              <PackageIcon className="h-5 w-5 shrink-0 text-clynx-violet" />
              <h3 className="truncate font-display text-base font-bold text-text-primary">
                {pkg.name}
              </h3>
              {pkg.official ? <Badge tone="brand">Official</Badge> : null}
            </div>
            {pkg.latest_version ? <Badge tone="semver">v{pkg.latest_version}</Badge> : null}
          </div>
          <p className="mt-2.5 line-clamp-2 text-sm text-text-secondary">
            {pkg.description || "No package description provided."}
          </p>
        </div>

        <div className="mt-4 flex flex-wrap items-center justify-between gap-2 border-t border-border-subtle pt-3 text-xs text-text-muted">
          <div className="flex items-center gap-2">
            {pkg.license ? <Badge tone="neutral">{pkg.license}</Badge> : null}
            {typeof pkg.version_count === "number" ? (
              <span className="font-mono">{pkg.version_count} ver</span>
            ) : null}
            {typeof pkg.downloads === "number" ? (
              <span className="font-mono">{pkg.downloads.toLocaleString()} dl</span>
            ) : null}
          </div>
          <span>{formatDate(pkg.updated_at)}</span>
        </div>
      </Card>
    </Link>
  );
}
