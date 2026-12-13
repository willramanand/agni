import { parse as parseToml } from "smol-toml";
import { parseSemVer, validSemVerReq } from "./semver.js";
import { HttpError } from "./types.js";

const RESERVED_PACKAGE_NAMES = new Set([
  "std",
  "core",
  "c",
  "main",
  "test",
  "clynx",
  "crux",
]);

const WINDOWS_RESERVED_DEVICES = new Set([
  "con",
  "prn",
  "aux",
  "nul",
  "com1",
  "com2",
  "com3",
  "com4",
  "com5",
  "com6",
  "com7",
  "com8",
  "com9",
  "lpt1",
  "lpt2",
  "lpt3",
  "lpt4",
  "lpt5",
  "lpt6",
  "lpt7",
  "lpt8",
  "lpt9",
]);

export function canonicalPackageName(name: string): string {
  return name.replace(/-/g, "_");
}

export function validatePackageName(name: string): { name: string; canonicalName: string } {
  if (name.length < 1 || name.length > 64) {
    throw new HttpError(400, "invalid_package_name", "Package name must be 1..64 ASCII characters");
  }
  if (!/^[a-z][a-z0-9_-]*$/.test(name)) {
    throw new HttpError(
      400,
      "invalid_package_name",
      "Package name must start with a lowercase letter and use only [a-z0-9_-]",
    );
  }
  if (name.endsWith("-") || name.endsWith("_") || name.includes("--") || name.includes("__")) {
    throw new HttpError(
      400,
      "invalid_package_name",
      "Package name cannot end with '-'/'_' or contain '--'/'__'",
    );
  }
  const canonicalName = canonicalPackageName(name);
  if (RESERVED_PACKAGE_NAMES.has(name) || RESERVED_PACKAGE_NAMES.has(canonicalName)) {
    throw new HttpError(400, "invalid_package_name", `Package name '${name}' is reserved`);
  }
  return { name, canonicalName };
}

export function validateVersionString(version: string): string {
  if (!parseSemVer(version)) {
    throw new HttpError(
      400,
      "invalid_version",
      "Version must be canonical SemVer 2.0.0 without '+build' metadata",
    );
  }
  return version;
}

export function normalizeAndValidateArchivePath(rawPath: string, isDir: boolean): string {
  if (rawPath.length === 0 || rawPath.length > 512) {
    throw new HttpError(400, "invalid_archive", "Archive entry path length must be 1..512 bytes");
  }
  for (let i = 0; i < rawPath.length; i++) {
    const c = rawPath.charCodeAt(i);
    if (c <= 0x1f || c === 0x7f || c === 0x5c /* \ */ || c === 0x3a /* : */) {
      throw new HttpError(400, "invalid_archive", "Archive entry contains illegal path character");
    }
  }
  if (rawPath.startsWith("/")) {
    throw new HttpError(400, "invalid_archive", "Absolute archive paths are forbidden");
  }
  let p = rawPath;
  if (p.startsWith("./")) {
    p = p.slice(2);
  }
  if (isDir && p.endsWith("/")) {
    p = p.slice(0, -1);
  }
  if (p.length === 0 || p.endsWith("/")) {
    throw new HttpError(400, "invalid_archive", "Archive contains empty or trailing-slash file path");
  }

  const segments = p.split("/");
  for (let si = 0; si < segments.length; si++) {
    const seg = segments[si]!;
    if (seg.length === 0 || seg === "." || seg === "..") {
      throw new HttpError(400, "invalid_archive", "Archive path traversal segment is forbidden");
    }
    if (seg.endsWith(".") || seg.endsWith(" ")) {
      throw new HttpError(
        400,
        "invalid_archive",
        "Archive path segments cannot end with '.' or space (Windows incompatibility)",
      );
    }
    const dotAt = seg.indexOf(".");
    const stem = (dotAt === -1 ? seg : seg.slice(0, dotAt)).toLowerCase();
    if (WINDOWS_RESERVED_DEVICES.has(stem)) {
      throw new HttpError(
        400,
        "invalid_archive",
        `Archive contains Windows reserved device filename '${seg}'`,
      );
    }
    const lowerSeg = seg.toLowerCase();
    if (lowerSeg === ".git" || lowerSeg === ".clynx" || lowerSeg === ".crux") {
      throw new HttpError(400, "invalid_archive", `Forbidden VCS/build directory '${seg}' in archive`);
    }
    if (si === segments.length - 1 && (lowerSeg === ".env" || lowerSeg.startsWith(".env."))) {
      throw new HttpError(400, "invalid_archive", "Forbidden .env file in published archive");
    }
  }
  return p;
}

export interface ValidatedDep {
  name: string;
  package?: string;
  req: string;
  registry?: string;
  features: string[];
  default_features: boolean;
}

export interface ValidatedManifest {
  description: string;
  repository: string;
  license: string;
  homepage: string;
  deps: ValidatedDep[];
  features: Record<string, string[]>;
  manifestJson: string;
}

function asOptionalStr(obj: Record<string, unknown>, key: string, maxLen: number): string {
  const v = obj[key];
  if (v === undefined) {
    return "";
  }
  if (typeof v !== "string" || v.length > maxLen) {
    throw new HttpError(400, "invalid_manifest", `[package].${key} must be a string <= ${maxLen} bytes`);
  }
  return v;
}

export function validateManifest(
  tomlText: string,
  expectedName: string,
  expectedVersion: string,
): ValidatedManifest {
  if (tomlText.length > 256 * 1024) {
    throw new HttpError(400, "invalid_manifest", "clynx.toml exceeds 256 KiB cap");
  }
  let doc: Record<string, unknown>;
  try {
    doc = parseToml(tomlText) as Record<string, unknown>;
  } catch {
    throw new HttpError(400, "invalid_manifest", "clynx.toml is not valid TOML");
  }
  const pkg = doc["package"];
  if (!pkg || typeof pkg !== "object" || Array.isArray(pkg)) {
    throw new HttpError(400, "invalid_manifest", "clynx.toml missing [package] table");
  }
  const pkgObj = pkg as Record<string, unknown>;
  if (pkgObj["name"] !== expectedName) {
    throw new HttpError(400, "invalid_manifest", "[package].name does not match publish URL");
  }
  if (pkgObj["version"] !== expectedVersion) {
    throw new HttpError(400, "invalid_manifest", "[package].version does not match publish URL");
  }
  const entry = pkgObj["entry"];
  if (entry !== undefined && (typeof entry !== "string" || entry.length === 0)) {
    throw new HttpError(400, "invalid_manifest", "[package].entry must be a non-empty path");
  }

  const description = asOptionalStr(pkgObj, "description", 1024);
  const repository = asOptionalStr(pkgObj, "repository", 512);
  const license = asOptionalStr(pkgObj, "license", 128);
  const homepage = asOptionalStr(pkgObj, "homepage", 512);

  const deps: ValidatedDep[] = [];
  const rawDeps = doc["dependencies"];
  if (rawDeps !== undefined) {
    if (typeof rawDeps !== "object" || rawDeps === null || Array.isArray(rawDeps)) {
      throw new HttpError(400, "invalid_manifest", "[dependencies] must be a TOML table");
    }
    for (const [depAlias, depVal] of Object.entries(rawDeps as Record<string, unknown>)) {
      validatePackageName(depAlias);
      if (typeof depVal === "string") {
        if (!validSemVerReq(depVal)) {
          throw new HttpError(
            400,
            "invalid_manifest",
            `Invalid SemVer requirement '${depVal}' for dependency '${depAlias}'`,
          );
        }
        deps.push({ name: depAlias, req: depVal, features: [], default_features: true });
        continue;
      }
      if (typeof depVal !== "object" || depVal === null || Array.isArray(depVal)) {
        throw new HttpError(400, "invalid_manifest", `Invalid dependency '${depAlias}'`);
      }
      const d = depVal as Record<string, unknown>;
      for (const forbidden of ["path", "git", "rev", "tag", "branch", "subdir"]) {
        if (d[forbidden] !== undefined) {
          throw new HttpError(
            400,
            "invalid_manifest",
            `Published package dependency '${depAlias}' cannot use local '${forbidden}' source`,
          );
        }
      }
      const ver = d["version"];
      if (typeof ver !== "string" || !validSemVerReq(ver)) {
        throw new HttpError(
          400,
          "invalid_manifest",
          `Dependency '${depAlias}' requires a valid 'version' SemVer requirement`,
        );
      }
      const targetPkg = d["package"] !== undefined ? d["package"] : depAlias;
      if (typeof targetPkg !== "string") {
        throw new HttpError(400, "invalid_manifest", `Dependency '${depAlias}'.package must be string`);
      }
      validatePackageName(targetPkg);
      let reg: string | undefined;
      if (d["registry"] !== undefined) {
        if (typeof d["registry"] !== "string" || d["registry"].length === 0 || d["registry"].length > 256) {
          throw new HttpError(400, "invalid_manifest", `Invalid registry field on '${depAlias}'`);
        }
        reg = d["registry"];
      }
      const depFeatures: string[] = [];
      if (d["features"] !== undefined) {
        if (!Array.isArray(d["features"]) || !d["features"].every((x) => typeof x === "string")) {
          throw new HttpError(400, "invalid_manifest", `Dependency '${depAlias}'.features must be string[]`);
        }
        depFeatures.push(...(d["features"] as string[]));
      }
      const defaultFeatures = d["default_features"] !== undefined ? d["default_features"] : true;
      if (typeof defaultFeatures !== "boolean") {
        throw new HttpError(400, "invalid_manifest", `Dependency '${depAlias}'.default_features must be bool`);
      }
      deps.push({
        name: depAlias,
        ...(targetPkg !== depAlias ? { package: targetPkg } : {}),
        req: ver,
        ...(reg !== undefined ? { registry: reg } : {}),
        features: depFeatures,
        default_features: defaultFeatures,
      });
    }
  }

  const features: Record<string, string[]> = {};
  const rawFeatures = doc["features"];
  if (rawFeatures !== undefined) {
    if (typeof rawFeatures !== "object" || rawFeatures === null || Array.isArray(rawFeatures)) {
      throw new HttpError(400, "invalid_manifest", "[features] must be a TOML table");
    }
    for (const [fk, fv] of Object.entries(rawFeatures as Record<string, unknown>)) {
      if (!Array.isArray(fv) || !fv.every((x) => typeof x === "string")) {
        throw new HttpError(400, "invalid_manifest", `Feature '${fk}' must be string[]`);
      }
      features[fk] = [...(fv as string[])];
    }
  }

  return {
    description,
    repository,
    license,
    homepage,
    deps,
    features,
    manifestJson: JSON.stringify(doc),
  };
}
