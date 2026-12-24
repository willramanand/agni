import { and, asc, eq, inArray, sql } from "drizzle-orm";
import {
  getActiveDescriptionCorrections,
  getCatalogEnrichment,
  mergeDiscoveryTerms,
} from "./catalog_correction.js";
import type { DownloadsStatus } from "./downloads.js";
import { getPackageDownloadTotalsMap } from "./downloads.js";
import { extractReleaseMetadata, selectReleasePolicy, sortVersionsSemVerDesc } from "./release_policy.js";
import type { RegistryDb } from "./schema.js";
import { owners, packageDeprecations, packages, users, versions } from "./schema.js";
import { canonicalPackageName } from "./validate.js";

export type SearchSortMode = "relevance" | "recent" | "name" | "downloads";

export const MAX_QUERY_CHARS = 200;
export const MAX_QUERY_TOKENS = 12;
export const MAX_SEARCH_LIMIT = 100;

/**
 * Reviewed bidirectional synonym groups for task-based package discovery.
 * Single-word and phrase equivalents are both supported during query expansion.
 */
const SYNONYM_GROUPS: readonly (readonly string[])[] = [
  ["cli", "command line"],
  ["web", "http"],
  ["db", "sql", "database"],
  ["ui", "gui", "desktop"],
  ["gpu", "graphics"],
];

export function escapeSqlLike(term: string): string {
  return term.replace(/[\\%_]/g, "\\$&");
}

function normalizeText(value: string): string {
  return value.toLowerCase().trim().replace(/\s+/g, " ");
}

export interface ParsedSearchQuery {
  rawTrimmed: string;
  normalizedPhrase: string;
  tokens: string[];
  literalWildcardOnly: boolean;
  expandedGroups: string[][];
}

export function parseSearchQuery(rawQuery: string): ParsedSearchQuery {
  const rawTrimmed = rawQuery.trim().slice(0, MAX_QUERY_CHARS);
  if (rawTrimmed.length === 0) {
    return {
      rawTrimmed: "",
      normalizedPhrase: "",
      tokens: [],
      literalWildcardOnly: false,
      expandedGroups: [],
    };
  }

  const normalizedPhrase = normalizeText(rawTrimmed);
  const rawParts = normalizedPhrase.split(" ").filter((p) => p.length > 0);
  const tokens = rawParts.slice(0, MAX_QUERY_TOKENS);

  // Detect queries made solely of SQL wildcard/escape characters (`%`, `_`, `\`) so we run strict literal matching.
  const literalWildcardOnly = tokens.every((t) => /^[%_\\]+$/.test(t));

  // Build synonym expansion groups for each token plus phrase-level synonyms (e.g. "command line" <-> "cli").
  const expandedGroups: string[][] = [];
  const usedPhraseSpan = new Set<number>();

  for (let i = 0; i < tokens.length; i++) {
    if (usedPhraseSpan.has(i)) continue;
    let matchedPhraseGroup: readonly string[] | null = null;
    if (i + 1 < tokens.length) {
      const bigram = `${tokens[i]!} ${tokens[i + 1]!}`;
      for (const group of SYNONYM_GROUPS) {
        if (group.includes(bigram)) {
          matchedPhraseGroup = group;
          usedPhraseSpan.add(i + 1);
          break;
        }
      }
    }
    if (matchedPhraseGroup) {
      const set = new Set<string>([`${tokens[i]!} ${tokens[i + 1]!}`, tokens[i]!, tokens[i + 1]!]);
      for (const syn of matchedPhraseGroup) {
        set.add(syn);
        for (const sub of syn.split(" ")) {
          if (sub.length > 0) set.add(sub);
        }
      }
      expandedGroups.push([...set]);
      continue;
    }

    const tok = tokens[i]!;
    const set = new Set<string>([tok]);
    if (!/^[%_\\]+$/.test(tok)) {
      for (const group of SYNONYM_GROUPS) {
        if (group.includes(tok)) {
          for (const syn of group) {
            set.add(syn);
          }
        }
      }
    }
    expandedGroups.push([...set]);
  }

  return {
    rawTrimmed,
    normalizedPhrase,
    tokens,
    literalWildcardOnly,
    expandedGroups,
  };
}

export interface SearchablePackage {
  name: string;
  canonical_name: string;
  description: string;
  license: string;
  repository: string;
  homepage: string;
  downloads: number;
  downloads_status: DownloadsStatus;
  updated_at: string;
  official: boolean;
  latest_version?: string;
  recommended_stable: string | null;
  latest_preview: string | null;
  all_yanked: boolean;
  version_count: number;
  yanked_count: number;
  categories: string[];
  keywords: string[];
  deprecated: boolean;
}

export interface SearchScore {
  matched: boolean;
  allTermsCovered: boolean;
  coveredGroups: number;
  tier: number;
  score: number;
}

function containsTerm(haystack: string, term: string): boolean {
  return haystack.includes(term);
}

function matchesTokenOrCanonical(nameLower: string, canonicalLower: string, term: string): boolean {
  const normTerm = canonicalPackageName(term);
  return nameLower === term || canonicalLower === normTerm;
}

function prefixTokenOrCanonical(nameLower: string, canonicalLower: string, term: string): boolean {
  const normTerm = canonicalPackageName(term);
  return nameLower.startsWith(term) || canonicalLower.startsWith(normTerm);
}

/**
 * Scores a package against a parsed query.
 * Ranking tiers (higher is better):
 *   500 exact name match
 *   400 prefix name match
 *   300 keyword / category match
 *   200 phrase match in description / keywords / categories
 *   100 partial description / name substring match
 * Prefers all-terms coverage and breaks ties deterministically by canonical name ASC.
 */
export function scoreSearchCandidate(pkg: SearchablePackage, parsed: ParsedSearchQuery): SearchScore {
  if (parsed.tokens.length === 0) {
    return { matched: true, allTermsCovered: true, coveredGroups: 0, tier: 0, score: 0 };
  }

  const nameLower = pkg.name.toLowerCase();
  const canonicalLower = pkg.canonical_name.toLowerCase();
  const descLower = pkg.description.toLowerCase();
  const kwLower = pkg.keywords.map((k) => k.toLowerCase());
  const catLower = pkg.categories.map((c) => c.toLowerCase());
  const kwText = kwLower.join(" ");
  const catText = catLower.join(" ");

  // Strict literal check when query consists only of SQL wildcard/escape symbols (`%`, `_`, `\`).
  if (parsed.literalWildcardOnly) {
    const ok = parsed.tokens.every(
      (tok) => nameLower.includes(tok) || descLower.includes(tok),
    );
    return {
      matched: ok,
      allTermsCovered: ok,
      coveredGroups: ok ? parsed.tokens.length : 0,
      tier: ok ? 100 : 0,
      score: ok ? 100 : 0,
    };
  }

  const phraseLower = parsed.normalizedPhrase;
  let coveredGroups = 0;
  let bestTier = 0;
  let score = 0;

  // Whole-query exact name match.
  if (matchesTokenOrCanonical(nameLower, canonicalLower, phraseLower)) {
    bestTier = 500;
    score += 500;
  } else if (prefixTokenOrCanonical(nameLower, canonicalLower, phraseLower)) {
    bestTier = Math.max(bestTier, 400);
    score += 220;
  }

  // Whole-query phrase match.
  if (parsed.tokens.length > 1) {
    if (descLower.includes(phraseLower) || kwText.includes(phraseLower) || catText.includes(phraseLower)) {
      bestTier = Math.max(bestTier, 200);
      score += 120;
    }
  }

  for (const group of parsed.expandedGroups) {
    let groupMatched = false;
    let groupBest = 0;
    for (const term of group) {
      if (term.length === 0) continue;
      // Direct original-term hits outweigh synonym expansions slightly.
      const isDirect = parsed.tokens.includes(term) || parsed.normalizedPhrase === term;
      const mult = isDirect ? 1.0 : 0.85;

      if (matchesTokenOrCanonical(nameLower, canonicalLower, term)) {
        groupMatched = true;
        groupBest = Math.max(groupBest, Math.round(500 * mult));
        bestTier = Math.max(bestTier, 500);
      } else if (prefixTokenOrCanonical(nameLower, canonicalLower, term)) {
        groupMatched = true;
        groupBest = Math.max(groupBest, Math.round(400 * mult));
        bestTier = Math.max(bestTier, 400);
      } else if (
        kwLower.includes(term) ||
        catLower.includes(term) ||
        kwLower.some((k) => containsTerm(k, term)) ||
        catLower.some((c) => containsTerm(c, term))
      ) {
        groupMatched = true;
        groupBest = Math.max(groupBest, Math.round(300 * mult));
        bestTier = Math.max(bestTier, 300);
      } else if (term.includes(" ") && (containsTerm(descLower, term) || containsTerm(kwText, term))) {
        groupMatched = true;
        groupBest = Math.max(groupBest, Math.round(200 * mult));
        bestTier = Math.max(bestTier, 200);
      } else if (containsTerm(nameLower, term)) {
        groupMatched = true;
        groupBest = Math.max(groupBest, Math.round(160 * mult));
        bestTier = Math.max(bestTier, 160);
      } else if (containsTerm(descLower, term)) {
        groupMatched = true;
        groupBest = Math.max(groupBest, Math.round(100 * mult));
        bestTier = Math.max(bestTier, 100);
      }
    }
    if (groupMatched) {
      coveredGroups++;
      score += groupBest;
    }
  }

  const matched = coveredGroups > 0;
  const allTermsCovered = coveredGroups === parsed.expandedGroups.length;
  if (allTermsCovered && matched) {
    score += 1000;
  }

  return {
    matched,
    allTermsCovered,
    coveredGroups,
    tier: bestTier,
    score,
  };
}

export interface SearchPackagesOptions {
  q?: string;
  limit?: number;
  offset?: number;
  sort?: SearchSortMode;
  category?: string;
  official?: boolean | null;
}

export interface SearchPackagesResult {
  packages: SearchablePackage[];
  limit: number;
  offset: number;
  total: number;
  packages_total: number;
  versions_total: number;
}

/**
 * Loads all candidate packages enriched with release policy, official status, active catalog
 * corrections, deprecation status, discovery keywords/categories, and verified download buckets.
 * Uses D1-safe chunked bind parameters (<= 90 per statement).
 */
export async function loadEnrichedCatalogRows(
  db: RegistryDb,
  options: { officialFilter?: boolean | null; literalPattern?: string | null } = {},
): Promise<SearchablePackage[]> {
  let pkgRows: Array<{
    name: string;
    canonical_name: string;
    description: string;
    license: string;
    repository: string;
    homepage: string;
    downloads: number;
    updated_at: string;
  }>;

  if (options.literalPattern !== undefined && options.literalPattern !== null) {
    const pattern = options.literalPattern;
    pkgRows = await db
      .select({
        name: packages.name,
        canonical_name: packages.canonicalName,
        description: packages.description,
        license: packages.license,
        repository: packages.repository,
        homepage: packages.homepage,
        downloads: packages.downloads,
        updated_at: packages.updatedAt,
      })
      .from(packages)
      .where(
        sql`${packages.name} LIKE ${pattern} ESCAPE '\\' OR ${packages.description} LIKE ${pattern} ESCAPE '\\'`,
      )
      .orderBy(asc(packages.canonicalName))
      .all();
  } else {
    pkgRows = await db
      .select({
        name: packages.name,
        canonical_name: packages.canonicalName,
        description: packages.description,
        license: packages.license,
        repository: packages.repository,
        homepage: packages.homepage,
        downloads: packages.downloads,
        updated_at: packages.updatedAt,
      })
      .from(packages)
      .orderBy(asc(packages.canonicalName))
      .all();
  }

  if (pkgRows.length === 0) {
    return [];
  }

  const names = pkgRows.map((r) => r.name);
  const CHUNK_SIZE = 90;
  const verRows: Array<{
    packageName: string;
    version: string;
    yanked: number;
    manifestJson: string;
  }> = [];
  const officialNames = new Set<string>();
  const deprecatedNames = new Set<string>();

  for (let i = 0; i < names.length; i += CHUNK_SIZE) {
    const chunk = names.slice(i, i + CHUNK_SIZE);
    const [verPart, officialPart, depPart] = await Promise.all([
      db
        .select({
          packageName: versions.packageName,
          version: versions.version,
          yanked: versions.yanked,
          manifestJson: versions.manifestJson,
        })
        .from(versions)
        .where(inArray(versions.packageName, chunk))
        .all(),
      db
        .select({ packageName: owners.packageName })
        .from(owners)
        .innerJoin(users, eq(users.id, owners.userId))
        .where(and(inArray(owners.packageName, chunk), eq(users.githubId, 0)))
        .all(),
      db
        .select({ packageName: packageDeprecations.packageName })
        .from(packageDeprecations)
        .where(inArray(packageDeprecations.packageName, chunk))
        .all(),
    ]);
    verRows.push(...verPart);
    for (const o of officialPart) officialNames.add(o.packageName);
    for (const d of depPart) deprecatedNames.add(d.packageName);
  }

  const [correctionsMap, downloadTotalsMap] = await Promise.all([
    getActiveDescriptionCorrections(db, names),
    getPackageDownloadTotalsMap(db, names),
  ]);

  const versionsByPkg = new Map<string, typeof verRows>();
  for (const vr of verRows) {
    let list = versionsByPkg.get(vr.packageName);
    if (!list) {
      list = [];
      versionsByPkg.set(vr.packageName, list);
    }
    list.push(vr);
  }

  const enriched: SearchablePackage[] = [];
  for (const row of pkgRows) {
    const isOfficial = officialNames.has(row.name);
    if (options.officialFilter === true && !isOfficial) continue;
    if (options.officialFilter === false && isOfficial) continue;

    const pkgVersions = versionsByPkg.get(row.name) ?? [];
    const policy = selectReleasePolicy(pkgVersions);
    const sorted = sortVersionsSemVerDesc(pkgVersions);
    const selectedVersion = policy.default_version ?? sorted[0]?.version ?? null;
    const selectedRow = selectedVersion
      ? pkgVersions.find((v) => v.version === selectedVersion)
      : undefined;
    const meta = extractReleaseMetadata(selectedRow?.manifestJson);
    const enrichment = getCatalogEnrichment(row.canonical_name);

    const description =
      meta.description.trim().length > 0
        ? meta.description
        : (correctionsMap.get(row.name) ?? row.description);
    const license = meta.valid ? meta.license : row.license;
    const repository = meta.valid ? meta.repository : row.repository;
    const homepage = meta.valid ? meta.homepage : row.homepage;

    const keywords = mergeDiscoveryTerms(meta.keywords, enrichment?.keywords ?? []);
    const categories = mergeDiscoveryTerms(meta.categories, enrichment?.categories ?? []);
    const verifiedDownloads = downloadTotalsMap.get(row.name);
    const downloadsStatus: DownloadsStatus = verifiedDownloads !== undefined ? "available" : "unavailable";
    const yankedCount = pkgVersions.filter((v) => v.yanked !== 0).length;

    enriched.push({
      name: row.name,
      canonical_name: row.canonical_name,
      description,
      license,
      repository,
      homepage,
      downloads: verifiedDownloads ?? 0,
      downloads_status: downloadsStatus,
      updated_at: row.updated_at,
      official: isOfficial,
      ...(selectedVersion ? { latest_version: selectedVersion } : {}),
      recommended_stable: policy.recommended_stable,
      latest_preview: policy.latest_preview,
      all_yanked: policy.all_yanked,
      version_count: pkgVersions.length,
      yanked_count: yankedCount,
      categories,
      keywords,
      deprecated: deprecatedNames.has(row.name),
    });
  }

  return enriched;
}

export async function searchPackages(
  db: RegistryDb,
  options: SearchPackagesOptions = {},
): Promise<SearchPackagesResult> {
  const rawLimit = options.limit ?? 20;
  const rawOffset = options.offset ?? 0;
  const limit = Number.isInteger(rawLimit) && rawLimit >= 1 ? Math.min(rawLimit, MAX_SEARCH_LIMIT) : 20;
  const offset = Number.isInteger(rawOffset) && rawOffset >= 0 ? rawOffset : 0;

  const parsed = parseSearchQuery(options.q ?? "");
  const categoryFilter = options.category?.trim().toLowerCase() || null;
  const officialFilter =
    options.official === true ? true : options.official === false ? false : null;
  const sortMode: SearchSortMode =
    options.sort ?? (parsed.tokens.length > 0 ? "relevance" : "recent");

  // Push wildcard-only literal queries directly down into parameterized escaped SQL LIKE.
  const literalPattern = parsed.literalWildcardOnly && parsed.tokens.length === 1
    ? `%${escapeSqlLike(parsed.tokens[0]!)}%`
    : null;

  const [allRows, pkgCountRow, verCountRow] = await Promise.all([
    loadEnrichedCatalogRows(db, {
      officialFilter,
      literalPattern,
    }),
    db.select({ total: sql<number>`COUNT(*)` }).from(packages).get(),
    db.select({ total: sql<number>`COUNT(*)` }).from(versions).get(),
  ]);

  // Identical filter predicate used for both `total` count and paginated `packages`.
  const scored: Array<{ pkg: SearchablePackage; score: SearchScore }> = [];
  for (const pkg of allRows) {
    if (categoryFilter && !pkg.categories.includes(categoryFilter)) {
      continue;
    }
    const sc = scoreSearchCandidate(pkg, parsed);
    if (!sc.matched) {
      continue;
    }
    scored.push({ pkg, score: sc });
  }

  scored.sort((a, b) => {
    if (sortMode === "relevance" && parsed.tokens.length > 0) {
      if (a.score.allTermsCovered !== b.score.allTermsCovered) {
        return a.score.allTermsCovered ? -1 : 1;
      }
      if (a.score.coveredGroups !== b.score.coveredGroups) {
        return b.score.coveredGroups - a.score.coveredGroups;
      }
      if (a.score.tier !== b.score.tier) {
        return b.score.tier - a.score.tier;
      }
      if (a.score.score !== b.score.score) {
        return b.score.score - a.score.score;
      }
    } else if (sortMode === "downloads") {
      if (a.pkg.downloads !== b.pkg.downloads) {
        return b.pkg.downloads - a.pkg.downloads;
      }
    } else if (sortMode === "recent") {
      if (a.pkg.updated_at !== b.pkg.updated_at) {
        return a.pkg.updated_at < b.pkg.updated_at ? 1 : -1;
      }
    }
    // Stable canonical name tie-break.
    return a.pkg.canonical_name < b.pkg.canonical_name
      ? -1
      : a.pkg.canonical_name > b.pkg.canonical_name
        ? 1
        : 0;
  });

  const total = scored.length;
  const page = scored.slice(offset, offset + limit).map((item) => item.pkg);

  return {
    packages: page,
    limit,
    offset,
    total,
    packages_total: Number(pkgCountRow?.total ?? 0),
    versions_total: Number(verCountRow?.total ?? 0),
  };
}
