import { and, eq, inArray, sql } from "drizzle-orm";
import { extractReleaseMetadata, selectReleasePolicy } from "./release_policy.js";
import type { RegistryDb } from "./schema.js";
import { auditLogs, catalogCorrections, packages, versions } from "./schema.js";
import { canonicalPackageName } from "./validate.js";

export interface CatalogEnrichment {
  canonical_name: string;
  keywords: readonly string[];
  categories: readonly string[];
  default_description: string;
}

/**
 * Built-in read-only catalog enrichment map so task-based queries work for official packages
 * even before packages publish explicit `[package].keywords` / `[package].categories`.
 */
const OFFICIAL_CATALOG_ENRICHMENT: Readonly<Record<string, CatalogEnrichment>> = {
  weft: {
    canonical_name: "weft",
    categories: ["web", "http", "framework"],
    keywords: ["web", "framework", "http", "server", "router", "routing", "middleware", "api", "html", "rest"],
    default_description: "Web framework for HTTP routing, middleware, and server applications in Agni.",
  },
  warp: {
    canonical_name: "warp",
    categories: ["database", "sql", "storage"],
    keywords: ["sql", "database", "db", "query", "orm", "sqlite", "postgres", "migrations", "pool"],
    default_description: "SQL database toolkit and query layer for Agni applications.",
  },
  sql_sqlite: {
    canonical_name: "sql_sqlite",
    categories: ["database", "sql"],
    keywords: ["sql", "sqlite", "database", "db", "embedded", "storage", "query"],
    default_description: "Embedded SQLite database driver and SQL query bindings for Agni.",
  },
  cord: {
    canonical_name: "cord",
    categories: ["cli", "terminal"],
    keywords: ["cli", "command", "line", "command line", "args", "flags", "parser", "subcommand", "terminal", "shell"],
    default_description: "Command-line argument parser and CLI application framework for Agni.",
  },
  rhift: {
    canonical_name: "rhift",
    categories: ["networking", "async", "http"],
    keywords: ["http", "client", "async", "network", "networking", "tls", "socket", "io", "rpc"],
    default_description: "Async networking and HTTP client runtime primitives for Agni.",
  },
  veyl: {
    canonical_name: "veyl",
    categories: ["ui", "desktop", "graphics"],
    keywords: ["ui", "gui", "desktop", "desktop ui", "window", "widget", "canvas", "graphics", "gpu", "rendering"],
    default_description: "Desktop UI toolkit and GPU-accelerated rendering components for Agni.",
  },
  seam: {
    canonical_name: "seam",
    categories: ["ui", "desktop", "layout"],
    keywords: ["ui", "gui", "desktop", "desktop ui", "layout", "widgets", "forms", "interface", "components"],
    default_description: "Cross-platform desktop UI layout and widget framework for Agni.",
  },
};

export function getCatalogEnrichment(nameOrCanonical: string): CatalogEnrichment | null {
  const canonical = canonicalPackageName(nameOrCanonical.toLowerCase());
  return OFFICIAL_CATALOG_ENRICHMENT[canonical] ?? null;
}

export function listCatalogEnrichments(): readonly CatalogEnrichment[] {
  return Object.values(OFFICIAL_CATALOG_ENRICHMENT);
}

export function mergeDiscoveryTerms(
  manifestTerms: readonly string[],
  enrichmentTerms: readonly string[],
): string[] {
  const seen = new Set<string>();
  const out: string[] = [];
  for (const term of [...manifestTerms, ...enrichmentTerms]) {
    const norm = term.trim().toLowerCase();
    if (norm.length === 0 || seen.has(norm)) continue;
    seen.add(norm);
    out.push(norm);
  }
  return out;
}

export interface CatalogCorrectionEntry {
  package_name: string;
  field?: "description";
  description: string;
  origin: string;
}

export const DEFAULT_CATALOG_CORRECTIONS: readonly CatalogCorrectionEntry[] = Object.values(
  OFFICIAL_CATALOG_ENRICHMENT,
).map((entry) => ({
  package_name: entry.canonical_name,
  field: "description" as const,
  description: entry.default_description,
  origin: "builtin:official-catalog-v1",
}));

export interface CorrectionPreviewItem {
  package_name: string;
  canonical_name: string;
  field: "description";
  action: "apply" | "retire" | "skip_has_description" | "skip_already_active" | "skip_missing";
  current_value: string;
  proposed_value: string;
  origin: string;
}

async function resolvePackageByCanonical(db: RegistryDb, pkgName: string) {
  const canonical = canonicalPackageName(pkgName.toLowerCase());
  return db
    .select({
      name: packages.name,
      canonicalName: packages.canonicalName,
      description: packages.description,
    })
    .from(packages)
    .where(eq(packages.canonicalName, canonical))
    .get();
}

async function getRecommendedReleaseDescription(
  db: RegistryDb,
  packageName: string,
): Promise<{ hasRelease: boolean; description: string }> {
  const verRows = await db
    .select({
      version: versions.version,
      yanked: versions.yanked,
      manifestJson: versions.manifestJson,
    })
    .from(versions)
    .where(eq(versions.packageName, packageName))
    .all();

  if (verRows.length === 0) {
    return { hasRelease: false, description: "" };
  }
  const policy = selectReleasePolicy(verRows);
  if (!policy.default_version) {
    return { hasRelease: false, description: "" };
  }
  const selected = verRows.find((r) => r.version === policy.default_version);
  if (!selected) {
    return { hasRelease: false, description: "" };
  }
  const meta = extractReleaseMetadata(selected.manifestJson);
  return { hasRelease: true, description: meta.description.trim() };
}

/**
 * Dry-run preview of idempotent catalog description corrections.
 * Only fills blank descriptions for verified canonical packages and flags active corrections
 * to retire once the recommended release supplies its own description.
 */
export async function previewCatalogCorrections(
  db: RegistryDb,
  corrections: readonly CatalogCorrectionEntry[] = DEFAULT_CATALOG_CORRECTIONS,
): Promise<CorrectionPreviewItem[]> {
  const items: CorrectionPreviewItem[] = [];
  const seenCanonicals = new Set<string>();

  for (const entry of corrections) {
    const field = entry.field ?? "description";
    const proposed = entry.description.trim();
    const canonical = canonicalPackageName(entry.package_name.toLowerCase());
    seenCanonicals.add(canonical);

    const pkg = await resolvePackageByCanonical(db, entry.package_name);
    if (!pkg) {
      items.push({
        package_name: entry.package_name,
        canonical_name: canonical,
        field,
        action: "skip_missing",
        current_value: "",
        proposed_value: proposed,
        origin: entry.origin,
      });
      continue;
    }

    const active = await db
      .select()
      .from(catalogCorrections)
      .where(
        and(
          eq(catalogCorrections.packageName, pkg.name),
          eq(catalogCorrections.field, field),
          eq(catalogCorrections.status, "active"),
        ),
      )
      .get();

    const releaseDesc = await getRecommendedReleaseDescription(db, pkg.name);
    if (releaseDesc.description.length > 0) {
      items.push({
        package_name: pkg.name,
        canonical_name: pkg.canonicalName,
        field,
        action: active ? "retire" : "skip_has_description",
        current_value: releaseDesc.description,
        proposed_value: releaseDesc.description,
        origin: active?.origin ?? entry.origin,
      });
      continue;
    }

    if (active) {
      if (active.correctedValue === proposed && pkg.description === proposed) {
        items.push({
          package_name: pkg.name,
          canonical_name: pkg.canonicalName,
          field,
          action: "skip_already_active",
          current_value: pkg.description,
          proposed_value: proposed,
          origin: entry.origin,
        });
        continue;
      }
      if (pkg.description.trim().length > 0 && pkg.description !== active.correctedValue) {
        items.push({
          package_name: pkg.name,
          canonical_name: pkg.canonicalName,
          field,
          action: "skip_has_description",
          current_value: pkg.description,
          proposed_value: proposed,
          origin: entry.origin,
        });
        continue;
      }
      items.push({
        package_name: pkg.name,
        canonical_name: pkg.canonicalName,
        field,
        action: "apply",
        current_value: pkg.description,
        proposed_value: proposed,
        origin: entry.origin,
      });
      continue;
    }

    if (pkg.description.trim().length > 0) {
      items.push({
        package_name: pkg.name,
        canonical_name: pkg.canonicalName,
        field,
        action: "skip_has_description",
        current_value: pkg.description,
        proposed_value: proposed,
        origin: entry.origin,
      });
      continue;
    }

    items.push({
      package_name: pkg.name,
      canonical_name: pkg.canonicalName,
      field,
      action: "apply",
      current_value: pkg.description,
      proposed_value: proposed,
      origin: entry.origin,
    });
  }

  // Also flag any active corrections not explicitly passed in `corrections` that should retire
  // because the package's recommended release now provides its own description.
  const allActive = await db
    .select()
    .from(catalogCorrections)
    .where(eq(catalogCorrections.status, "active"))
    .all();

  for (const active of allActive) {
    const canonical = canonicalPackageName(active.packageName.toLowerCase());
    if (seenCanonicals.has(canonical)) continue;
    const releaseDesc = await getRecommendedReleaseDescription(db, active.packageName);
    if (releaseDesc.description.length > 0) {
      items.push({
        package_name: active.packageName,
        canonical_name: canonical,
        field: "description",
        action: "retire",
        current_value: active.correctedValue,
        proposed_value: releaseDesc.description,
        origin: active.origin,
      });
    }
  }

  return items;
}

export interface ApplyCatalogCorrectionsResult {
  applied: string[];
  retired: string[];
  skipped: string[];
  changes: number;
}

/**
 * Applies idempotent catalog description corrections. Never modifies R2 archives or version rows.
 * Running twice with unchanged inputs produces zero extra changes.
 */
export async function applyCatalogCorrections(
  db: RegistryDb,
  options: {
    actor: string;
    corrections?: readonly CatalogCorrectionEntry[];
    nowIso?: string;
  },
): Promise<ApplyCatalogCorrectionsResult> {
  const nowIso = options.nowIso ?? new Date().toISOString();
  const plan = await previewCatalogCorrections(db, options.corrections ?? DEFAULT_CATALOG_CORRECTIONS);

  const applied: string[] = [];
  const retired: string[] = [];
  const skipped: string[] = [];

  for (const item of plan) {
    if (item.action === "retire") {
      await db
        .update(catalogCorrections)
        .set({ status: "retired", retiredAt: nowIso })
        .where(
          and(
            eq(catalogCorrections.packageName, item.package_name),
            eq(catalogCorrections.field, item.field),
            eq(catalogCorrections.status, "active"),
          ),
        )
        .run();

      await db
        .update(packages)
        .set({ description: item.proposed_value, updatedAt: nowIso })
        .where(eq(packages.name, item.package_name))
        .run();

      await db.insert(auditLogs).values({
        actorLabel: options.actor,
        action: "catalog.correction.retire",
        packageName: item.package_name,
        detailJson: JSON.stringify({
          field: item.field,
          origin: item.origin,
          release_description: item.proposed_value,
        }),
        createdAt: nowIso,
      });

      retired.push(item.package_name);
      continue;
    }

    if (item.action === "apply") {
      const existingActive = await db
        .select()
        .from(catalogCorrections)
        .where(
          and(
            eq(catalogCorrections.packageName, item.package_name),
            eq(catalogCorrections.field, item.field),
            eq(catalogCorrections.status, "active"),
          ),
        )
        .get();

      const previousValue = existingActive ? existingActive.previousValue : item.current_value;

      if (existingActive) {
        await db
          .update(catalogCorrections)
          .set({ status: "retired", retiredAt: nowIso })
          .where(eq(catalogCorrections.id, existingActive.id))
          .run();
      }

      await db.insert(catalogCorrections).values({
        packageName: item.package_name,
        field: item.field,
        correctedValue: item.proposed_value,
        previousValue,
        origin: item.origin,
        actor: options.actor,
        status: "active",
        appliedAt: nowIso,
      });

      await db
        .update(packages)
        .set({ description: item.proposed_value, updatedAt: nowIso })
        .where(
          and(
            eq(packages.name, item.package_name),
            sql`(${packages.description} = '' OR ${packages.description} = ${item.current_value})`,
          ),
        )
        .run();

      await db.insert(auditLogs).values({
        actorLabel: options.actor,
        action: "catalog.correction.apply",
        packageName: item.package_name,
        detailJson: JSON.stringify({
          field: item.field,
          origin: item.origin,
          previous_value: previousValue,
          corrected_value: item.proposed_value,
        }),
        createdAt: nowIso,
      });

      applied.push(item.package_name);
      continue;
    }

    skipped.push(item.package_name);
  }

  return {
    applied,
    retired,
    skipped,
    changes: applied.length + retired.length,
  };
}

export interface RollbackCatalogCorrectionResult {
  rolled_back: boolean;
  package_name: string;
  previous_value: string | null;
}

/** Rolls back an active catalog correction and restores the prior description value if unmodified. */
export async function rollbackCatalogCorrection(
  db: RegistryDb,
  packageName: string,
  options: {
    actor: string;
    field?: "description";
    nowIso?: string;
  },
): Promise<RollbackCatalogCorrectionResult> {
  const field = options.field ?? "description";
  const nowIso = options.nowIso ?? new Date().toISOString();
  const pkg = await resolvePackageByCanonical(db, packageName);
  if (!pkg) {
    return { rolled_back: false, package_name: packageName, previous_value: null };
  }

  const active = await db
    .select()
    .from(catalogCorrections)
    .where(
      and(
        eq(catalogCorrections.packageName, pkg.name),
        eq(catalogCorrections.field, field),
        eq(catalogCorrections.status, "active"),
      ),
    )
    .get();

  if (!active) {
    return { rolled_back: false, package_name: pkg.name, previous_value: null };
  }

  await db
    .update(catalogCorrections)
    .set({ status: "rolled_back", rolledBackAt: nowIso })
    .where(eq(catalogCorrections.id, active.id))
    .run();

  await db
    .update(packages)
    .set({ description: active.previousValue, updatedAt: nowIso })
    .where(and(eq(packages.name, pkg.name), eq(packages.description, active.correctedValue)))
    .run();

  await db.insert(auditLogs).values({
    actorLabel: options.actor,
    action: "catalog.correction.rollback",
    packageName: pkg.name,
    detailJson: JSON.stringify({
      field,
      origin: active.origin,
      previous_value: active.previousValue,
      corrected_value: active.correctedValue,
    }),
    createdAt: nowIso,
  });

  return {
    rolled_back: true,
    package_name: pkg.name,
    previous_value: active.previousValue,
  };
}

/** Loads active catalog description corrections for a set of package names (chunked <= 90 binds). */
export async function getActiveDescriptionCorrections(
  db: RegistryDb,
  packageNames: readonly string[],
): Promise<Map<string, string>> {
  const map = new Map<string, string>();
  if (packageNames.length === 0) return map;
  const CHUNK_SIZE = 90;
  for (let i = 0; i < packageNames.length; i += CHUNK_SIZE) {
    const chunk = packageNames.slice(i, i + CHUNK_SIZE);
    const rows = await db
      .select({
        packageName: catalogCorrections.packageName,
        correctedValue: catalogCorrections.correctedValue,
      })
      .from(catalogCorrections)
      .where(
        and(
          inArray(catalogCorrections.packageName, chunk),
          eq(catalogCorrections.field, "description"),
          eq(catalogCorrections.status, "active"),
        ),
      )
      .all();
    for (const row of rows) {
      map.set(row.packageName, row.correctedValue);
    }
  }
  return map;
}
