"""L-DX.10 consumer examples from docs/architecture/lang-review/08-consumer-friction-dx.md.

Each main.agni must pass check. Variants record the complete sequence of error codes.
When a language change makes a variant valid, retain its source and set its entry
to the empty string. Programs may use real files, services or foreign functions,
so these tests never execute them.
"""

import argparse
import json
from pathlib import Path
import subprocess


ROOT = Path(__file__).resolve().parent / "ergonomics" / "scenarios"
S09 = "s09_higher_order/ice_own_fn_as_ref.agni"
SCENARIOS = {
    "s01_basics": {},
    "s02_structs_methods": {"fail_return_field_no_move.agni": ""},  # L-DX.2 by-value receiver
    "s03_borrowed_views": {},
    "s04_borrowed_aggregates": {},
    "s05_generic_containers": {"fail_return_no_move.agni": ""},  # L-DX.2 generic optional
    "s06_generic_fns": {},
    "s07_interfaces": {"fail_own_iface.agni": ""},  # L-DX.6 + L7.2: own Shape derefs via (&own Shape).area().
    "s08_iteration": {"fail_iter_mut_slice.agni": "E0414"},  # L-DX.7 fixed SliceMut for-in; filter fn(&i32) != FnMut(&&i32) stays E0414.
    "s09_higher_order": {
        "fail_untyped_params.agni": "",  # L7.3: untyped closure params inferred from context.
        "ice_own_fn_as_ref.agni": "",  # L3.7 checks lowering separately.
    },
    "s10_closures": {},
    "s11_stored_callbacks": {  # L-DX.4: fn items and capture-free new fn coerce with null env.
        "fail_fn_ptr_to_own_fnmut.agni": "",
        "fail_new_fn_no_capture.agni": "",
    },
    "s12_error_propagation": {},
    "s13_resource_cleanup": {},
    "s14_files": {},
    "s15_network_request": {},
    "s16_db_transaction": {},
    "s17_worker_threads": {},
    "s18_scoped_concurrency": {
        "fail_first_try.agni": "E0102",  # L-DX.7 fixed SliceMut for-in; shared split_at_mut receiver stays E0102.
        "fail_void_task.agni": "E0102",  # L3.7
    },
    "s19_async": {
        "fail_spawn_fallible.agni": "",  # L3.7 tracks the slot until the executor finishes.
        "probe_seq.agni": "",
    },
    "s20_cancellation": {"probe_enum_eq.agni": ""},  # L-DX.3
    "s21_ecs_update": {"fail_spawn_keyword.agni": ""},  # L7.12: spawn is unreserved.
    "s22_event_dispatch": {"fail_first_try.agni": "E0110"},  # L3.7: remaining HashMap import
    "s23_asset_loading": {},
    "s24_gpu_resources": {"fail_leak_buf.agni": "E0208", "fail_leak_mesh.agni": "E0208"},
    "s25_custom_allocator": {"fail_unsafe_fn_body.agni": "E0830"},
    "s26_arenas": {
        "fail_mut_to_shared_field.agni": "",  # L-DX.1: &mut T -> &T coercion
        "fail_no_mut_to_shared_coercion.agni": "",  # L-DX.1: &mut T -> &T coercion
        "fail_return_ref_to_ref_enum.agni": "",  # L3.7 + L-DX.1: &mut T -> &T coercion
        "probe_reb2.agni": "",
    },
    "s27_c_interop": {},
}


def compile_case(args, command, source, *options):
    proc = subprocess.run(
        [args.cruxc, command, ROOT / source, "--format", "json", "--no-daemon",
         "--cache-root", args.work / "cache", *options],
        cwd=args.work, capture_output=True, timeout=120,
    )
    try:
        report = json.loads(proc.stdout)
    except ValueError as exc:
        raise RuntimeError(f"{source}: exit {proc.returncode}, invalid JSON: {proc.stdout!r} {proc.stderr!r}") from exc
    errors = [d for d in report["diagnostics"] if d["severity"] != "warning"]
    return proc.returncode, report, errors


def lower_s09(args):
    # L3.7: this passed check but hit E9000 in lowering. Build without linking.
    for backend in ("fast", "llvm"):
        rc, report, errors = compile_case(args, "build", S09, f"--backend={backend}", "--emit-obj",
                                          "-j", "2", "-o", args.work / backend)
        if rc != 0 or errors or report["checks"]["code_generation"] != "passed":
            print(f"FAIL {S09} ({backend}): exit {rc}\n{report}")
            return 1
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cruxc", type=Path)
    parser.add_argument("work", type=Path)
    parser.add_argument("--lower-s09", action="store_true")
    args = parser.parse_args()
    args.cruxc = args.cruxc.resolve()
    args.work = args.work.resolve()
    args.work.mkdir(parents=True, exist_ok=True)
    if args.lower_s09:
        return lower_s09(args)

    cases = {f"{name}/{file}": codes.split() for name, variants in SCENARIOS.items()
             for file, codes in {"main.agni": "", **variants}.items()}
    actual = {p.relative_to(ROOT).as_posix() for p in ROOT.rglob("*.agni")}
    if actual != cases.keys():
        print(f"FAIL missing fixtures: {sorted(cases.keys() - actual)}, unregistered: {sorted(actual - cases.keys())}")
        return 1
    failed = 0
    for source, expected in cases.items():
        rc, report, errors = compile_case(args, "check", source)
        status = "error" if expected else "success"
        if "E0901" in expected or "E0902" in expected:
            status = "unsupported"
        want = (1 if expected else 0, status, expected)
        got = (rc, report["status"], [d["code"] for d in errors])
        if got != want:
            print(f"FAIL {source}: expected {want}, got {got}\n{errors}")
            failed += 1
    print(f"{len(SCENARIOS)} scenarios, {len(cases) - failed}/{len(cases)} checks matched")
    return int(failed != 0)


if __name__ == "__main__":
    raise SystemExit(main())
