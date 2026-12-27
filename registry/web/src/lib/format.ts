export function formatBytes(bytes: number): string {
  if (!Number.isFinite(bytes) || bytes < 1024) {
    return `${Math.max(0, Math.round(bytes))} B`;
  }
  const units = ["KB", "MB", "GB"] as const;
  let value = bytes / 1024;
  let idx = 0;
  while (value >= 1024 && idx < units.length - 1) {
    value /= 1024;
    idx++;
  }
  const unit = units[idx] ?? "GB";
  return `${value.toFixed(value >= 10 ? 1 : 2)} ${unit}`;
}

export function formatDate(iso: string | null | undefined): string {
  if (!iso) {
    return "Never";
  }
  const parsed = Date.parse(iso);
  if (Number.isNaN(parsed)) {
    return iso;
  }
  return new Intl.DateTimeFormat("en-US", {
    year: "numeric",
    month: "short",
    day: "numeric",
  }).format(new Date(parsed));
}

export function compareSemverDesc(a: string, b: string): number {
  const parse = (ver: string) => {
    const clean = ver.trim().replace(/^v/, "");
    const parts = clean.split("-", 2);
    const core = parts[0] ?? "0.0.0";
    const pre = parts[1] ?? "";
    const nums = core.split(".").map((segment) => Number.parseInt(segment, 10) || 0);
    return {
      major: nums[0] ?? 0,
      minor: nums[1] ?? 0,
      patch: nums[2] ?? 0,
      pre,
    };
  };

  const pa = parse(a);
  const pb = parse(b);
  if (pa.major !== pb.major) return pb.major - pa.major;
  if (pa.minor !== pb.minor) return pb.minor - pa.minor;
  if (pa.patch !== pb.patch) return pb.patch - pa.patch;
  if (pa.pre === pb.pre) return 0;
  if (!pa.pre) return -1;
  if (!pb.pre) return 1;
  return pb.pre.localeCompare(pa.pre);
}

export function isSafeHttpUrl(url: string): boolean {
  if (!url) return false;
  try {
    const parsed = new URL(url);
    return parsed.protocol === "https:" || parsed.protocol === "http:";
  } catch {
    return false;
  }
}

export function isSafeHttpsUrl(url: string | null | undefined): url is string {
  if (!url) return false;
  try {
    const parsed = new URL(url);
    return parsed.protocol === "https:";
  } catch {
    return false;
  }
}

export function isPrerelease(version: string): boolean {
  const withoutBuild = version.split("+", 1)[0] ?? version;
  return withoutBuild.includes("-");
}

export function isZeroMajor(version: string): boolean {
  const clean = version.trim().replace(/^v/, "");
  return clean.startsWith("0.");
}
