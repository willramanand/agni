import { sql } from "drizzle-orm";
import { drizzle } from "drizzle-orm/d1";
import { check, index, integer, primaryKey, sqliteTable, text } from "drizzle-orm/sqlite-core";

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
};

export function createDb(d1: D1Database) {
  return drizzle(d1, { schema });
}

export type RegistryDb = ReturnType<typeof createDb>;
