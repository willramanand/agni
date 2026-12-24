import { sql } from "drizzle-orm";
import { drizzle } from "drizzle-orm/d1";
import {
  check,
  foreignKey,
  index,
  integer,
  primaryKey,
  sqliteTable,
  text,
  uniqueIndex,
} from "drizzle-orm/sqlite-core";

export const users = sqliteTable("users", {
  id: integer("id").primaryKey({ autoIncrement: true }),
  githubId: integer("github_id").notNull().unique(),
  githubLogin: text("github_login").notNull(),
  displayName: text("display_name").notNull().default(""),
  githubCreatedAt: text("github_created_at"),
  createdAt: text("created_at").notNull(),
  updatedAt: text("updated_at").notNull(),
});

export const tokens = sqliteTable(
  "tokens",
  {
    id: integer("id").primaryKey({ autoIncrement: true }),
    userId: integer("user_id")
      .notNull()
      .references(() => users.id, { onDelete: "cascade" }),
    name: text("name").notNull(),
    tokenPrefix: text("token_prefix").notNull(),
    tokenHash: text("token_hash").notNull().unique(),
    scopes: text("scopes").notNull(),
    expiresAt: text("expires_at"),
    lastUsedAt: text("last_used_at"),
    revokedAt: text("revoked_at"),
    createdAt: text("created_at").notNull(),
  },
  (t) => [index("idx_tokens_user").on(t.userId)],
);

export const packages = sqliteTable("packages", {
  name: text("name").primaryKey(),
  canonicalName: text("canonical_name").notNull().unique(),
  description: text("description").notNull().default(""),
  repository: text("repository").notNull().default(""),
  license: text("license").notNull().default(""),
  homepage: text("homepage").notNull().default(""),
  readmeMd: text("readme_md").notNull().default(""),
  downloads: integer("downloads").notNull().default(0),
  createdBy: integer("created_by")
    .notNull()
    .references(() => users.id),
  createdAt: text("created_at").notNull(),
  updatedAt: text("updated_at").notNull(),
});

export const versions = sqliteTable(
  "versions",
  {
    packageName: text("package_name")
      .notNull()
      .references(() => packages.name, { onDelete: "restrict" }),
    version: text("version").notNull(),
    archiveSha256: text("archive_sha256").notNull(),
    treeBlake3: text("tree_blake3").notNull(),
    sizeBytes: integer("size_bytes").notNull(),
    yanked: integer("yanked").notNull().default(0),
    yankedReason: text("yanked_reason").notNull().default(""),
    yankedAt: text("yanked_at"),
    manifestJson: text("manifest_json").notNull(),
    depsJson: text("deps_json").notNull(),
    featuresJson: text("features_json").notNull(),
    readmeMd: text("readme_md").notNull().default(""),
    downloads: integer("downloads").notNull().default(0),
    publishedBy: integer("published_by")
      .notNull()
      .references(() => users.id),
    publishedAt: text("published_at").notNull(),
  },
  (t) => [
    primaryKey({ columns: [t.packageName, t.version] }),
    index("idx_versions_pkg").on(t.packageName, t.publishedAt),
    check("versions_yanked_chk", sql`${t.yanked} IN (0, 1)`),
  ],
);

export const owners = sqliteTable(
  "owners",
  {
    packageName: text("package_name")
      .notNull()
      .references(() => packages.name, { onDelete: "cascade" }),
    userId: integer("user_id")
      .notNull()
      .references(() => users.id, { onDelete: "cascade" }),
    role: text("role").notNull().default("owner"),
    addedBy: integer("added_by")
      .notNull()
      .references(() => users.id),
    addedAt: text("added_at").notNull(),
  },
  (t) => [
    primaryKey({ columns: [t.packageName, t.userId] }),
    index("idx_owners_user").on(t.userId),
    check("owners_role_chk", sql`${t.role} IN ('owner')`),
  ],
);

export const oauthStates = sqliteTable("oauth_states", {
  stateHash: text("state_hash").primaryKey(),
  pkceChallenge: text("pkce_challenge").notNull(),
  loopbackPort: integer("loopback_port"),
  expiresAt: integer("expires_at").notNull(),
  consumedAt: integer("consumed_at"),
  clientState: text("client_state"),
});

export const oauthCodes = sqliteTable("oauth_codes", {
  codeHash: text("code_hash").primaryKey(),
  userId: integer("user_id")
    .notNull()
    .references(() => users.id, { onDelete: "cascade" }),
  pkceChallenge: text("pkce_challenge").notNull(),
  loopbackPort: integer("loopback_port").notNull(),
  expiresAt: integer("expires_at").notNull(),
  consumedAt: integer("consumed_at"),
});

export const deviceFlows = sqliteTable("device_flows", {
  flowHash: text("flow_hash").primaryKey(),
  githubDeviceCode: text("github_device_code").notNull(),
  tokenName: text("token_name").notNull(),
  scopes: text("scopes").notNull(),
  expiresAt: integer("expires_at").notNull(),
  consumedAt: integer("consumed_at"),
});

export const rateLimits = sqliteTable("rate_limits", {
  bucketKey: text("bucket_key").primaryKey(),
  windowStart: integer("window_start").notNull(),
  count: integer("count").notNull(),
});

export const auditLog = sqliteTable(
  "audit_log",
  {
    id: integer("id").primaryKey({ autoIncrement: true }),
    actorUserId: integer("actor_user_id").references(() => users.id),
    tokenId: integer("token_id").references(() => tokens.id),
    action: text("action").notNull(),
    packageName: text("package_name"),
    version: text("version"),
    detailJson: text("detail_json").notNull().default("{}"),
    ipHash: text("ip_hash").notNull().default(""),
    createdAt: text("created_at").notNull(),
  },
  (t) => [index("idx_audit_pkg_time").on(t.packageName, t.createdAt)],
);

export const reverseDeps = sqliteTable(
  "reverse_deps",
  {
    depName: text("dep_name").notNull(),
    packageName: text("package_name")
      .notNull()
      .references(() => packages.name, { onDelete: "cascade" }),
    version: text("version").notNull(),
  },
  (t) => [
    primaryKey({ columns: [t.depName, t.packageName, t.version] }),
    index("idx_reverse_deps_dep").on(t.depName),
  ],
);

export const catalogCorrections = sqliteTable(
  "catalog_corrections",
  {
    id: integer("id").primaryKey({ autoIncrement: true }),
    packageName: text("package_name")
      .notNull()
      .references(() => packages.name, { onDelete: "cascade" }),
    field: text("field").notNull(),
    correctedValue: text("corrected_value").notNull(),
    previousValue: text("previous_value").notNull().default(""),
    origin: text("origin").notNull(),
    actor: text("actor").notNull(),
    status: text("status").notNull().default("active"),
    appliedAt: text("applied_at").notNull(),
    retiredAt: text("retired_at"),
    rolledBackAt: text("rolled_back_at"),
  },
  (t) => [
    uniqueIndex("idx_catalog_corrections_active")
      .on(t.packageName, t.field)
      .where(sql`${t.status} = 'active'`),
    index("idx_catalog_corrections_pkg").on(t.packageName, t.appliedAt),
    check("catalog_corrections_status_chk", sql`${t.status} IN ('active', 'retired', 'rolled_back')`),
  ],
);

export const downloadBuckets = sqliteTable(
  "download_buckets",
  {
    bucketDate: text("bucket_date").notNull(),
    packageName: text("package_name")
      .notNull()
      .references(() => packages.name, { onDelete: "cascade" }),
    version: text("version").notNull(),
    downloadCount: integer("download_count").notNull(),
    source: text("source").notNull().default("edge_log"),
    importedAt: text("imported_at").notNull(),
  },
  (t) => [
    primaryKey({ columns: [t.bucketDate, t.packageName, t.version] }),
    foreignKey({
      columns: [t.packageName, t.version],
      foreignColumns: [versions.packageName, versions.version],
    }).onDelete("cascade"),
    index("idx_download_buckets_pkg").on(t.packageName, t.version, t.bucketDate),
    check("download_buckets_count_chk", sql`${t.downloadCount} >= 0`),
  ],
);

export const docBuilds = sqliteTable(
  "doc_builds",
  {
    packageName: text("package_name").notNull(),
    version: text("version").notNull(),
    state: text("state").notNull(),
    compilerVersion: text("compiler_version").notNull().default(""),
    generatorVersion: text("generator_version").notNull().default(""),
    indexUrl: text("index_url"),
    summary: text("summary").notNull().default(""),
    updatedAt: text("updated_at").notNull(),
  },
  (t) => [
    primaryKey({ columns: [t.packageName, t.version] }),
    foreignKey({
      columns: [t.packageName, t.version],
      foreignColumns: [versions.packageName, versions.version],
    }).onDelete("cascade"),
    check(
      "doc_builds_state_chk",
      sql`${t.state} IN ('not_built', 'pending', 'building', 'ready', 'failed', 'unsupported')`,
    ),
  ],
);

export const packageDeprecations = sqliteTable("package_deprecations", {
  packageName: text("package_name")
    .primaryKey()
    .references(() => packages.name, { onDelete: "cascade" }),
  reason: text("reason").notNull().default(""),
  replacementPackage: text("replacement_package"),
  deprecatedBy: integer("deprecated_by").references(() => users.id),
  deprecatedAt: text("deprecated_at").notNull(),
  updatedAt: text("updated_at").notNull(),
});

export const advisories = sqliteTable(
  "advisories",
  {
    id: text("id").primaryKey(),
    packageName: text("package_name").notNull(),
    affectedVersions: text("affected_versions").notNull(),
    patchedVersions: text("patched_versions"),
    severity: text("severity").notNull().default("medium"),
    title: text("title").notNull(),
    summary: text("summary").notNull().default(""),
    referenceUrl: text("reference_url"),
    state: text("state").notNull(),
    publishedAt: text("published_at"),
    withdrawnAt: text("withdrawn_at"),
    updatedAt: text("updated_at").notNull(),
  },
  (t) => [
    index("idx_advisories_pkg_state").on(t.packageName, t.state),
    check("advisories_severity_chk", sql`${t.severity} IN ('low', 'medium', 'high', 'critical')`),
    check("advisories_state_chk", sql`${t.state} IN ('reported', 'reviewed', 'draft', 'published', 'withdrawn')`),
  ],
);

export const auditLogs = sqliteTable(
  "audit_logs",
  {
    id: integer("id").primaryKey({ autoIncrement: true }),
    actorUserId: integer("actor_user_id").references(() => users.id),
    tokenId: integer("token_id").references(() => tokens.id),
    actorLabel: text("actor_label").notNull().default(""),
    action: text("action").notNull(),
    packageName: text("package_name"),
    version: text("version"),
    detailJson: text("detail_json").notNull().default("{}"),
    ipHash: text("ip_hash").notNull().default(""),
    createdAt: text("created_at").notNull(),
  },
  (t) => [index("idx_audit_logs_pkg_time").on(t.packageName, t.createdAt)],
);

export const organizations = sqliteTable("organizations", {
  id: integer("id").primaryKey({ autoIncrement: true }),
  slug: text("slug").notNull().unique(),
  displayName: text("display_name").notNull().default(""),
  createdBy: integer("created_by")
    .notNull()
    .references(() => users.id),
  createdAt: text("created_at").notNull(),
});

export const orgMembers = sqliteTable(
  "org_members",
  {
    orgId: integer("org_id")
      .notNull()
      .references(() => organizations.id, { onDelete: "cascade" }),
    userId: integer("user_id")
      .notNull()
      .references(() => users.id, { onDelete: "cascade" }),
    role: text("role").notNull(),
    addedBy: integer("added_by")
      .notNull()
      .references(() => users.id),
    addedAt: text("added_at").notNull(),
  },
  (t) => [
    primaryKey({ columns: [t.orgId, t.userId] }),
    index("idx_org_members_user").on(t.userId),
    check("org_members_role_chk", sql`${t.role} IN ('owner', 'publisher', 'reader')`),
  ],
);

export const ownerInvitations = sqliteTable(
  "owner_invitations",
  {
    id: integer("id").primaryKey({ autoIncrement: true }),
    packageName: text("package_name")
      .notNull()
      .references(() => packages.name, { onDelete: "cascade" }),
    inviteeGithubLogin: text("invitee_github_login").notNull(),
    invitedBy: integer("invited_by")
      .notNull()
      .references(() => users.id),
    tokenHash: text("token_hash").notNull().unique(),
    expiresAt: text("expires_at").notNull(),
    acceptedAt: text("accepted_at"),
    revokedAt: text("revoked_at"),
    createdAt: text("created_at").notNull(),
  },
  (t) => [index("idx_owner_invitations_pkg").on(t.packageName, t.createdAt)],
);

export const trustedPublishers = sqliteTable(
  "trusted_publishers",
  {
    id: integer("id").primaryKey({ autoIncrement: true }),
    packageName: text("package_name")
      .notNull()
      .references(() => packages.name, { onDelete: "cascade" }),
    issuer: text("issuer").notNull().default("https://token.actions.githubusercontent.com"),
    audience: text("audience").notNull(),
    repositoryOwner: text("repository_owner").notNull(),
    repositoryName: text("repository_name").notNull(),
    workflowFilename: text("workflow_filename").notNull(),
    refPattern: text("ref_pattern").notNull(),
    environment: text("environment"),
    enabled: integer("enabled").notNull().default(1),
    createdBy: integer("created_by")
      .notNull()
      .references(() => users.id),
    createdAt: text("created_at").notNull(),
  },
  (t) => [
    index("idx_trusted_publishers_pkg").on(t.packageName, t.enabled),
    check("trusted_publishers_enabled_chk", sql`${t.enabled} IN (0, 1)`),
  ],
);

export const oidcNonces = sqliteTable(
  "oidc_nonces",
  {
    jtiHash: text("jti_hash").primaryKey(),
    expiresAt: integer("expires_at").notNull(),
    consumedAt: integer("consumed_at").notNull(),
  },
  (t) => [index("idx_oidc_nonces_exp").on(t.expiresAt)],
);

export const schema = {
  users,
  tokens,
  packages,
  versions,
  owners,
  reverseDeps,
  oauthStates,
  oauthCodes,
  deviceFlows,
  rateLimits,
  auditLog,
  catalogCorrections,
  downloadBuckets,
  docBuilds,
  packageDeprecations,
  advisories,
  auditLogs,
  organizations,
  orgMembers,
  ownerInvitations,
  trustedPublishers,
  oidcNonces,
};

export function createDb(d1: D1Database) {
  return drizzle(d1, { schema });
}

export type RegistryDb = ReturnType<typeof createDb>;
