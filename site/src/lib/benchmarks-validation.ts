export interface PublicDemoEntry {
  id: string;
  title: string;
  origin: string;
  reload_disclosure?: string;
  path: string;
  license: string;
  commands: Record<string, string>;
  expected: Record<string, unknown>;
}

export interface ToolDisclosure {
  tool: string;
  status: string;
  notes: string;
}

export interface BenchmarkGroupSummary {
  tool: string;
  case: string;
  edit: string;
  measurement: string;
  profile: string;
  cache: string;
  safety: string;
  baseline_median_ms: number;
  baseline_p95_ms: number;
  candidate_median_ms: number;
  candidate_p95_ms: number;
  wall_ratio_median: number;
  wall_ratio_ci95: [number, number] | null;
  wall_time_reduction_pct: number;
  complete_pairs: number;
  baseline_revision: string;
  candidate_revision: string;
}

export interface PublicBenchmarkRun {
  id: string;
  title: string;
  kind: string;
  status: string;
  created_utc: string;
  repo_commit: string;
  host_os: string;
  host_machine: string;
  logical_cpus: number;
  total_samples: number;
  notes: string;
  groups: BenchmarkGroupSummary[];
}

export interface PublicBenchmarksPayload {
  schema: string;
  updated_utc: string;
  toolchain_version: string;
  latest_run_id: string;
  runs: PublicBenchmarkRun[];
  tool_disclosures: ToolDisclosure[];
  demos: PublicDemoEntry[];
}

const PRIVATE_PATH_RE =
  /([A-Za-z]:\\Users\\[^\\/\s"']+|[A-Za-z]:\/Users\/[^/\s"']+|\/home\/[^/\s"']+|\/Users\/[^/\s"']+)/;

const UNSAFE_HTML_RE = /<\s*script\b|javascript:|on\w+\s*=/i;

export function scanBenchmarksForLeaks(value: unknown, path = "$"): string[] {
  const leaks: string[] = [];
  if (typeof value === "string") {
    if (PRIVATE_PATH_RE.test(value)) {
      leaks.push(`${path}: private absolute user path detected`);
    }
    if (UNSAFE_HTML_RE.test(value)) {
      leaks.push(`${path}: unsafe HTML/script token detected`);
    }
  } else if (Array.isArray(value)) {
    for (let i = 0; i < value.length; i += 1) {
      leaks.push(...scanBenchmarksForLeaks(value[i], `${path}[${i}]`));
    }
  } else if (value && typeof value === "object") {
    for (const [k, v] of Object.entries(value as Record<string, unknown>)) {
      leaks.push(...scanBenchmarksForLeaks(k, `${path}.${k}`));
      leaks.push(...scanBenchmarksForLeaks(v, `${path}.${k}`));
    }
  }
  return leaks;
}

export function medianOfNumbers(values: number[]): number {
  if (values.length === 0) return Number.NaN;
  const sorted = [...values].sort((a, b) => a - b);
  const mid = Math.floor(sorted.length / 2);
  return sorted.length % 2 === 1 ? sorted[mid] : (sorted[mid - 1] + sorted[mid]) / 2;
}

export function validateBenchmarkPayload(payload: unknown): string[] {
  const errors: string[] = [];
  if (!payload || typeof payload !== "object") {
    return ["payload must be a non-null object"];
  }
  const p = payload as Partial<PublicBenchmarksPayload>;
  if (p.schema !== "agni-public-benchmarks-index/1") {
    errors.push(`unsupported schema: ${String(p.schema)}`);
  }
  if (!p.toolchain_version || typeof p.toolchain_version !== "string") {
    errors.push("missing toolchain_version");
  }
  if (!Array.isArray(p.runs) || p.runs.length === 0) {
    errors.push("runs must be a non-empty array");
  } else {
    const seenIds = new Set<string>();
    for (const r of p.runs) {
      if (!r || typeof r.id !== "string" || !/^[a-z0-9-]+$/.test(r.id)) {
        errors.push(`invalid run id: ${String(r?.id)}`);
        continue;
      }
      if (seenIds.has(r.id)) {
        errors.push(`duplicate run id: ${r.id}`);
      }
      seenIds.add(r.id);
      if (!Array.isArray(r.groups) || r.groups.length === 0) {
        errors.push(`run ${r.id} has no measured groups`);
      } else {
        for (const g of r.groups) {
          if (!Number.isFinite(g.baseline_median_ms) || g.baseline_median_ms <= 0) {
            errors.push(`run ${r.id}: invalid baseline_median_ms`);
          }
          if (!Number.isFinite(g.candidate_median_ms) || g.candidate_median_ms <= 0) {
            errors.push(`run ${r.id}: invalid candidate_median_ms`);
          }
          if (!Number.isFinite(g.wall_ratio_median) || g.wall_ratio_median <= 0) {
            errors.push(`run ${r.id}: invalid wall_ratio_median`);
          }
          if (!["dev", "release", "O0", "O1", "O2"].includes(g.profile)) {
            errors.push(`run ${r.id}: unsupported profile ${String(g.profile)}`);
          }
        }
      }
    }
    if (p.latest_run_id && !seenIds.has(p.latest_run_id)) {
      errors.push(`latest_run_id ${p.latest_run_id} not found in runs`);
    }
  }
  if (!Array.isArray(p.demos) || p.demos.length === 0) {
    errors.push("demos must be a non-empty array");
  }
  errors.push(...scanBenchmarksForLeaks(payload));
  return errors;
}

export function isDatasetStale(updatedUtc: string, nowUtc: Date = new Date()): boolean {
  const ts = Date.parse(updatedUtc);
  if (!Number.isFinite(ts)) return true;
  const ageDays = (nowUtc.getTime() - ts) / (1000 * 60 * 60 * 24);
  return ageDays > 90;
}
