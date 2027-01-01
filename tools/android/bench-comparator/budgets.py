"""Canonical definitions for all 22 Agni Android performance & reliability budgets (B01-B22)."""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import Any


@dataclass(frozen=True)
class CountConstraint:
    """Structural count/boolean constraint that must hold deterministically."""

    metric: str
    op: str  # "eq", "le", "ge", "lt"
    limit: float
    description: str


@dataclass(frozen=True)
class ThresholdConstraint:
    """Absolute candidate threshold constraint (evaluated via bootstrap 95% CI when sampled)."""

    metric: str
    stat: str  # "p50", "p95", "mean", "value"
    op: str  # "le", "lt", "ge"
    limit: float
    unit: str
    description: str


@dataclass(frozen=True)
class BudgetSpec:
    """Full specification for one Android qualification budget (B01-B22)."""

    id: str
    scope: str
    name: str
    gate: str  # "hard", "target", "mixed", "hard-after-baseline"
    eval_mode: str  # "paired_ratio", "paired_delta", "absolute", "geomean", "count_only", "mixed"
    unit: str
    requires_baseline: bool = True
    # Relative / additive bounds for paired comparisons
    median_ratio_upper: float | None = None
    median_abs_allowance: float = 0.0
    p95_ratio_upper: float | None = None
    p95_abs_allowance: float = 0.0
    # Additive delta bounds (candidate - baseline <= limit)
    median_delta_upper: float | None = None
    p95_delta_upper: float | None = None
    # Improvement detection lower bound
    lower_bound: float | None = 0.95
    # Geometric mean bounds (B08)
    geomean_upper: float | None = None
    individual_flag_ratio: float | None = None
    neon_geomean_upper: float | None = None
    # Absolute threshold checks (evaluated on candidate metrics / sub-metrics)
    thresholds: tuple[ThresholdConstraint, ...] = field(default_factory=tuple)
    # Structural count / zero-regression gates
    count_gates: tuple[CountConstraint, ...] = field(default_factory=tuple)
    min_pairs: int = 5
    summary: str = ""

    def to_dict(self) -> dict[str, Any]:
        return {
            "id": self.id,
            "scope": self.scope,
            "name": self.name,
            "gate": self.gate,
            "eval_mode": self.eval_mode,
            "unit": self.unit,
            "requires_baseline": self.requires_baseline,
            "median_ratio_upper": self.median_ratio_upper,
            "median_abs_allowance": self.median_abs_allowance,
            "p95_ratio_upper": self.p95_ratio_upper,
            "p95_abs_allowance": self.p95_abs_allowance,
            "median_delta_upper": self.median_delta_upper,
            "p95_delta_upper": self.p95_delta_upper,
            "lower_bound": self.lower_bound,
            "geomean_upper": self.geomean_upper,
            "individual_flag_ratio": self.individual_flag_ratio,
            "neon_geomean_upper": self.neon_geomean_upper,
            "thresholds": [
                {
                    "metric": t.metric,
                    "stat": t.stat,
                    "op": t.op,
                    "limit": t.limit,
                    "unit": t.unit,
                    "description": t.description,
                }
                for t in self.thresholds
            ],
            "count_gates": [
                {
                    "metric": c.metric,
                    "op": c.op,
                    "limit": c.limit,
                    "description": c.description,
                }
                for c in self.count_gates
            ],
            "min_pairs": self.min_pairs,
            "summary": self.summary,
        }


BUDGETS: dict[str, BudgetSpec] = {
    "B01": BudgetSpec(
        id="B01",
        scope="Existing desktop compiler",
        name="desktop-compiler-regression",
        gate="hard",
        eval_mode="paired_ratio",
        unit="ms",
        requires_baseline=True,
        median_ratio_upper=1.02,
        median_abs_allowance=2.0,
        p95_ratio_upper=1.05,
        p95_abs_allowance=5.0,
        summary="10k/100k check, clean dev/O2, leaf edit: median <= 2% or 2 ms, p95 <= 5% or 5 ms.",
    ),
    "B02": BudgetSpec(
        id="B02",
        scope="Desktop no-op",
        name="desktop-warm-noop",
        gate="hard",
        eval_mode="paired_delta",
        unit="ms",
        requires_baseline=True,
        median_delta_upper=1.0,
        p95_delta_upper=3.0,
        count_gates=(
            CountConstraint("extra_processes", "eq", 0, "No extra processes on eligible no-op hit"),
            CountConstraint("extra_cgus", "eq", 0, "No extra CGUs on eligible no-op hit"),
            CountConstraint("extra_sdk_scans", "eq", 0, "No extra SDK scans on eligible no-op hit"),
            CountConstraint("llvm_loaded", "eq", 0, "No LLVM load on previously eligible hit"),
        ),
        summary="Median increase <= 1 ms, p95 <= 3 ms; zero extra processes/CGUs/SDK scans/LLVM loads.",
    ),
    "B03": BudgetSpec(
        id="B03",
        scope="Android object generation",
        name="android-object-generation",
        gate="target",
        eval_mode="paired_ratio",
        unit="ms",
        requires_baseline=True,
        median_ratio_upper=1.05,
        median_abs_allowance=3.0,
        summary="Median overhead <= 5% or 3 ms vs same-host LLVM reference with matched target-aware fixtures.",
    ),
    "B04": BudgetSpec(
        id="B04",
        scope="Provider resolution",
        name="provider-resolution-warm",
        gate="mixed",
        eval_mode="absolute",
        unit="ms",
        requires_baseline=False,
        thresholds=(
            ThresholdConstraint("primary", "p95", "le", 5.0, "ms", "Verified warm provider p95 <= 5 ms"),
        ),
        count_gates=(
            CountConstraint("full_ndk_scans", "eq", 0, "No full NDK scan on eligible no-op"),
            CountConstraint("external_discovery_processes", "eq", 0, "No external discovery process on eligible no-op"),
        ),
        summary="Warm provider p95 <= 5 ms; zero full NDK scans or external discovery processes on eligible no-op.",
    ),
    "B05": BudgetSpec(
        id="B05",
        scope="Native Android no-op",
        name="android-native-noop",
        gate="mixed",
        eval_mode="paired_delta",
        unit="ms",
        requires_baseline=True,
        p95_delta_upper=10.0,
        count_gates=(
            CountConstraint("cgu_count", "eq", 0, "Zero CGU compilations on Android no-op"),
            CountConstraint("c_compile_count", "eq", 0, "Zero C compilations on Android no-op"),
            CountConstraint("archive_count", "eq", 0, "Zero archive steps on Android no-op"),
            CountConstraint("link_count", "eq", 0, "Zero link steps on Android no-op"),
            CountConstraint("vendor_stage_count", "eq", 0, "Zero vendor staging on Android no-op"),
            CountConstraint("uix_regen_count", "eq", 0, "Zero UIX regeneration on Android no-op"),
        ),
        summary="Zero build/stage/UIX work on no-op; native no-op p95 <= same-host desktop control + 10 ms.",
    ),
    "B06": BudgetSpec(
        id="B06",
        scope="Incremental project",
        name="incremental-gradle-project",
        gate="mixed",
        eval_mode="absolute",
        unit="ms",
        requires_baseline=False,
        thresholds=(
            ThresholdConstraint("primary", "p50", "le", 3000.0, "ms", "Warm Gradle debug APK median <= 3 s"),
        ),
        count_gates=(
            CountConstraint("other_abi_work_count", "eq", 0, "No work on unselected ABIs for single-ABI debug edit"),
        ),
        summary="Single-ABI debug leaf edit touches no other ABIs; warm Gradle debug APK median <= 3 s.",
    ),
    "B07": BudgetSpec(
        id="B07",
        scope="Cross link cost",
        name="cross-link-orchestration",
        gate="target",
        eval_mode="paired_ratio",
        unit="ms",
        requires_baseline=True,
        median_ratio_upper=1.10,
        median_abs_allowance=20.0,
        summary="Identical objects: median orchestration overhead <= max(20 ms, 10% of reference NDK link).",
    ),
    "B08": BudgetSpec(
        id="B08",
        scope="Native CPU runtime",
        name="native-cpu-runtime-geomean",
        gate="target",
        eval_mode="geomean",
        unit="ms",
        requires_baseline=True,
        geomean_upper=1.15,
        individual_flag_ratio=1.30,
        neon_geomean_upper=1.10,
        min_pairs=1,
        summary="O2 Agni/NDK Clang geomean <= 1.15 (NEON <= 1.10); flag individual kernels > 1.30.",
    ),
    "B09": BudgetSpec(
        id="B09",
        scope="JNI call boundary",
        name="jni-scalar-roundtrip",
        gate="mixed",
        eval_mode="absolute",
        unit="us",
        requires_baseline=False,
        thresholds=(
            ThresholdConstraint("primary", "p50", "le", 2.0, "us", "Warm scalar round-trip median <= 2 us on D1"),
            ThresholdConstraint("primary", "p95", "le", 8.0, "us", "Warm scalar round-trip p95 <= 8 us on D1"),
        ),
        count_gates=(
            CountConstraint("retained_refs_per_call", "eq", 0, "Zero per-call retained JNI references"),
        ),
        summary="Warm scalar round-trip median <= 2 us, p95 <= 8 us on D1; zero per-call retained refs.",
    ),
    "B10": BudgetSpec(
        id="B10",
        scope="JNI payload",
        name="jni-64kib-byte-array",
        gate="mixed",
        eval_mode="absolute",
        unit="ms",
        requires_baseline=False,
        thresholds=(
            ThresholdConstraint("primary", "p95", "le", 1.0, "ms", "64 KiB byte-array transform p95 <= 1 ms on D1"),
        ),
        count_gates=(
            CountConstraint("digest_mismatches", "eq", 0, "All transformed output digests must match"),
        ),
        summary="64 KiB byte-array transform p95 <= 1 ms on D1; all output digests must match.",
    ),
    "B11": BudgetSpec(
        id="B11",
        scope="Cold and warm launch",
        name="veyl-launch-latency",
        gate="target",
        eval_mode="absolute",
        unit="ms",
        requires_baseline=False,
        thresholds=(
            ThresholdConstraint("cold_first_frame_ms", "p50", "lt", 500.0, "ms", "Cold first real Veyl frame median < 500 ms"),
            ThresholdConstraint("cold_first_frame_ms", "p95", "le", 800.0, "ms", "Cold first real Veyl frame p95 <= 800 ms"),
            ThresholdConstraint("warm_return_ms", "p95", "le", 250.0, "ms", "Warm return p95 <= 250 ms"),
        ),
        summary="Minimal Veyl sample on D1: cold median < 500 ms, cold p95 <= 800 ms, warm p95 <= 250 ms.",
    ),
    "B12": BudgetSpec(
        id="B12",
        scope="Interactive 60 Hz",
        name="interactive-60hz-frame-pacing",
        gate="target",
        eval_mode="absolute",
        unit="ms",
        requires_baseline=False,
        thresholds=(
            ThresholdConstraint("cpu_submit_ms", "p95", "le", 12.0, "ms", "60 Hz p95 CPU+submit <= 12 ms"),
            ThresholdConstraint("gpu_ms", "p95", "le", 12.0, "ms", "60 Hz p95 GPU <= 12 ms"),
            ThresholdConstraint("slots_served_pct", "value", "ge", 99.0, "%", ">= 99% expected active slots served"),
        ),
        summary="60 Hz (16.67 ms): >= 99% active slots served, p95 CPU+submit <= 12 ms and p95 GPU <= 12 ms.",
    ),
    "B13": BudgetSpec(
        id="B13",
        scope="High refresh",
        name="interactive-120hz-frame-pacing",
        gate="target",
        eval_mode="absolute",
        unit="ms",
        requires_baseline=False,
        thresholds=(
            ThresholdConstraint("cpu_submit_ms", "p95", "le", 7.0, "ms", "120 Hz p95 CPU+submit <= 7 ms"),
            ThresholdConstraint("gpu_ms", "p95", "le", 7.0, "ms", "120 Hz p95 GPU <= 7 ms"),
            ThresholdConstraint("slots_served_pct", "value", "ge", 97.0, "%", ">= 97% expected active slots served"),
        ),
        summary="120 Hz (8.33 ms): >= 97% active slots served, p95 CPU+submit <= 7 ms and p95 GPU <= 7 ms.",
    ),
    "B14": BudgetSpec(
        id="B14",
        scope="Input responsiveness",
        name="touch-and-ime-latency",
        gate="target",
        eval_mode="absolute",
        unit="ms",
        requires_baseline=False,
        thresholds=(
            ThresholdConstraint("touch_60hz_ms", "p95", "le", 50.0, "ms", "Touch-down to visible frame p95 <= 50 ms at 60 Hz"),
            ThresholdConstraint("touch_120hz_ms", "p95", "le", 33.0, "ms", "Touch-down to visible frame p95 <= 33 ms at 120 Hz"),
            ThresholdConstraint("ime_commit_ms", "p95", "le", 50.0, "ms", "IME commit to visible text p95 <= 50 ms on D1"),
        ),
        summary="Touch-to-frame p95 <= 50 ms (60 Hz) / <= 33 ms (120 Hz); IME commit to visible text p95 <= 50 ms.",
    ),
    "B15": BudgetSpec(
        id="B15",
        scope="Idle and background",
        name="idle-background-discipline",
        gate="mixed",
        eval_mode="absolute",
        unit="%",
        requires_baseline=False,
        thresholds=(
            ThresholdConstraint("avg_cpu_core_pct", "mean", "lt", 1.0, "%", "Settled foreground CPU average < 1% of one core for 60 s"),
        ),
        count_gates=(
            CountConstraint("clean_recurring_frames", "eq", 0, "No recurring Veyl frames when clean"),
            CountConstraint("post_detach_submissions", "eq", 0, "No submissions after visibility loss / detach ack"),
        ),
        summary="Settled idle < 1% of one core over 60 s; zero recurring clean frames; zero post-detach submissions.",
    ),
    "B16": BudgetSpec(
        id="B16",
        scope="Resource stability",
        name="steady-state-pss-and-leaks",
        gate="mixed",
        eval_mode="paired_ratio",
        unit="MiB",
        requires_baseline=True,
        median_ratio_upper=1.05,
        median_abs_allowance=8.0,
        count_gates=(
            CountConstraint("leaked_sessions", "eq", 0, "App-owned live sessions return to baseline"),
            CountConstraint("leaked_window_refs", "eq", 0, "Window references return to baseline"),
            CountConstraint("leaked_jni_refs", "eq", 0, "JNI references return to baseline"),
            CountConstraint("leaked_observers", "eq", 0, "Observers return to baseline"),
            CountConstraint("leaked_tasks", "eq", 0, "Task counts return to baseline"),
        ),
        summary="Last 100 vs first 100 steady-state cycles median PSS change <= max(8 MiB, 5%); zero resource leaks.",
    ),
    "B17": BudgetSpec(
        id="B17",
        scope="Lifecycle and reliability",
        name="lifecycle-1000-and-soak",
        gate="hard",
        eval_mode="count_only",
        unit="count",
        requires_baseline=False,
        min_pairs=1,
        count_gates=(
            CountConstraint("transitions_completed", "ge", 1000, "At least 1,000 lifecycle transitions completed"),
            CountConstraint("process_restores_completed", "ge", 25, "At least 25 process restores completed"),
            CountConstraint("crashes", "eq", 0, "Zero crashes"),
            CountConstraint("anrs", "eq", 0, "Zero ANRs"),
            CountConstraint("stale_callbacks", "eq", 0, "Zero stale callbacks"),
            CountConstraint("lost_committed_state", "eq", 0, "Zero lost committed state"),
            CountConstraint("late_surface_accesses", "eq", 0, "Zero late surface accesses"),
        ),
        summary="1,000 transitions + 25 process restores + 2h soak: zero crash, ANR, stale callback, lost state, late surface access.",
    ),
    "B18": BudgetSpec(
        id="B18",
        scope="Surface detach",
        name="surface-detach-barrier",
        gate="mixed",
        eval_mode="absolute",
        unit="ms",
        requires_baseline=False,
        thresholds=(
            ThresholdConstraint("primary", "p95", "le", 50.0, "ms", "Destruction callback entry to confirmed cessation p95 <= 50 ms on D1"),
        ),
        count_gates=(
            CountConstraint("post_callback_renderer_accesses", "eq", 0, "Zero renderer accesses beyond callback return"),
        ),
        summary="Surface detach cessation p95 <= 50 ms on D1; zero renderer accesses beyond callback return.",
    ),
    "B19": BudgetSpec(
        id="B19",
        scope="Virtualization",
        name="list-10k-virtualization",
        gate="hard",
        eval_mode="count_only",
        unit="nodes",
        requires_baseline=False,
        min_pairs=1,
        count_gates=(
            CountConstraint("dataset_rows", "ge", 10000, "Dataset has at least 10,000 rows"),
            CountConstraint("live_nodes_over_cap", "eq", 0, "Live row nodes stay within visible + overscan + pinned + pool cap"),
            CountConstraint("doubled_dataset_doubled_nodes", "eq", 0, "Doubling dataset size must not double realized row count"),
        ),
        summary="10k-row list: live row nodes strictly bounded; doubling dataset must not double realized rows.",
    ),
    "B20": BudgetSpec(
        id="B20",
        scope="Package footprint",
        name="package-delivery-footprint",
        gate="mixed",
        eval_mode="paired_ratio",
        unit="bytes",
        requires_baseline=True,
        median_ratio_upper=1.05,
        min_pairs=1,
        count_gates=(
            CountConstraint("debug_payload_count", "eq", 0, "No debug-only payload in release artifact"),
            CountConstraint("duplicate_runtime_count", "eq", 0, "No duplicate runtime in artifact"),
            CountConstraint("unselected_service_count", "eq", 0, "No unselected optional service in artifact"),
        ),
        summary="Flag > 5% size growth vs frozen baseline; zero debug payload, duplicate runtime, or unselected service.",
    ),
    "B21": BudgetSpec(
        id="B21",
        scope="Later Android regressions",
        name="frozen-android-regression",
        gate="hard-after-baseline",
        eval_mode="paired_ratio",
        unit="ms",
        requires_baseline=True,
        median_ratio_upper=1.05,
        p95_ratio_upper=1.05,
        summary="Once frozen, same-device CPU kernels, cold launch, active workload p95 may regress <= 5%.",
    ),
    "B22": BudgetSpec(
        id="B22",
        scope="Platform services",
        name="platform-services-dispatch",
        gate="mixed",
        eval_mode="absolute",
        unit="ms",
        requires_baseline=False,
        thresholds=(
            ThresholdConstraint("primary", "p95", "le", 2.0, "ms", "Main-thread adapter work p95 <= 2 ms per dispatch on D1"),
        ),
        count_gates=(
            CountConstraint("duplicate_terminal_outcomes", "eq", 0, "Zero duplicate terminal outcomes"),
            CountConstraint("outstanding_handles", "eq", 0, "Zero outstanding grants/handles after teardown"),
        ),
        summary="Main-thread adapter dispatch p95 <= 2 ms on D1; zero duplicate terminal outcomes or leaked handles.",
    ),
}


def get_budget(budget_id: str) -> BudgetSpec | None:
    return BUDGETS.get(budget_id.upper())
