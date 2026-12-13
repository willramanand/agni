"""L4.5 manifest metadata, reduced no-op re-hashing, tamper rejection, and worker memory sampling."""

import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import unittest

CLYNX_EXE = Path(sys.argv[1]).resolve()
CLYNXC_EXE = Path(sys.argv[2]).resolve()
WORK_ROOT = Path(sys.argv[3]).resolve() if len(sys.argv) > 3 else None


def sha256_bytes(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run_cmd(exe, *args, cwd=None, env=None, expected=0):
    merged = dict(os.environ)
    merged.setdefault("CLYNX_DAEMON", "off")
    merged.setdefault("CLYNX_STD_CACHE", "off")
    merged.setdefault("CLYNX_COLOR", "never")
    if env:
        merged.update(env)
    proc = subprocess.run(
        [str(exe), *(str(a) for a in args)],
        cwd=str(cwd) if cwd else None,
        env=merged,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=120,
    )
    if expected is not None and proc.returncode != expected:
        raise AssertionError(
            f"{exe.name} {' '.join(str(a) for a in args)} exited {proc.returncode} (expected {expected})\n"
            f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
        )
    return proc


def backdate_tree(paths, age_seconds=30.0):
    if os.name == "nt":
        import ctypes

        class FILE_BASIC_INFO(ctypes.Structure):
            _fields_ = [
                ("CreationTime", ctypes.c_int64),
                ("LastAccessTime", ctypes.c_int64),
                ("LastWriteTime", ctypes.c_int64),
                ("ChangeTime", ctypes.c_int64),
                ("FileAttributes", ctypes.c_uint32),
            ]

        k32 = ctypes.windll.kernel32
        k32.CreateFileW.restype = ctypes.c_void_p
        k32.CreateFileW.argtypes = [
            ctypes.c_wchar_p, ctypes.c_uint32, ctypes.c_uint32,
            ctypes.c_void_p, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_void_p,
        ]
        k32.GetFileInformationByHandleEx.argtypes = [
            ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p, ctypes.c_uint32,
        ]
        k32.SetFileInformationByHandle.argtypes = [
            ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p, ctypes.c_uint32,
        ]
        k32.CloseHandle.argtypes = [ctypes.c_void_p]
        delta = int(age_seconds * 10_000_000)
        for p in paths:
            h = k32.CreateFileW(str(p), 0x100, 7, None, 3, 0x80, None)
            if h and h != ctypes.c_void_p(-1).value:
                try:
                    info = FILE_BASIC_INFO()
                    if k32.GetFileInformationByHandleEx(h, 0, ctypes.byref(info), ctypes.sizeof(info)):
                        info.LastWriteTime -= delta
                        info.ChangeTime -= delta
                        k32.SetFileInformationByHandle(h, 0, ctypes.byref(info), ctypes.sizeof(info))
                finally:
                    k32.CloseHandle(h)
    else:
        deadline = time.monotonic() + 10.0
        while True:
            newest = max(max(st.st_mtime_ns, st.st_ctime_ns) for st in (Path(p).stat() for p in paths))
            remaining = (newest + 2_000_000_000 - time.time_ns()) / 1e9
            if remaining <= 0:
                break
            budget = deadline - time.monotonic()
            if budget <= 0:
                raise AssertionError(f"stat-index files still {remaining:.3f}s inside 2s guard")
            time.sleep(min(remaining, budget))


class L45ManifestTests(unittest.TestCase):
    def setUp(self):
        if WORK_ROOT is not None:
            WORK_ROOT.mkdir(parents=True, exist_ok=True)
        self._tmp = tempfile.TemporaryDirectory(
            prefix="l45-manifest-", dir=str(WORK_ROOT) if WORK_ROOT else None
        )
        self.addCleanup(self._tmp.cleanup)
        self.tmp = Path(self._tmp.name)

    def create_multi_module_project(self, name="multi", modules=10):
        src_dir = self.tmp / name
        src_dir.mkdir(parents=True, exist_ok=True)
        files = []
        imports = []
        calls = []
        for idx in range(modules):
            mod = f"m{idx}"
            mod_file = src_dir / f"{mod}.cx"
            padding = "\n".join(f"// padding line {idx}:{k} for realistic source size" for k in range(30))
            mod_file.write_text(
                f"module {mod};\n{padding}\npub fn val_{idx}(): i32 {{ return {idx + 1}; }}\n",
                encoding="utf-8",
            )
            files.append(mod_file)
            imports.append(f"import {mod};")
            calls.append(f"{mod}::val_{idx}()")
        main_cx = src_dir / "main.cx"
        main_cx.write_text(
            "module main;\n" + "\n".join(imports) + "\nfn main(): i32 { return " + " + ".join(calls) + "; }\n",
            encoding="utf-8",
        )
        files.append(main_cx)
        return src_dir, main_cx, files

    def test_noop_rehashes_zero_bytes_on_stat_hit_and_rejects_corrupt_manifests(self):
        src_dir, main_cx, files = self.create_multi_module_project("noop_zero", modules=10)
        cache_root = self.tmp / "cache"
        out_exe = self.tmp / ("prog" + (".exe" if os.name == "nt" else ""))
        timings_path = self.tmp / "timings.json"
        total_src_bytes = sum(len(f.read_bytes()) for f in files)

        # Backdate sources > 2s so StatIndex does not reject clean entries for racily-clean mtimes.
        backdate_tree(files, age_seconds=15.0)

        def build(extra_env=None):
            if timings_path.exists():
                timings_path.unlink()
            run_cmd(
                CLYNXC_EXE, "build", main_cx, "--module-root", src_dir,
                "--cache-root", cache_root, "--debug=none",
                "-o", out_exe, "--timings", timings_path, "--format", "json",
                env=extra_env,
            )
            return json.loads(timings_path.read_text(encoding="utf-8"))

        cold = build()
        self.assertFalse(cold["cache_hit"])
        self.assertGreater(cold["counters"]["bytes_hashed"], total_src_bytes)

        # Backdate generated manifest/executable/slot artifacts outside 2s window, then warm noop1 populates StatIndex
        # and warm noop2 validates cleanly with 0 source bytes streamed/re-hashed.
        slot_dirs = [p for p in (cache_root / "cache").iterdir() if p.is_dir()]
        self.assertEqual(len(slot_dirs), 1)
        slot = slot_dirs[0]
        backdate_tree([out_exe, slot / "manifest"], age_seconds=15.0)

        noop1 = build()
        self.assertTrue(noop1["cache_hit"])
        self.assertEqual(set(noop1["milliseconds"]), {"input_manifest"})

        noop2 = build()
        self.assertTrue(noop2["cache_hit"])
        self.assertEqual(noop2["counters"]["bytes_hashed"], 0, noop2)

        # Bypass stat cache: full source re-hash occurs as expected (`>= total_src_bytes`).
        bypass = build(extra_env={"CRUX_INTERNAL_NO_STAT_CACHE": "1"})
        self.assertTrue(bypass["cache_hit"])
        self.assertGreaterEqual(bypass["counters"]["bytes_hashed"], total_src_bytes)
        self.assertLess(noop2["counters"]["bytes_hashed"], bypass["counters"]["bytes_hashed"])

        # Tamper/corrupt input-manifest (append, truncate, flip MAC) -> clean noop miss (runs frontend & metadata) + recovery.
        input_manifest = slot / "input-manifest"
        raw_im = input_manifest.read_bytes()
        mac_pos = raw_im.index(b"\nmac ") + 5
        flipped_im = raw_im[:mac_pos] + (b"1" if raw_im[mac_pos:mac_pos + 1] == b"0" else b"0") + raw_im[mac_pos + 1:]
        for damaged in (raw_im + b"x", raw_im[:-1], flipped_im):
            input_manifest.write_bytes(damaged)
            miss = build()
            self.assertNotEqual(set(miss["milliseconds"]), {"input_manifest"}, miss)
            self.assertGreater(miss["counters"]["modules_checked"], 0, miss)
            self.assertIn("metadata", miss["milliseconds"], miss)
            hit_again = build()
            self.assertTrue(hit_again["cache_hit"])
            self.assertEqual(set(hit_again["milliseconds"]), {"input_manifest"}, hit_again)

        # Tamper/corrupt CGU manifest -> clean miss (cache_hit=False, relinks) + recovery.
        cgu_manifest = slot / "manifest"
        raw_cm = cgu_manifest.read_bytes()
        cm_mac_pos = raw_cm.index(b"\nmac ") + 5
        flipped_cm = raw_cm[:cm_mac_pos] + (b"1" if raw_cm[cm_mac_pos:cm_mac_pos + 1] == b"0" else b"0") + raw_cm[cm_mac_pos + 1:]
        for damaged in (raw_cm + b"!", raw_cm[:-2], flipped_cm):
            cgu_manifest.write_bytes(damaged)
            miss_cm = build()
            self.assertFalse(miss_cm["cache_hit"])
            self.assertIn("metadata", miss_cm["milliseconds"])
            hit_cm = build()
            self.assertTrue(hit_cm["cache_hit"])
            self.assertEqual(set(hit_cm["milliseconds"]), {"input_manifest"}, hit_cm)

        # Tamper stat-index.v1 -> StatIndex MAC rejects corrupted index cleanly, falls back to full stream & repairs.
        stat_file = cache_root / "stat-index.v1"
        self.assertTrue(stat_file.is_file())
        raw_si = stat_file.read_bytes()
        stat_file.write_bytes(raw_si[:-4] + b"XXXX")
        fallback = build()
        self.assertTrue(fallback["cache_hit"])
        self.assertGreaterEqual(fallback["counters"]["bytes_hashed"], total_src_bytes)

        print(
            f"REHASH_BYTES: cold={cold['counters']['bytes_hashed']} "
            f"noop_bypass={bypass['counters']['bytes_hashed']} "
            f"noop_stat_cached={noop2['counters']['bytes_hashed']} "
            f"total_src={total_src_bytes}",
            flush=True,
        )

    def test_unchanged_artifacts_and_worker_memory_sampling(self):
        src_dir, main_cx, files = self.create_multi_module_project("artifacts_mem", modules=10)
        edited_mod = src_dir / "m0.cx"
        orig_mod_text = edited_mod.read_text(encoding="utf-8")

        def run_sequence(jobs_flag, tag):
            cache_root = self.tmp / f"cache_{tag}"
            out_exe = self.tmp / f"app_{tag}" / ("prog" + (".exe" if os.name == "nt" else ""))
            out_exe.parent.mkdir(parents=True, exist_ok=True)
            timings_path = self.tmp / f"timings_{tag}.json"
            extra = ["-j", str(jobs_flag)] if jobs_flag is not None else []

            def bld():
                if timings_path.exists():
                    timings_path.unlink()
                run_cmd(
                    CLYNXC_EXE, "build", main_cx, "--module-root", src_dir,
                    "--cache-root", cache_root, "--debug=none",
                    "-o", out_exe, "--timings", timings_path, "--format", "json", *extra,
                )
                return json.loads(timings_path.read_text(encoding="utf-8"))

            t_cold = bld()
            self.assertFalse(t_cold["cache_hit"])
            cold_hash = sha256_bytes(out_exe)
            cold_run = run_cmd(out_exe, expected=55)
            self.assertEqual(cold_run.returncode, 55)

            t_warm = bld()
            self.assertTrue(t_warm["cache_hit"])
            warm_hash = sha256_bytes(out_exe)
            self.assertEqual(warm_hash, cold_hash)

            # Verify peak memory reporting in timings JSON.
            for label, report in (("cold", t_cold), ("warm", t_warm)):
                mem = report.get("memory")
                self.assertIsInstance(mem, dict, (tag, label, report))
                self.assertGreater(mem["peak_rss_bytes"], 0)
                self.assertGreater(mem["working_set_bytes"], 0)
                self.assertGreaterEqual(mem["peak_rss_bytes"], mem["working_set_bytes"])

            # Edit m0 body, rebuild -> exit code changes (val_0 1 -> 101, sum = 155), then restore & verify artifact parity.
            edited_mod.write_text(orig_mod_text.replace("return 1;", "return 101;"), encoding="utf-8")
            t_edit = bld()
            self.assertFalse(t_edit["cache_hit"])
            self.assertGreater(t_edit["counters"]["cgus_reused"], 0)
            run_cmd(out_exe, expected=155)

            edited_mod.write_text(orig_mod_text, encoding="utf-8")
            t_restored = bld()
            self.assertFalse(t_restored["cache_hit"])
            self.assertGreater(t_restored["counters"]["cgus_reused"], 0)
            restored_hash = sha256_bytes(out_exe)
            self.assertEqual(restored_hash, cold_hash)
            run_cmd(out_exe, expected=55)

            return t_cold, t_warm

        mem_rows = []
        for workers in (1, 4, None):
            label = str(workers) if workers is not None else "default"
            c, w = run_sequence(workers, label)
            mem_rows.append(
                f"workers={label}:cold_peak={c['memory']['peak_rss_bytes']},"
                f"warm_peak={w['memory']['peak_rss_bytes']},"
                f"cold_ws={c['memory']['working_set_bytes']},"
                f"warm_ws={w['memory']['working_set_bytes']}"
            )
        print("MEMORY_SAMPLES: " + " | ".join(mem_rows), flush=True)


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])
