import { compareSemVer, parseSemVer } from "./semver.js";

export interface VersionPolicyCandidate {
  version: string;
  yanked: number | boolean;
}

export interface ReleasePolicy {
  recommended_stable: string | null;
  latest_preview: string | null;
  default_version: string | null;
  all_yanked: boolean;
}

function isYankedFlag(yanked: number | boolean): boolean {
  return yanked === true || yanked === 1;
}

/**
 * Selects the recommended stable and latest preview releases strictly by SemVer 2.0.0
 * ordering (never publish time or string sort).
 */
export function selectReleasePolicy(versionRows: readonly VersionPolicyCandidate[]): ReleasePolicy {
  let bestStable: { version: string; parsed: NonNullable<ReturnType<typeof parseSemVer>> } | null = null;
  let bestPreview: { version: string; parsed: NonNullable<ReturnType<typeof parseSemVer>> } | null = null;

  for (const row of versionRows) {
    if (isYankedFlag(row.yanked)) {
      continue;
    }
    const parsed = parseSemVer(row.version);
    if (!parsed) {
      continue;
    }
    if (parsed.pre.length === 0) {
      if (!bestStable || compareSemVer(parsed, bestStable.parsed) > 0) {
        bestStable = { version: row.version, parsed };
      }
    } else {
      if (!bestPreview || compareSemVer(parsed, bestPreview.parsed) > 0) {
        bestPreview = { version: row.version, parsed };
      }
    }
  }

  const recommended_stable = bestStable?.version ?? null;
  const latest_preview = bestPreview?.version ?? null;
  const default_version = recommended_stable ?? latest_preview ?? null;
  const all_yanked = versionRows.length > 0 && recommended_stable === null && latest_preview === null;

  return {
    recommended_stable,
    latest_preview,
    default_version,
    all_yanked,
  };
}

/** Sorts version rows descending by SemVer 2.0.0 precedence. */
export function sortVersionsSemVerDesc<T extends { version: string }>(rows: readonly T[]): T[] {
  return [...rows].sort((a, b) => {
    const sa = parseSemVer(a.version);
    const sb = parseSemVer(b.version);
    if (sa && sb) return compareSemVer(sb, sa);
    if (sa) return -1;
    if (sb) return 1;
    return b.version < a.version ? -1 : b.version > a.version ? 1 : 0;
  });
}

export interface ReleaseCompatibility {
  agni_version: string | null;
  edition: string | null;
  targets: string[];
}

export interface ReleaseManifestMetadata {
  valid: boolean;
  description: string;
  license: string;
  repository: string;
  homepage: string;
  keywords: string[];
  categories: string[];
  compatibility: ReleaseCompatibility;
}

function asStringArray(value: unknown): string[] {
  if (!Array.isArray(value)) return [];
  const out: string[] = [];
  for (const item of value) {
    if (typeof item === "string") {
      const trimmed = item.trim();
      if (trimmed.length > 0) {
        out.push(trimmed);
      }
    }
  }
  return out;
}

function asOptionalTrimmedString(value: unknown): string | null {
  if (typeof value !== "string") return null;
  const trimmed = value.trim();
  return trimmed.length > 0 ? trimmed : null;
}

/** Safely extracts display and discovery metadata from a stored release `manifest_json`. */
export function extractReleaseMetadata(manifestJson: string | null | undefined): ReleaseManifestMetadata {
  const empty: ReleaseManifestMetadata = {
    valid: false,
    description: "",
    license: "",
    repository: "",
    homepage: "",
    keywords: [],
    categories: [],
    compatibility: { agni_version: null, edition: null, targets: [] },
  };
  if (!manifestJson) {
    return empty;
  }
  let parsed: unknown;
  try {
    parsed = JSON.parse(manifestJson);
  } catch {
    return empty;
  }
  if (!parsed || typeof parsed !== "object" || Array.isArray(parsed)) {
    return empty;
  }
  const doc = parsed as Record<string, unknown>;
  const pkgRaw = doc["package"];
  const pkg =
    pkgRaw && typeof pkgRaw === "object" && !Array.isArray(pkgRaw)
      ? (pkgRaw as Record<string, unknown>)
      : {};

  return {
    valid: true,
    description: typeof pkg["description"] === "string" ? pkg["description"] : "",
    license: typeof pkg["license"] === "string" ? pkg["license"] : "",
    repository: typeof pkg["repository"] === "string" ? pkg["repository"] : "",
    homepage: typeof pkg["homepage"] === "string" ? pkg["homepage"] : "",
    keywords: asStringArray(pkg["keywords"]),
    categories: asStringArray(pkg["categories"]),
    compatibility: {
      agni_version:
        asOptionalTrimmedString(pkg["agni_version"]) ??
        asOptionalTrimmedString(pkg["agni-version"]) ??
        asOptionalTrimmedString(pkg["min_agni_version"]),
      edition: asOptionalTrimmedString(pkg["edition"]),
      targets: asStringArray(pkg["targets"]),
    },
  };
}

/** Parses stored `features_json` safely into a `Record<string, string[]>`. */
export function parseFeaturesJson(featuresJson: string | null | undefined): Record<string, string[]> {
  if (!featuresJson) return {};
  try {
    const parsed = JSON.parse(featuresJson) as unknown;
    if (!parsed || typeof parsed !== "object" || Array.isArray(parsed)) {
      return {};
    }
    const out: Record<string, string[]> = {};
    for (const [k, v] of Object.entries(parsed as Record<string, unknown>)) {
      if (Array.isArray(v) && v.every((x) => typeof x === "string")) {
        out[k] = [...(v as string[])];
      }
    }
    return out;
  } catch {
    return {};
  }
}
