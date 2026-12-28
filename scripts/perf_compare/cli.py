"""CLI entrypoint for I01 cross-language benchmarking and A/A + A/B baseline capture."""

from __future__ import annotations

import argparse
import datetime
import json
from pathlib import Path
import sys
import tempfile
from typing import Any

if __package__ in (None, ""):
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
    from perf_compare import SCHEMA_SAMPLE
    from perf_compare.adapters import AgniAdapter, probe_all_adapters
    from perf_compare.config import capture_host_manifest, sha256_tree
    from perf_compare.export import export_public_bundle, load_samples_ndjson, write_evidence_bundle
    from perf_compare.fixtures import edit_flat_agni, flat_expected_token, flat_spec, generate_flat_agni
    from perf_compare.oracle import verify_flat_output, verify_source_restored
    from perf_compare.stats import schedule_ab_pairs, summarize_samples
else:
    from . import SCHEMA_SAMPLE
    from .adapters import AgniAdapter, probe_all_adapters
    from .config import capture_host_manifest, sha256_tree
    from .export import export_public_bundle, load_samples_ndjson, write_evidence_bundle
    from .fixtures import edit_flat_agni, flat_expected_token, flat_spec, generate_flat_agni
    from .oracle import verify_flat_output, verify_source_restored
    from .stats import schedule_ab_pairs, summarize_samples

REPO_ROOT = Path(__file__).resolve().parents[2]


def _run_agni_pair_batch(
    *,
    run_id: str,
    base_bin: Path,
    cand_bin: Path,
    modules: int,
    pairs: int,
    sessions: int,
    mode: str,  # "check" | "build"
    profile: str,
    daemon: bool,
    seed: int,
    work_root: Path,
) -> tuple[dict[str, Any], list[dict[str, Any]]]:
    spec = flat_spec(modules)
    base_ad = AgniAdapter(base_bin)
    cand_ad = AgniAdapter(cand_bin)
    base_probe = base_ad.probe()
    cand_probe = cand_ad.probe()
    if base_probe.status != "available" or cand_probe.status != "available":
        raise RuntimeError(f"Agni arms unavailable: base={base_probe.reason}, cand={cand_probe.reason}")

    samples: list[dict[str, Any]] = []
    measurement = "resident-check" if (mode == "check" and daemon) else ("cli-check" if mode == "check" else "edit-to-executable")
    cache_label = "warm-daemon" if daemon else "warm-disk"
    trial_num = 0

    for s_idx in range(sessions):
        session_id = f"s{s_idx + 1}"
        # Keep completely separate writable roots for baseline and candidate arms (I01.1).
        arm_dirs = {
            "baseline": work_root / f"{session_id}_arm_base",
            "candidate": work_root / f"{session_id}_arm_cand",
        }
        arm_adapters = {"baseline": base_ad, "candidate": cand_ad}
        arm_revs = {"baseline": base_probe.revision, "candidate": cand_probe.revision}
        orig_bytes: dict[str, bytes] = {}
        orig_digests: dict[str, str] = {}
        target_paths: dict[str, Path] = {}

        for arm_name, d in arm_dirs.items():
            meta = generate_flat_agni(spec, d, salt=0)
            target_paths[arm_name] = d / meta["target_file"]
            orig_bytes[arm_name] = target_paths[arm_name].read_bytes()
            # Untimed warmup to establish warm disk/daemon cache and lockfile.
            if mode == "check":
                w = arm_adapters[arm_name].check(d, profile=profile, daemon=daemon)
                if w.returncode != 0:
                    raise RuntimeError(f"warmup check failed for {arm_name}: {w.stdout}{w.stderr}")
            else:
                w, _ = arm_adapters[arm_name].build(d, profile=profile, daemon=daemon)
                if w.returncode != 0:
                    raise RuntimeError(f"warmup build failed for {arm_name}: {w.stdout}{w.stderr}")
            orig_digests[arm_name] = sha256_tree(d)

        orders = schedule_ab_pairs(pairs, seed + s_idx * 997)
        for pair_idx, order in enumerate(orders, start=1):
            salt = s_idx * 1000 + pair_idx + 10
            seq = ("baseline", "candidate") if order == "AB" else ("candidate", "baseline")
            for arm_name in seq:
                trial_num += 1
                d = arm_dirs[arm_name]
                before_dig = sha256_tree(d)
                edit_flat_agni(spec, d, salt=salt)
                after_dig = sha256_tree(d)
                expected_tok = flat_expected_token(spec, salt)
                if mode == "check":
                    res = arm_adapters[arm_name].check(d, profile=profile, daemon=daemon)
                    oracle_ok = res.returncode == 0
                    status = "timeout" if res.timed_out else ("measured" if oracle_ok else "wrong-result")
                else:
                    res, exe = arm_adapters[arm_name].build(d, profile=profile, daemon=daemon)
                    if res.timed_out:
                        oracle_ok = False
                        status = "timeout"
                    elif res.returncode != 0 or exe is None:
                        oracle_ok = False
                        status = "wrong-result"
                    else:
                        run_res = arm_adapters[arm_name].run(exe, d)
                        verdict = verify_flat_output(run_res.stdout, expected_tok, run_res.returncode)
                        oracle_ok = verdict.passed
                        status = "measured" if oracle_ok else "wrong-result"

                samples.append(
                    {
                        "schema": SCHEMA_SAMPLE,
                        "run": run_id,
                        "session": session_id,
                        "trial": trial_num,
                        "pair": pair_idx,
                        "arm": arm_name,
                        "order": order,
                        "tool": "agni",
                        "tool_revision": arm_revs[arm_name],
                        "case": f"flat-{modules}",
                        "edit": "middle-constant",
                        "source_before": before_dig,
                        "source_after": after_dig,
                        "profile": profile,
                        "cache": cache_label,
                        "safety": "checked",
                        "proof_mode": "not-applicable",
                        "measurement": measurement,
                        "wall_ns": res.wall_ns,
                        "cpu_ns": res.cpu_ns,
                        "peak_rss_bytes": res.peak_rss_bytes,
                        "compiler_exit": res.returncode,
                        "oracle": "pass" if oracle_ok else "fail",
                        "status": status,
                    }
                )
                # Restore base source and verify exact digest restoration.
                edit_flat_agni(spec, d, salt=0)
                restored = verify_source_restored(d, orig_digests[arm_name])
                if not restored.passed:
                    raise RuntimeError(restored.reason)

    tools_map = {k: v.to_dict() for k, v in probe_all_adapters(agni_bin=cand_bin).items()}
    tools_map["agni_baseline"] = base_probe.to_dict()
    manifest = capture_host_manifest(
        REPO_ROOT,
        run_id=run_id,
        tools=tools_map,
        fixtures={f"flat-{modules}": {"modules": modules, "fns_per_module": spec.fns_per_module}},
        settings={
            "mode": mode,
            "profile": profile,
            "daemon": daemon,
            "pairs_per_session": pairs,
            "sessions": sessions,
            "seed": seed,
        },
    )
    return manifest, samples


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="perf_compare", description="I01 cross-language benchmark & evidence harness")
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_probe = sub.add_parser("probe", help="Probe all 5 tool adapters and print JSON capability report")
    p_probe.add_argument("--agni", required=True, type=Path)
    p_probe.add_argument("--blood", default=None)
    p_probe.add_argument("--rattle", default=None)

    p_ab = sub.add_parser("compare", help="Run paired interleaved A/A or A/B batch on flat fixture")
    p_ab.add_argument("--baseline-agni", required=True, type=Path)
    p_ab.add_argument("--candidate-agni", required=True, type=Path)
    p_ab.add_argument("--out", required=True, type=Path)
    p_ab.add_argument("--modules", type=int, default=25)
    p_ab.add_argument("--pairs", type=int, default=10)
    p_ab.add_argument("--sessions", type=int, default=2)
    p_ab.add_argument("--mode", choices=("check", "build"), default="build")
    p_ab.add_argument("--profile", choices=("dev", "release"), default="dev")
    p_ab.add_argument("--daemon", action="store_true")
    p_ab.add_argument("--seed", type=int, default=20261228)
    p_ab.add_argument("--bootstrap", type=int, default=10000)

    p_regen = sub.add_parser("regen-summary", help="Deterministically regenerate summary.json from samples.ndjson")
    p_regen.add_argument("--samples", required=True, type=Path)
    p_regen.add_argument("--out", required=True, type=Path)
    p_regen.add_argument("--bootstrap", type=int, default=10000)

    p_pub = sub.add_parser("export-public", help="Export sanitized allowlist public bundle with redaction canary")
    p_pub.add_argument("--src", required=True, type=Path)
    p_pub.add_argument("--dst", required=True, type=Path)

    args = parser.parse_args(argv)
    if args.cmd == "probe":
        report = {k: v.to_dict() for k, v in probe_all_adapters(agni_bin=args.agni, blood_bin=args.blood, rattle_bin=args.rattle).items()}
        print(json.dumps(report, indent=2, sort_keys=True))
        return 0

    if args.cmd == "compare":
        run_id = datetime.datetime.now(datetime.timezone.utc).strftime("run-%Y%m%dT%H%M%SZ")
        with tempfile.TemporaryDirectory(prefix="perf-compare-") as td:
            manifest, samples = _run_agni_pair_batch(
                run_id=run_id,
                base_bin=args.baseline_agni,
                cand_bin=args.candidate_agni,
                modules=args.modules,
                pairs=args.pairs,
                sessions=args.sessions,
                mode=args.mode,
                profile=args.profile,
                daemon=args.daemon,
                seed=args.seed,
                work_root=Path(td),
            )
        repro = (
            f"python3 -I scripts/perf_compare/cli.py compare --baseline-agni BASE --candidate-agni CAND "
            f"--out OUT --modules {args.modules} --pairs {args.pairs} --sessions {args.sessions} "
            f"--mode {args.mode} --profile {args.profile}" + (" --daemon" if args.daemon else "")
        )
        summary = write_evidence_bundle(args.out, manifest=manifest, samples=samples, reproduce_cmd=repro, bootstrap_resamples=args.bootstrap)
        print(json.dumps(summary, indent=2, sort_keys=True))
        return 0

    if args.cmd == "regen-summary":
        samples = load_samples_ndjson(args.samples)
        summary = summarize_samples(samples, bootstrap_resamples=args.bootstrap)
        args.out.write_text(json.dumps(summary, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        return 0

    if args.cmd == "export-public":
        summary = export_public_bundle(args.src, args.dst)
        print(json.dumps(summary, indent=2, sort_keys=True))
        return 0

    return 2


if __name__ == "__main__":
    raise SystemExit(main())
