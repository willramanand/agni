export interface SemVer {
  major: number;
  minor: number;
  patch: number;
  pre: string[];
}

function isDigitsOnly(s: string): boolean {
  if (s.length === 0) {
    return false;
  }
  for (let i = 0; i < s.length; i++) {
    const c = s.charCodeAt(i);
    if (c < 0x30 || c > 0x39) {
      return false;
    }
  }
  return true;
}

function parseNonNegInt(s: string): number | null {
  if (!isDigitsOnly(s)) {
    return null;
  }
  if (s.length > 1 && s.charCodeAt(0) === 0x30) {
    return null;
  }
  const n = Number(s);
  if (!Number.isSafeInteger(n) || n < 0) {
    return null;
  }
  return n;
}

function validPreId(id: string): boolean {
  if (id.length === 0) {
    return false;
  }
  for (let i = 0; i < id.length; i++) {
    const c = id.charCodeAt(i);
    const ok =
      (c >= 0x30 && c <= 0x39) ||
      (c >= 0x41 && c <= 0x5a) ||
      (c >= 0x61 && c <= 0x7a) ||
      c === 0x2d;
    if (!ok) {
      return false;
    }
  }
  if (isDigitsOnly(id) && id.length > 1 && id.charCodeAt(0) === 0x30) {
    return false;
  }
  return true;
}

/**
 * Strict SemVer 2.0.0 parser matching `src/git_source.cpp` (build metadata `+...` disallowed
 * on published registry versions so identity stays unambiguous).
 */
export function parseSemVer(text: string): SemVer | null {
  if (text.length === 0 || text.length > 128 || text.includes("+")) {
    return null;
  }
  const dashAt = text.indexOf("-");
  const core = dashAt === -1 ? text : text.slice(0, dashAt);
  const preText = dashAt === -1 ? "" : text.slice(dashAt + 1);
  if (dashAt !== -1 && preText.length === 0) {
    return null;
  }
  const parts = core.split(".");
  if (parts.length !== 3) {
    return null;
  }
  const major = parseNonNegInt(parts[0]!);
  const minor = parseNonNegInt(parts[1]!);
  const patch = parseNonNegInt(parts[2]!);
  if (major === null || minor === null || patch === null) {
    return null;
  }
  const pre: string[] = [];
  if (preText.length > 0) {
    for (const id of preText.split(".")) {
      if (!validPreId(id)) {
        return null;
      }
      pre.push(id);
    }
  }
  return { major, minor, patch, pre };
}

/**
 * SemVer 2.0.0 ordering matching `SemVer::operator<` in `src/git_source.hpp`
 * (`1.0.0-alpha.1 < 1.0.0`, numeric identifiers < alphanumeric identifiers).
 */
export function compareSemVer(a: SemVer, b: SemVer): number {
  if (a.major !== b.major) return a.major < b.major ? -1 : 1;
  if (a.minor !== b.minor) return a.minor < b.minor ? -1 : 1;
  if (a.patch !== b.patch) return a.patch < b.patch ? -1 : 1;
  if (a.pre.length === 0 && b.pre.length === 0) return 0;
  if (a.pre.length === 0) return 1;
  if (b.pre.length === 0) return -1;
  const count = Math.min(a.pre.length, b.pre.length);
  for (let i = 0; i < count; i++) {
    const ai = a.pre[i]!;
    const bi = b.pre[i]!;
    if (ai === bi) continue;
    const aNum = isDigitsOnly(ai);
    const bNum = isDigitsOnly(bi);
    if (aNum && bNum) {
      const an = Number(ai);
      const bn = Number(bi);
      if (an !== bn) return an < bn ? -1 : 1;
      continue;
    }
    if (aNum !== bNum) {
      return aNum ? -1 : 1;
    }
    return ai < bi ? -1 : 1;
  }
  if (a.pre.length === b.pre.length) return 0;
  return a.pre.length < b.pre.length ? -1 : 1;
}

function validPartialVersion(text: string): boolean {
  if (text === "*") {
    return true;
  }
  const dashAt = text.indexOf("-");
  const core = dashAt === -1 ? text : text.slice(0, dashAt);
  const preText = dashAt === -1 ? "" : text.slice(dashAt + 1);
  if (dashAt !== -1 && preText.length === 0) {
    return false;
  }
  const parts = core.split(".");
  if (parts.length < 1 || parts.length > 3) {
    return false;
  }
  for (const part of parts) {
    if (part !== "*" && parseNonNegInt(part) === null) {
      return false;
    }
  }
  if (preText.length > 0) {
    if (parts.length !== 3) {
      return false;
    }
    for (const id of preText.split(".")) {
      if (!validPreId(id)) {
        return false;
      }
    }
  }
  return true;
}

/** Validates SemVer 2.0.0 requirement strings (`^1.2`, `~1.2.3`, `>=1.0, <2.0`, `*`). */
export function validSemVerReq(req: string): boolean {
  if (req.length === 0 || req.length > 256 || req.startsWith("-") || req.includes("..")) {
    return false;
  }
  for (let i = 0; i < req.length; i++) {
    const c = req.charCodeAt(i);
    if (c < 0x20 || c > 0x7e) {
      return false;
    }
  }
  const clauses = req.split(",");
  if (clauses.length < 1 || clauses.length > 16) {
    return false;
  }
  for (const rawClause of clauses) {
    let c = rawClause.trim();
    if (c.length === 0) {
      return false;
    }
    for (const op of [">=", "<=", "^", "~", "=", ">", "<"]) {
      if (c.startsWith(op)) {
        c = c.slice(op.length).trim();
        break;
      }
    }
    if (!validPartialVersion(c)) {
      return false;
    }
  }
  return true;
}
