import { and, asc, desc, eq, isNull, sql } from "drizzle-orm";
import type { Context } from "hono";
import type { AuthenticatedSession, AuthenticatedToken, TokenScope } from "./auth.js";
import {
  authenticateBearer,
  authenticateSessionOrBearer,
  requireOAuthSession,
} from "./auth.js";
import { base64UrlNoPad, randomBytes, sha256TextHex } from "./blake3.js";
import { invalidatePackageEdgeCache } from "./index_gen.js";
import { auditLogInsert, enforceRateLimit } from "./rate_limit.js";
import type { RegistryDb } from "./schema.js";
import {
  auditLog,
  createDb,
  organizations,
  orgMembers,
  ownerInvitations,
  owners,
  packages,
  users,
} from "./schema.js";
import type { AppEnv, Env } from "./types.js";
import { clientIp, HttpError, jsonResponse, parseJsonBodyBounded } from "./types.js";
import { validatePackageName } from "./validate.js";

const PRIVATE_NO_STORE = { "cache-control": "private, no-store" };
const INVITATION_TTL_MS = 7 * 24 * 3600 * 1000;
const INVITATION_PREFIX = "agni_inv_";
const VALID_ORG_ROLES = new Set(["owner", "publisher", "reader"] as const);
type OrgRole = "owner" | "publisher" | "reader";

export async function authenticateForRead(
  request: Request,
  env: Env,
  requiredScope?: TokenScope,
): Promise<AuthenticatedToken | AuthenticatedSession> {
  if (request.headers.has("authorization")) {
    return authenticateBearer(request, env, requiredScope);
  }
  const session = await requireOAuthSession(request, env, false);
  return {
    kind: "session",
    tokenId: null,
    userId: session.userId,
    githubLogin: session.githubLogin,
  };
}

export async function isPackageOwner(
  db: RegistryDb,
  pkgName: string,
  userId: number,
): Promise<boolean> {
  const row = await db
    .select({ userId: owners.userId })
    .from(owners)
    .where(and(eq(owners.packageName, pkgName), eq(owners.userId, userId)))
    .get();
  return row !== undefined;
}

function validateOrgSlug(rawSlug: string): string {
  const slug = rawSlug.trim();
  if (slug.length < 2 || slug.length > 64) {
    throw new HttpError(400, "invalid_org_slug", "Organization slug must be 2..64 ASCII characters");
  }
  if (!/^[a-z][a-z0-9-]*[a-z0-9]$/.test(slug) || slug.includes("--")) {
    throw new HttpError(
      400,
      "invalid_org_slug",
      "Organization slug must use lowercase [a-z0-9-] and start with a letter",
    );
  }
  return slug;
}

async function requirePackageExists(db: RegistryDb, pkgName: string): Promise<void> {
  const pkg = await db
    .select({ name: packages.name })
    .from(packages)
    .where(eq(packages.name, pkgName))
    .get();
  if (!pkg) {
    throw new HttpError(404, "not_found", `Package '${pkgName}' not found`);
  }
}

async function getOrgBySlug(db: RegistryDb, slug: string) {
  const org = await db
    .select({
      id: organizations.id,
      slug: organizations.slug,
      displayName: organizations.displayName,
      createdBy: organizations.createdBy,
      createdAt: organizations.createdAt,
    })
    .from(organizations)
    .where(eq(organizations.slug, slug))
    .get();
  if (!org) {
    throw new HttpError(404, "not_found", `Organization '${slug}' not found`);
  }
  return org;
}

async function getOrgMemberRole(
  db: RegistryDb,
  orgId: number,
  userId: number,
): Promise<OrgRole | null> {
  const row = await db
    .select({ role: orgMembers.role })
    .from(orgMembers)
    .where(and(eq(orgMembers.orgId, orgId), eq(orgMembers.userId, userId)))
    .get();
  return row ? (row.role as OrgRole) : null;
}

function summarizeAuditEvent(action: string, version: string | null, detailJson: string): string {
  let detail: Record<string, unknown> = {};
  try {
    const parsed = JSON.parse(detailJson);
    if (parsed && typeof parsed === "object" && !Array.isArray(parsed)) {
      detail = parsed as Record<string, unknown>;
    }
  } catch {
    detail = {};
  }

  const pickStr = (key: string): string | null => {
    const val = detail[key];
    return typeof val === "string" && val.length > 0 ? val.slice(0, 128) : null;
  };

  switch (action) {
    case "pkg.publish":
      return version ? `Published version ${version}` : "Published package version";
    case "pkg.yank":
      return version ? `Yanked version ${version}` : "Yanked package version";
    case "pkg.unyank":
      return version ? `Unyanked version ${version}` : "Unyanked package version";
    case "pkg.deprecate":
      return "Marked package as deprecated";
    case "pkg.undeprecate":
      return "Cleared package deprecation";
    case "owner.add": {
      const target = pickStr("target_login");
      return target ? `Added owner ${target}` : "Added package owner";
    }
    case "owner.remove": {
      const target = pickStr("target_login");
      return target ? `Removed owner ${target}` : "Removed package owner";
    }
    case "owner.invite": {
      const invitee = pickStr("invitee_github_login");
      return invitee ? `Invited ${invitee} as owner` : "Created owner invitation";
    }
    case "owner.invite_accept": {
      const login = pickStr("accepted_by");
      return login ? `${login} accepted owner invitation` : "Accepted owner invitation";
    }
    case "owner.transfer": {
      const to = pickStr("to_login");
      const removedSelf = detail["removed_self"] === true;
      if (to) {
        return removedSelf
          ? `Transferred ownership to ${to} (caller removed)`
          : `Transferred ownership to ${to}`;
      }
      return "Transferred package ownership";
    }
    case "trusted_publisher.create": {
      const owner = pickStr("repository_owner");
      const repo = pickStr("repository_name");
      const wf = pickStr("workflow_filename");
      return owner && repo && wf
        ? `Added trusted publisher ${owner}/${repo} (${wf})`
        : "Added trusted publisher policy";
    }
    case "trusted_publisher.delete":
      return "Removed trusted publisher policy";
    case "oidc.token_exchange":
      return "Minted short-lived OIDC publish token";
    default:
      return version ? `${action} (${version})` : action;
  }
}

export async function handleListOrgs(c: Context<AppEnv>): Promise<Response> {
  const auth = await authenticateForRead(c.req.raw, c.env, "owner");
  const db = createDb(c.env.DB);
  const rows = await db
    .select({
      id: organizations.id,
      slug: organizations.slug,
      display_name: organizations.displayName,
      role: orgMembers.role,
      created_at: organizations.createdAt,
    })
    .from(orgMembers)
    .innerJoin(organizations, eq(organizations.id, orgMembers.orgId))
    .where(eq(orgMembers.userId, auth.userId))
    .orderBy(asc(organizations.slug))
    .all();

  return jsonResponse({ orgs: rows }, 200, PRIVATE_NO_STORE);
}

export async function handleCreateOrg(c: Context<AppEnv>): Promise<Response> {
  const auth = await authenticateSessionOrBearer(c.req.raw, c.env, "owner");
  const db = createDb(c.env.DB);
  await enforceRateLimit(db, `org:create:${auth.userId}`, 3600, 20);

  const body = await parseJsonBodyBounded<{ slug?: unknown; display_name?: unknown }>(c.req.raw);
  if (typeof body.slug !== "string") {
    throw new HttpError(400, "invalid_org_slug", "Expected string slug");
  }
  const slug = validateOrgSlug(body.slug);
  const displayName =
    typeof body.display_name === "string" ? body.display_name.trim().slice(0, 128) : slug;
  const nowIso = new Date().toISOString();

  let inserted: { id: number; slug: string; displayName: string; createdAt: string } | undefined;
  try {
    inserted = await db
      .insert(organizations)
      .values({
        slug,
        displayName,
        createdBy: auth.userId,
        createdAt: nowIso,
      })
      .returning({
        id: organizations.id,
        slug: organizations.slug,
        displayName: organizations.displayName,
        createdAt: organizations.createdAt,
      })
      .get();
  } catch (err) {
    const msg = err instanceof Error ? err.message : String(err);
    if (msg.includes("UNIQUE constraint failed")) {
      throw new HttpError(409, "org_exists", `Organization '${slug}' already exists`);
    }
    throw err;
  }

  if (!inserted) {
    throw new HttpError(500, "db_error", "Failed to create organization");
  }

  try {
    await db.insert(orgMembers).values({
      orgId: inserted.id,
      userId: auth.userId,
      role: "owner",
      addedBy: auth.userId,
      addedAt: nowIso,
    });
  } catch (err) {
    await db.delete(organizations).where(eq(organizations.id, inserted.id)).catch(() => {});
    throw err;
  }

  return jsonResponse(
    {
      org: {
        id: inserted.id,
        slug: inserted.slug,
        display_name: inserted.displayName,
        role: "owner",
        created_at: inserted.createdAt,
      },
    },
    201,
    PRIVATE_NO_STORE,
  );
}

export async function handleListOrgMembers(c: Context<AppEnv>, rawSlug: string): Promise<Response> {
  const auth = await authenticateForRead(c.req.raw, c.env, "owner");
  const slug = validateOrgSlug(rawSlug);
  const db = createDb(c.env.DB);
  const org = await getOrgBySlug(db, slug);
  const callerRole = await getOrgMemberRole(db, org.id, auth.userId);
  if (!callerRole) {
    throw new HttpError(403, "forbidden", `User '${auth.githubLogin}' is not a member of '${slug}'`);
  }

  const members = await db
    .select({
      github_login: users.githubLogin,
      role: orgMembers.role,
      added_at: orgMembers.addedAt,
    })
    .from(orgMembers)
    .innerJoin(users, eq(users.id, orgMembers.userId))
    .where(eq(orgMembers.orgId, org.id))
    .orderBy(asc(users.githubLogin))
    .all();

  return jsonResponse({ org: org.slug, members }, 200, PRIVATE_NO_STORE);
}

export async function handleAddOrgMember(c: Context<AppEnv>, rawSlug: string): Promise<Response> {
  const auth = await authenticateSessionOrBearer(c.req.raw, c.env, "owner");
  const slug = validateOrgSlug(rawSlug);
  const db = createDb(c.env.DB);
  await enforceRateLimit(db, `org:member:${auth.userId}`, 3600, 60);

  const org = await getOrgBySlug(db, slug);
  const callerRole = await getOrgMemberRole(db, org.id, auth.userId);
  if (callerRole !== "owner") {
    throw new HttpError(403, "forbidden", `Only organization owners can manage members of '${slug}'`);
  }

  const body = await parseJsonBodyBounded<{ github_login?: unknown; role?: unknown }>(c.req.raw);
  if (typeof body.github_login !== "string" || body.github_login.trim().length === 0) {
    throw new HttpError(400, "invalid_request", "Expected non-empty github_login string");
  }
  if (typeof body.role !== "string" || !VALID_ORG_ROLES.has(body.role as OrgRole)) {
    throw new HttpError(400, "invalid_role", "Role must be one of: owner, publisher, reader");
  }
  const role = body.role as OrgRole;
  const trimmedLogin = body.github_login.trim();

  const targetUser = await db
    .select({ id: users.id, githubLogin: users.githubLogin })
    .from(users)
    .where(sql`lower(${users.githubLogin}) = lower(${trimmedLogin})`)
    .get();
  if (!targetUser) {
    throw new HttpError(404, "user_not_found", `GitHub user '${trimmedLogin}' has not logged in yet`);
  }

  const nowIso = new Date().toISOString();
  const ins = await db
    .insert(orgMembers)
    .values({
      orgId: org.id,
      userId: targetUser.id,
      role,
      addedBy: auth.userId,
      addedAt: nowIso,
    })
    .onConflictDoNothing({ target: [orgMembers.orgId, orgMembers.userId] })
    .run();

  if ((ins.meta.changes ?? 0) !== 1) {
    // Existing member: atomic guard prevents demoting the last remaining org owner.
    const upd = await db
      .update(orgMembers)
      .set({
        role,
        addedBy: auth.userId,
        addedAt: nowIso,
      })
      .where(
        and(
          eq(orgMembers.orgId, org.id),
          eq(orgMembers.userId, targetUser.id),
          sql`(${role} = 'owner' OR ${orgMembers.role} != 'owner' OR (SELECT COUNT(*) FROM ${orgMembers} WHERE ${orgMembers.orgId} = ${org.id} AND ${orgMembers.role} = 'owner') > 1)`,
        ),
      )
      .run();
    if ((upd.meta.changes ?? 0) !== 1) {
      throw new HttpError(409, "last_owner", "Cannot demote the last remaining organization owner");
    }
  }

  return jsonResponse(
    { org: org.slug, github_login: targetUser.githubLogin, role },
    201,
    PRIVATE_NO_STORE,
  );
}

export async function handleRemoveOrgMember(
  c: Context<AppEnv>,
  rawSlug: string,
  targetLogin: string,
): Promise<Response> {
  const auth = await authenticateSessionOrBearer(c.req.raw, c.env, "owner");
  const slug = validateOrgSlug(rawSlug);
  const db = createDb(c.env.DB);
  await enforceRateLimit(db, `org:member:${auth.userId}`, 3600, 60);

  const org = await getOrgBySlug(db, slug);
  const callerRole = await getOrgMemberRole(db, org.id, auth.userId);
  if (callerRole !== "owner") {
    throw new HttpError(403, "forbidden", `Only organization owners can remove members of '${slug}'`);
  }

  const trimmedLogin = targetLogin.trim();
  const targetUser = await db
    .select({ id: users.id, githubLogin: users.githubLogin })
    .from(users)
    .where(sql`lower(${users.githubLogin}) = lower(${trimmedLogin})`)
    .get();
  if (!targetUser) {
    throw new HttpError(404, "not_found", `Member '${targetLogin}' not found`);
  }

  // Atomic last-owner guard: allow deletion if target is not an owner,
  // or if strictly more than 1 owner exists in the org.
  const del = await db
    .delete(orgMembers)
    .where(
      and(
        eq(orgMembers.orgId, org.id),
        eq(orgMembers.userId, targetUser.id),
        sql`(${orgMembers.role} != 'owner' OR (SELECT COUNT(*) FROM ${orgMembers} WHERE ${orgMembers.orgId} = ${org.id} AND ${orgMembers.role} = 'owner') > 1)`,
      ),
    )
    .run();

  if ((del.meta.changes ?? 0) !== 1) {
    const existingRole = await getOrgMemberRole(db, org.id, targetUser.id);
    if (existingRole === "owner") {
      throw new HttpError(409, "last_owner", "Cannot remove the last remaining organization owner");
    }
    throw new HttpError(404, "not_found", `User '${targetLogin}' is not a member of '${slug}'`);
  }

  return jsonResponse({ org: org.slug, removed: targetUser.githubLogin }, 200, PRIVATE_NO_STORE);
}

export async function handleListInvitations(c: Context<AppEnv>, rawName: string): Promise<Response> {
  const auth = await authenticateForRead(c.req.raw, c.env, "owner");
  const { name } = validatePackageName(rawName);
  const db = createDb(c.env.DB);
  await requirePackageExists(db, name);
  if (!(await isPackageOwner(db, name, auth.userId))) {
    throw new HttpError(403, "forbidden", `User '${auth.githubLogin}' is not an owner of '${name}'`);
  }

  const rows = await db
    .select({
      id: ownerInvitations.id,
      invitee_github_login: ownerInvitations.inviteeGithubLogin,
      expires_at: ownerInvitations.expiresAt,
      accepted_at: ownerInvitations.acceptedAt,
      revoked_at: ownerInvitations.revokedAt,
      created_at: ownerInvitations.createdAt,
    })
    .from(ownerInvitations)
    .where(eq(ownerInvitations.packageName, name))
    .orderBy(desc(ownerInvitations.id))
    .all();

  return jsonResponse({ package_name: name, invitations: rows }, 200, PRIVATE_NO_STORE);
}

export async function handleCreateInvitation(c: Context<AppEnv>, rawName: string): Promise<Response> {
  const auth = await authenticateSessionOrBearer(c.req.raw, c.env, "owner");
  const { name } = validatePackageName(rawName);
  const ipHash = sha256TextHex(clientIp(c.req.raw)).slice(0, 16);
  const db = createDb(c.env.DB);
  await enforceRateLimit(db, `owner:inv:${auth.userId}`, 3600, 60);

  await requirePackageExists(db, name);
  if (!(await isPackageOwner(db, name, auth.userId))) {
    throw new HttpError(403, "forbidden", `User '${auth.githubLogin}' is not an owner of '${name}'`);
  }

  const body = await parseJsonBodyBounded<{ invitee_github_login?: unknown; github_login?: unknown }>(
    c.req.raw,
  );
  const rawInvitee =
    typeof body.invitee_github_login === "string"
      ? body.invitee_github_login
      : typeof body.github_login === "string"
        ? body.github_login
        : "";
  const inviteeLogin = rawInvitee.trim();
  if (inviteeLogin.length === 0 || inviteeLogin.length > 64) {
    throw new HttpError(400, "invalid_request", "Expected valid invitee_github_login string");
  }

  const rawToken = INVITATION_PREFIX + base64UrlNoPad(randomBytes(32));
  const tokenHash = sha256TextHex(rawToken);
  const nowMs = Date.now();
  const createdAt = new Date(nowMs).toISOString();
  const expiresAt = new Date(nowMs + INVITATION_TTL_MS).toISOString();

  const inserted = await db
    .insert(ownerInvitations)
    .values({
      packageName: name,
      inviteeGithubLogin: inviteeLogin,
      invitedBy: auth.userId,
      tokenHash,
      expiresAt,
      createdAt,
    })
    .returning({ id: ownerInvitations.id })
    .get();

  if (!inserted) {
    throw new HttpError(500, "db_error", "Failed to create owner invitation");
  }

  await auditLogInsert(db, {
    actorUserId: auth.userId,
    tokenId: auth.tokenId,
    action: "owner.invite",
    packageName: name,
    detail: { invitee_github_login: inviteeLogin, expires_at: expiresAt },
    ipHash,
  });

  return jsonResponse(
    {
      id: inserted.id,
      package_name: name,
      invitee_github_login: inviteeLogin,
      invitation_token: rawToken,
      expires_at: expiresAt,
      created_at: createdAt,
    },
    201,
    PRIVATE_NO_STORE,
  );
}

export async function handleAcceptInvitation(c: Context<AppEnv>, rawToken: string): Promise<Response> {
  const auth = await authenticateSessionOrBearer(c.req.raw, c.env, "owner");
  const ipHash = sha256TextHex(clientIp(c.req.raw)).slice(0, 16);
  const db = createDb(c.env.DB);
  await enforceRateLimit(db, `owner:inv-accept:${ipHash}`, 600, 20, c.env.RL_AUTH);
  if (!rawToken || rawToken.length < 16 || rawToken.length > 160) {
    throw new HttpError(400, "invalid_token", "Malformed invitation token");
  }
  const tokenHash = sha256TextHex(rawToken);

  const inv = await db
    .select({
      id: ownerInvitations.id,
      packageName: ownerInvitations.packageName,
      inviteeGithubLogin: ownerInvitations.inviteeGithubLogin,
      expiresAt: ownerInvitations.expiresAt,
      acceptedAt: ownerInvitations.acceptedAt,
      revokedAt: ownerInvitations.revokedAt,
    })
    .from(ownerInvitations)
    .where(eq(ownerInvitations.tokenHash, tokenHash))
    .get();

  if (!inv) {
    throw new HttpError(404, "not_found", "Invitation not found");
  }
  if (inv.revokedAt !== null) {
    throw new HttpError(400, "invitation_revoked", "Invitation has been revoked");
  }
  if (inv.acceptedAt !== null) {
    throw new HttpError(409, "invitation_already_accepted", "Invitation has already been accepted");
  }
  if (Date.parse(inv.expiresAt) <= Date.now()) {
    throw new HttpError(410, "invitation_expired", "Invitation has expired");
  }
  if (auth.githubLogin.toLowerCase() !== inv.inviteeGithubLogin.toLowerCase()) {
    throw new HttpError(403, "wrong_invitee", "Authenticated user does not match invitation recipient");
  }

  const nowIso = new Date().toISOString();
  const upd = await db
    .update(ownerInvitations)
    .set({ acceptedAt: nowIso })
    .where(
      and(
        eq(ownerInvitations.id, inv.id),
        isNull(ownerInvitations.acceptedAt),
        isNull(ownerInvitations.revokedAt),
      ),
    )
    .run();

  if ((upd.meta.changes ?? 0) !== 1) {
    throw new HttpError(409, "invitation_already_accepted", "Invitation was already consumed");
  }

  await db.batch([
    db
      .insert(owners)
      .values({
        packageName: inv.packageName,
        userId: auth.userId,
        role: "owner",
        addedBy: auth.userId,
        addedAt: nowIso,
      })
      .onConflictDoNothing({ target: [owners.packageName, owners.userId] }),
    auditLogInsert(db, {
      actorUserId: auth.userId,
      tokenId: auth.tokenId,
      action: "owner.invite_accept",
      packageName: inv.packageName,
      detail: { accepted_by: auth.githubLogin },
      ipHash,
    }),
  ]);

  await invalidatePackageEdgeCache(c.env, inv.packageName);

  return jsonResponse(
    {
      package_name: inv.packageName,
      accepted: true,
      github_login: auth.githubLogin,
    },
    200,
    PRIVATE_NO_STORE,
  );
}

export async function handleTransferOwnership(c: Context<AppEnv>, rawName: string): Promise<Response> {
  const auth = await authenticateSessionOrBearer(c.req.raw, c.env, "owner");
  const { name } = validatePackageName(rawName);
  const ipHash = sha256TextHex(clientIp(c.req.raw)).slice(0, 16);
  const db = createDb(c.env.DB);
  await enforceRateLimit(db, `owner:transfer:${auth.userId}`, 3600, 30);

  await requirePackageExists(db, name);
  if (!(await isPackageOwner(db, name, auth.userId))) {
    throw new HttpError(403, "forbidden", `User '${auth.githubLogin}' is not an owner of '${name}'`);
  }

  const body = await parseJsonBodyBounded<{
    to_github_login?: unknown;
    remove_self?: unknown;
  }>(c.req.raw);
  if (typeof body.to_github_login !== "string" || body.to_github_login.trim().length === 0) {
    throw new HttpError(400, "invalid_request", "Expected non-empty to_github_login string");
  }
  const targetLogin = body.to_github_login.trim();
  const removeSelf = body.remove_self === true;

  const targetUser = await db
    .select({ id: users.id, githubLogin: users.githubLogin })
    .from(users)
    .where(sql`lower(${users.githubLogin}) = lower(${targetLogin})`)
    .get();
  if (!targetUser) {
    throw new HttpError(404, "user_not_found", `GitHub user '${targetLogin}' not found`);
  }

  const nowIso = new Date().toISOString();
  await db
    .insert(owners)
    .values({
      packageName: name,
      userId: targetUser.id,
      role: "owner",
      addedBy: auth.userId,
      addedAt: nowIso,
    })
    .onConflictDoNothing({ target: [owners.packageName, owners.userId] });

  let removedSelf = false;
  if (removeSelf && targetUser.id !== auth.userId) {
    const del = await db
      .delete(owners)
      .where(
        and(
          eq(owners.packageName, name),
          eq(owners.userId, auth.userId),
          sql`(SELECT COUNT(*) FROM ${owners} WHERE ${owners.packageName} = ${name}) > 1`,
        ),
      )
      .run();
    removedSelf = (del.meta.changes ?? 0) === 1;
  }

  await auditLogInsert(db, {
    actorUserId: auth.userId,
    tokenId: auth.tokenId,
    action: "owner.transfer",
    packageName: name,
    detail: { to_login: targetUser.githubLogin, removed_self: removedSelf },
    ipHash,
  });

  await invalidatePackageEdgeCache(c.env, name);

  return jsonResponse(
    {
      package_name: name,
      transferred_to: targetUser.githubLogin,
      removed_self: removedSelf,
    },
    200,
    PRIVATE_NO_STORE,
  );
}

export async function handlePackageAudit(c: Context<AppEnv>, rawName: string): Promise<Response> {
  const auth = await authenticateForRead(c.req.raw, c.env, "owner");
  const { name } = validatePackageName(rawName);
  const db = createDb(c.env.DB);
  await requirePackageExists(db, name);
  if (!(await isPackageOwner(db, name, auth.userId))) {
    throw new HttpError(403, "forbidden", `User '${auth.githubLogin}' is not an owner of '${name}'`);
  }

  const rows = await db
    .select({
      id: auditLog.id,
      action: auditLog.action,
      version: auditLog.version,
      detailJson: auditLog.detailJson,
      createdAt: auditLog.createdAt,
      actorLogin: users.githubLogin,
    })
    .from(auditLog)
    .leftJoin(users, eq(users.id, auditLog.actorUserId))
    .where(eq(auditLog.packageName, name))
    .orderBy(desc(auditLog.id))
    .limit(100)
    .all();

  const events = rows.map((row) => ({
    id: row.id,
    action: row.action,
    actor_login: row.actorLogin ?? "system",
    summary: summarizeAuditEvent(row.action, row.version, row.detailJson),
    created_at: row.createdAt,
  }));

  return jsonResponse({ package_name: name, events }, 200, PRIVATE_NO_STORE);
}
