"""Windows integration checks in a dedicated hidden console, never the caller's console."""
import ctypes as C
import ctypes.wintypes as W
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import traceback

K = C.WinDLL("kernel32", use_last_error=True)
REF = C.byref


class Cell(C.Structure):
    _fields_ = [("x", W.SHORT), ("y", W.SHORT)]


class Rectangle(C.Structure):
    _fields_ = [("Left", W.SHORT), ("Top", W.SHORT), ("Right", W.SHORT), ("Bottom", W.SHORT)]


class Console(C.Structure):
    _fields_ = [("size", Cell), ("cursor", Cell), ("attr", W.WORD), ("window", Rectangle),
                ("maximum", Cell)]


class Key(C.Structure):
    _fields_ = [("down", W.BOOL), ("repeat", W.WORD), ("code", W.WORD), ("scan", W.WORD),
                ("char", W.WCHAR), ("modifier", W.DWORD)]


class Mouse(C.Structure):
    _fields_ = [("position", Cell), ("buttons", W.DWORD), ("modifier", W.DWORD),
                ("flags", W.DWORD)]


class Payload(C.Union):
    _fields_ = [("key", Key), ("mouse", Mouse), ("focused", W.BOOL), ("size", Cell)]


class Record(C.Structure):
    _fields_ = [("kind", W.WORD), ("event", Payload)]


def api(name, result, *params):
    fn = getattr(K, name)
    fn.restype, fn.argtypes = result, params
    return fn


H = W.HANDLE
PTR = C.c_void_p
create = api("CreateFileW", H, W.LPCWSTR, W.DWORD, W.DWORD, PTR, W.DWORD, W.DWORD, H)
close = api("CloseHandle", W.BOOL, H)
describe = api("GetConsoleScreenBufferInfo", W.BOOL, H, PTR)
mode = api("GetConsoleMode", W.BOOL, H, PTR)
read = api("ReadConsoleOutputCharacterW", W.BOOL, H, PTR, W.DWORD, Cell, PTR)
send = api("WriteConsoleInputW", W.BOOL, H, PTR, W.DWORD, PTR)
ctrl_event = api("GenerateConsoleCtrlEvent", W.BOOL, W.DWORD, W.DWORD)
count = api("GetConsoleProcessList", W.DWORD, PTR, W.DWORD)


def require(ok):
    if not ok:
        raise C.WinError(C.get_last_error())


def device(name):
    handle = create(name, 0xC0000000, 3, None, 3, 0, None)
    require(handle != H(-1).value)
    return handle


def capture():
    # Reopen CONOUT$ each time because the alternate screen is a different buffer.
    handle = device("CONOUT$")
    try:
        state, used = Console(), W.DWORD()
        require(describe(handle, REF(state)))
        rect = state.window
        width = rect.Right - rect.Left + 1
        row = C.create_unicode_buffer(width + 1)
        lines = []
        for y in range(rect.Top, rect.Bottom + 1):
            require(read(handle, row, width, Cell(rect.Left, y), REF(used)))
            lines.append(row.value.rstrip())
        return rect, lines
    finally:
        close(handle)


def expect(proc, fragment):
    until = time.monotonic() + 8
    while True:
        rect, lines = capture()
        for n, line in enumerate(lines):
            if fragment in line:
                return Cell(rect.Left + line.index(fragment), rect.Top + n)
        if proc.poll() is not None or time.monotonic() > until:
            raise AssertionError((fragment, proc.returncode, lines))
        time.sleep(.03)


def modes(source, output):
    def value(handle):
        result = W.DWORD()
        require(mode(handle, REF(result)))
        return result.value
    return value(source), value(output)


def resize(width, height):
    output = device("CONOUT$")
    try:
        rect = Rectangle(0, 0, width - 1, height - 1)
        apply = api("SetConsoleWindowInfo", W.BOOL, H, W.BOOL, PTR)
        require(apply(output, True, REF(rect)))
    finally:
        close(output)


def worker(exe, root):
    pids = (W.DWORD * 8)()
    if count(pids, len(pids)) != 1 or pids[0] != os.getpid():
        raise RuntimeError("A private console is required")
    assert C.sizeof(Record) == 20
    source = device("CONIN$")
    output = device("CONOUT$")
    original = modes(source, output)
    env = dict(os.environ, TERM="xterm-256color", NO_COLOR="1", AGNI_HOME=str(root / "home"))
    for key in ("CI", "AGNI_COLOR"):
        env.pop(key, None)
    env.update(AGNI_DAEMON="off", AGNI_JOBS="1", AGNI_PROGRESS="never")
    (root / "agni.toml").write_text('[package]\nname="example"\nversion="0.1.0"\nentry="main.agni"\n')
    (root / "main.agni").write_text("module main;\nfn main(): i32 { return 0; }\n")

    def emit(record):
        sent = W.DWORD()
        require(send(source, REF(record), 1, REF(sent)))
        assert sent.value == 1

    def key(code, ch="\0"):
        for down in (1, 0):
            emit(Record(1, Payload(key=Key(down, 1, code, 0, ch, 0))))

    def mouse(pos, flags=0, state=1):
        emit(Record(2, Payload(mouse=Mouse(pos, state, 0, flags))))
        if flags == 0:
            emit(Record(2, Payload(mouse=Mouse(pos, 0, 0, 0))))

    for case in ("keyboard", "cancel", "break", "mouse", "version", "guide", "resize", "check",
                 "build", "test", "run", "lint"):
        actions = {"check":"1","build":"2","test":"3","run":"4","lint":"5"}
        if case in actions:
            code = {
                "check": 'fn main(): i32 { return "bad"; }',
                "build": "fn main(): i32 { return 0; }",
                "test": 'test "menu_probe" {}\nfn main(): i32 { return 0; }',
                "run": "fn main(): i32 { return 42; }",
                "lint": "fn narrow(x:i32):u8{return x as u8;}\n"
                        "fn main():i32 {if(narrow(7)==7){return 0;} return 1;}"
            }[case]
            (root / "main.agni").write_text("module main;\n"+code+"\n", encoding="utf8")
        flags = subprocess.CREATE_NEW_PROCESS_GROUP if case == "break" else 0
        proc = subprocess.Popen([exe, "ui"], cwd=root, env=env, creationflags=flags)
        try:
            expect(proc, "$ agni check")
            if case == "guide":
                expect(proc, "Package / example")
                key(0x70)
                expect(proc, "Guide / Check")
                emit(Record(16,Payload(focused=0)))
                emit(Record(16,Payload(focused=1)))
                key(0x28)
                expect(proc, "Guide / Build")
                key(0x1b, "\x1b")
                expect(proc, "[Esc] Close")
                expect(proc, "$ agni build")
                mouse(expect(proc, "[?] Guide"))
                expect(proc, "Guide / Build")
                mouse(expect(proc, "[Esc] Back"))
                expect(proc, "[?] Guide")
                mouse(expect(proc, "[Esc] Close"))
            elif case == "resize":
                initial, _ = capture()
                key(0x28)
                expect(proc, "$ agni build")
                resize(38,14)
                emit(Record(4,Payload(size=Cell(38,14))))
                expect(proc,"Compile the project")
                expect(proc,"$ agni build")
                w, h = initial.Right-initial.Left+1, initial.Bottom-initial.Top+1
                resize(w,h)
                emit(Record(4,Payload(size=Cell(w,h))))
                expect(proc,"Up/Down or wheel to move")
                expect(proc,"$ agni build")
                mouse(expect(proc, "[Esc] Close"))
            elif case in actions:
                key(ord(actions[case]),actions[case])
                expect(proc,"$ agni "+case)
                if case == "run":
                    mouse(expect(proc,"[Enter] Launch"))
                else:
                    key(0x0D, "\r")
            elif case == "keyboard":
                key(0x28)
                expect(proc, "$ agni build")
                key(0x23)
                expect(proc, "$ agni --version")
                key(0x1B, "\x1b")
            elif case == "cancel":
                key(0x43, "\x03")
            elif case == "break":
                require(ctrl_event(1, proc.pid))
            elif case == "mouse":
                build = expect(proc, "2  Build")
                mouse(build, flags=1, state=0)
                expect(proc, "* 2  Build")
                mouse(build)
                expect(proc, "$ agni build")
                mouse(build, flags=4, state=(-120 << 16) & 0xFFFFFFFF)
                expect(proc, "$ agni test")
                mouse(expect(proc, "[Esc] Close"))
            else:
                mouse(expect(proc, "7  Version"))
                expect(proc, "$ agni --version")
                mouse(expect(proc, "[Enter] Launch"))
            status = proc.wait(timeout=120 if case in actions else 10)
            assert status == {"cancel":130,"break":130,"check":1,"run":42}.get(case,0), (case,status,capture())
            if case == "build":
                assert (root / ".agni").is_dir()
            for action, marker in (("check","error["),("test","menu_probe"),("lint","W0925")):
                if action == case:
                    assert any(marker in line for line in capture()[1]), (case,capture())
            assert modes(source, output) == original
            if case == "version":
                assert any(line.startswith("agni ") for line in capture()[1]), capture()
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
    close(output)
    close(source)


def main():
    exe = str(Path(sys.argv[1]).resolve(strict=True))
    if len(sys.argv) == 4 and sys.argv[2] == "--private":
        root = Path(sys.argv[3])
        try:
            worker(exe, root)
        except Exception:
            (root / "failure.txt").write_text(traceback.format_exc(), encoding="utf8")
            return 1
        return 0
    with tempfile.TemporaryDirectory(prefix="agni console ") as name:
        info = subprocess.STARTUPINFO()
        info.dwFlags |= subprocess.STARTF_USESHOWWINDOW
        info.wShowWindow = subprocess.SW_HIDE
        run = subprocess.run([sys.executable, "-IB", str(Path(__file__).resolve()), exe,
                              "--private", name], startupinfo=info, timeout=720,
                             creationflags=subprocess.CREATE_NEW_CONSOLE)
        if run.returncode:
            log = Path(name) / "failure.txt"
            if log.exists():
                print(log.read_text(encoding="utf8"), file=sys.stderr)
            return run.returncode
    print("12 native console cases passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
