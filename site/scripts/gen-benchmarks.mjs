import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

import {
  medianOfNumbers,
  scanBenchmarksForLeaks,
  validateBenchmarkPayload,
} from "../src/lib/benchmarks-validation.ts";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const siteRoot = path.resolve(__dirname, "..");
const repoRoot = path.resolve(siteRoot, "..");
const publicBenchRoot = path.join(repoRoot, "benchmarks", "public");
const outPath = path.join(siteRoot, "src", "generated", "benchmarks-data.ts");

function readJson(filePath) {
  return JSON.parse(fs.readFileSync(filePath, "utf8"));
}

function readSamplesNdjson(filePath) {
  const raw = fs.readFileSync(filePath, "utf8");
  return raw
    .split(/\r?\n/)
    .map((l) => l.trim())
    .filter(Boolean)
    .map((l) => JSON.parse(l));
}

function recomputeAndValidateRun(runMeta, dataRoot) {
  const runDir = path.join(dataRoot, runMeta.dir);
  const manifest = readJson(path.join(runDir, "manifest.json"));
  const summary = readJson(path.join(runDir, "summary.json"));
  const samples = readSamplesNdjson(path.join(runDir, "samples.ndjson"));

  const leaks = scanBenchmarksForLeaks({ manifest, summary, samples });
  if (leaks.length > 0) {
    throw new Error(`Redaction violation in ${runMeta.id}: ${leaks.slice(0, 3).join("; ")}`);
  }
  if (summary.schema !== "agni-comparison-summary/1") {
    throw new Error(`Unexpected summary schema in ${runMeta.id}: ${summary.schema}`);
  }
  if (samples.length !== summary.total_samples) {
    throw new Error(
      `Sample count mismatch in ${runMeta.id}: samples.ndjson=${samples.length}, summary=${summary.total_samples}`,
    );
  }

  const groups = [];
  for (const g of summary.groups ?? []) {
    const matching = samples.filter(
      (s) =>
        s.status === "measured" &&
        s.tool === g.tool &&
        s.case === g.case &&
        s.edit === g.edit &&
        s.measurement === g.measurement &&
        s.profile === g.profile &&
        s.cache === g.cache &&
        s.safety === g.safety,
    );
    const byPair = new Map();
    for (const s of matching) {
      const k = `${s.session}:${s.pair}`;
      const slot = byPair.get(k) ?? {};
      slot[s.arm] = s;
      byPair.set(k, slot);
    }
    const ratios = [];
    for (const slot of byPair.values()) {
      if (slot.baseline && slot.candidate && slot.baseline.wall_ns > 0) {
        ratios.push(slot.candidate.wall_ns / slot.baseline.wall_ns);
      }
    }
    const recomputedMedianRatio = medianOfNumbers(ratios);
    const reportedMedianRatio = g.paired?.wall_ratio_median;
    if (
      !Number.isFinite(recomputedMedianRatio) ||
      !Number.isFinite(reportedMedianRatio) ||
      Math.abs(recomputedMedianRatio - reportedMedianRatio) > 1e-9
    ) {
      throw new Error(
        `Summary mismatch in ${runMeta.id} (${g.case}): recomputed=${recomputedMedianRatio}, reported=${reportedMedianRatio}`,
      );
    }
    groups.push({
      tool: g.tool,
      case: g.case,
      edit: g.edit,
      measurement: g.measurement,
      profile: g.profile,
      cache: g.cache,
      safety: g.safety,
      baseline_median_ms: g.arms.baseline.wall_median_ms,
      baseline_p95_ms: g.arms.baseline.wall_p95_ms,
      candidate_median_ms: g.arms.candidate.wall_median_ms,
      candidate_p95_ms: g.arms.candidate.wall_p95_ms,
      wall_ratio_median: recomputedMedianRatio,
      wall_ratio_ci95: g.paired.wall_ratio_ci95 ?? null,
      wall_time_reduction_pct: g.paired.wall_time_reduction_pct,
      complete_pairs: g.paired.complete_pairs,
      baseline_revision: (g.arms.baseline.revisions ?? ["unknown"])[0],
      candidate_revision: (g.arms.candidate.revisions ?? ["unknown"])[0],
    });
  }

  return {
    id: runMeta.id,
    title: runMeta.title,
    kind: runMeta.kind,
    status: runMeta.status,
    created_utc: manifest.created_utc ?? "unknown",
    repo_commit: manifest.repo_commit ?? "unknown",
    host_os: manifest.host?.os ?? "unknown",
    host_machine: manifest.host?.machine ?? "unknown",
    logical_cpus: Number(manifest.host?.logical_cpus ?? 0),
    total_samples: summary.total_samples,
    notes: runMeta.notes ?? "",
    groups,
  };
}

function main() {
  const dataRoot = path.join(publicBenchRoot, "data");
  const index = readJson(path.join(dataRoot, "latest.json"));
  const demosManifest = readJson(path.join(publicBenchRoot, "manifest.json"));
  if (demosManifest.schema !== "agni-public-demos/1") {
    throw new Error(`Invalid demos manifest schema: ${demosManifest.schema}`);
  }

  const runs = (index.runs ?? []).map((r) => recomputeAndValidateRun(r, dataRoot));
  const payload = {
    schema: index.schema,
    updated_utc: index.updated_utc,
    toolchain_version: index.toolchain_version,
    latest_run_id: index.latest_run_id,
    runs,
    tool_disclosures: index.tool_disclosures ?? [],
    demos: demosManifest.demos ?? [],
  };

  const errors = validateBenchmarkPayload(payload);
  if (errors.length > 0) {
    throw new Error(`Public benchmarks validation failed:\n- ${errors.join("\n- ")}`);
  }

  fs.mkdirSync(path.dirname(outPath), { recursive: true });
  const content =
    `// AUTO-GENERATED by site/scripts/gen-benchmarks.mjs — do not edit manually.\n` +
    `import type { PublicBenchmarksPayload } from "../lib/benchmarks-validation.ts";\n\n` +
    `export const PUBLIC_BENCHMARKS: PublicBenchmarksPayload = ${JSON.stringify(payload, null, 2)};\n`;
  fs.writeFileSync(outPath, content, "utf8");
  console.log(`Generated ${path.relative(siteRoot, outPath)} (${runs.length} runs, ${payload.demos.length} demos).`);
}

main();
