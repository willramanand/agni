"""Exercise the pool and its error envelope in disposable child processes."""
import os
import subprocess
import sys


def main(executable):
    env = dict(os.environ, AGNI_INTERNAL_JOBSERVER="off")
    env.pop("AGNI_INTERNAL_STACK_THREAD", None)
    env.pop("AGNI_INTERNAL_STACK_SIZE", None)
    for mode, code, message in [
            ("nested", 0, b""),
            ("fallback", 0, b""),
            ("line", 0, b"\r" + b" " * 130 + b"\r"),
            ("worker", 70, b"guarded worker\n"),
            ("guarded", 1, b'reason="a\\nb"\n'),
            ("restored", 1, b"agni: LLVM fatal error: a?b\n")]:
        settings = env if mode != "fallback" else dict(env, AGNI_INTERNAL_STACK_THREAD="fail")
        run = subprocess.run([executable, mode], env=settings, timeout=20, capture_output=True)
        if (run.returncode, run.stdout, run.stderr) != (code, b"", message):
            raise AssertionError(f"{mode} got {run.returncode} {run.stdout!r} {run.stderr!r}")


if __name__ == "__main__":
    main(sys.argv[1])
