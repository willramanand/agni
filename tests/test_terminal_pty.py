"""Linux PTY tests against a built, integrated agni. Accept the executable path as argv[1]."""
import os
import pty
import select
import signal
import struct
import subprocess
import sys
import tempfile
import termios
import time
import unittest
from pathlib import Path
from fcntl import ioctl

TOOL = Path(sys.argv.pop(1)).resolve(strict=True)
ENTER = b"\033[?1049h"
RESTORED = b"\033[?2004l\033[?1006l\033[?1003l\033[0m\033[?25h\033[?1049l"


class Menu(unittest.TestCase):
    def setUp(self):
        clean = tempfile.TemporaryDirectory(prefix="agni menu ")
        self.addCleanup(clean.cleanup)
        self.cwd = Path(clean.name)
        self.env = dict(os.environ, TERM="xterm-256color", AGNI_HOME=str(self.cwd / "home"))
        for k in ("CI", "AGNI_COLOR", "NO_COLOR"):
            self.env.pop(k, None)
        self.env.update(AGNI_DAEMON="off", AGNI_JOBS="1", AGNI_PROGRESS="never")
        self.master, self.slave = pty.openpty()
        self.addCleanup(os.close, self.master)
        self.addCleanup(os.close, self.slave)
        self.original = termios.tcgetattr(self.slave)
        self.resize(80, 24)
        self.buffer = b""

    def resize(self, width, height):
        ioctl(self.slave, termios.TIOCSWINSZ, struct.pack("HHHH", height, width, 0, 0))

    def launch(self, *args, project=True, name="demo", program=None):
        if project:
            (self.cwd / "agni.toml").write_text(
                f'[package]\nname = "{name}"\nversion = "0.1.0"\nentry = "src/main.agni"\n'
            )
            (self.cwd / "src").mkdir()
            (self.cwd / "src/main.agni").write_text(program or "module main;\nfn main(): i32 { return 0; }\n")
        self.proc = subprocess.Popen([str(TOOL), *args], cwd=self.cwd, env=self.env,
                                     stdin=self.slave, stdout=self.slave, stderr=self.slave)
        self.addCleanup(self.proc.wait, timeout=5)
        self.addCleanup(self.proc.kill)

    def expect(self, marker):
        limit = time.monotonic() + 8
        while marker not in self.buffer:
            if not select.select([self.master], [], [], max(0, limit - time.monotonic()))[0]:
                self.fail(f"missing {marker!r} before {self.buffer[-1000:]!r}")
            self.buffer += os.read(self.master, 8192)
        before, self.buffer = self.buffer.split(marker, 1)
        return before

    def send(self, data):
        self.assertEqual(os.write(self.master, data), len(data))

    def finish(self, status=0):
        self.expect(RESTORED)
        self.assertEqual(self.proc.wait(timeout=10), status)
        self.assertEqual(termios.tcgetattr(self.slave), self.original)

    def test_arrow_number_escape(self):
        self.launch()
        first = self.expect(b"$ agni check")
        self.assertIn(ENTER, first)
        self.assertIn(b"\033[1;30;46m>  1  Check", first)
        for key, action in ((b"\033[B", b"build"), (b"3", b"test"), (b"\t", b"run"),
                            (b"j", b"lint"), (b"\033[Z", b"run"), (b"\033[F", b"--version"),
                            (b"\033[A", b"--help"), (b"\033[H", b"check")):
            self.send(key)
            self.expect(b"$ agni " + action)
        self.send(b"\033")
        self.finish()
        self.assertFalse((self.cwd / ".agni").exists())

    def test_resize_paste_and_colorless_mouse(self):
        self.env["NO_COLOR"] = "1"
        self.resize(24, 8)
        self.launch("ui")
        self.expect(b"Resize or Esc to close")
        self.send(b"\r")
        self.resize(80, 24)
        frame = self.expect(b"Up/Down or wheel to move")
        self.assertNotRegex(frame, rb"\033\[[0-9;]*m")
        # At 80x24 the left edge is cell 3. Action rows are 9..15 and buttons are on row 18.
        self.send(b"\033[200~4\r\033[201~\033[<35;8;10M")
        self.expect(b" * 2  Build")
        self.expect(b"$ agni check")
        self.send(b"\033[<0;8;10M")
        self.expect(b"$ agni build")
        self.send(b"\033[<65;8;10M")
        self.expect(b"$ agni test")
        self.send(b"\033[<64;8;10M")
        self.expect(b"$ agni build")
        self.send(b"\033[<0;22;18M")
        self.finish()

    def test_mouse_executes_real_version_after_restoring_terminal(self):
        self.launch("ui")
        self.expect(b"[Esc] Close")
        self.send(b"\033[<0;8;15M")
        self.expect(b"$ agni --version")
        self.send(b"\033[<0;6;18M")
        self.finish()
        self.expect(b"agni ")

    def test_empty_directory_help_and_version(self):
        self.launch(project=False)
        frame = self.expect(b"$ agni --help")
        self.assertIn(b"No package", frame)
        self.assertNotIn(b"Build", frame)
        self.send(b"?")
        self.expect(b"1 - 2    Select")
        self.send(b"J")
        self.expect(b"Guide / Version")
        self.send(b"K")
        self.expect(b"Guide / Help")
        self.send(b"?")
        self.expect(b"[?] Guide")
        self.send(b"\033[B\r")
        self.finish()
        self.expect(b"agni ")

    def test_cancel(self):
        self.launch()
        self.expect(b"[Esc] Close")
        self.send(b"\003")
        self.finish(130)

    def test_ctrl_d_quits_cleanly(self):
        self.launch()
        self.expect(b"[Esc] Close")
        self.send(b"\004")
        self.finish(0)

    def test_ctrl_z_quits_cleanly(self):
        self.launch()
        self.expect(b"[Esc] Close")
        self.send(b"\032")
        self.finish(0)

    def test_external_interrupt(self):
        self.launch()
        self.expect(b"[Esc] Close")
        self.proc.send_signal(signal.SIGTERM)
        self.finish(128 + signal.SIGTERM)

    def test_guide_selection_and_focus(self):
        self.launch()
        self.expect(b"Package / demo")
        self.expect(b"[?] Guide")
        self.send(b"2?")
        self.expect(b"Guide / Build")
        self.expect(b"Produce a development build.")
        self.send(b"\033[B")
        self.expect(b"Guide / Test")
        self.send(b"\033")
        self.expect(b"[?] Guide")
        self.expect(b"$ agni test")
        self.send(b"\033OP")
        self.expect(b"Guide / Test")
        self.send(b"\033[O")
        self.expect(b"Guide / Test")
        self.send(b"\033[I")
        self.expect(b"Guide / Test")
        self.send(b"?")
        self.expect(b"[Esc] Close")
        self.send(b"q")
        self.finish()

    def test_mouse_help_back_resize(self):
        self.launch("ui")
        self.expect(b"[Esc] Close")
        self.send(b"\033[<0;8;12M")
        self.expect(b"$ agni run")
        self.send(b"\033[<0;73;6M")
        self.expect(b"Guide / Run")
        self.expect(b"[Esc] Back")
        self.resize(38, 14)
        self.expect(b"Guide / Run")
        self.expect(b"[Esc] Back")
        self.resize(80, 24)
        self.expect(b"Guide / Run")
        self.send(b"\033[<0;22;18M")
        self.expect(b"[?] Guide")
        self.expect(b"$ agni run")
        self.send(b"\033[<0;22;18M")
        self.finish()

    def test_manifest_in_unicode_path(self):
        self.cwd /= "Équipe 週末"
        self.cwd.mkdir()
        self.resize(33, 14)
        self.launch(name="project_long_name_end42")
        self.expect(b"projec...end42")
        self.expect(b"[?] Guide")
        self.resize(80,24)
        self.expect(b"Package / project_long_name_end42")
        self.send(b"q")
        self.finish()

    def test_invalid_name_does_not_reach_display(self):
        self.launch(name="unsafe\\u001B[999m")
        first = self.expect(b"[Esc] Close")
        self.assertIn(b"Check the project manifest",first)
        self.assertNotIn(b"\033[999m",first)
        self.assertNotIn(b"unsafe",first)
        self.send(b"q")
        self.finish()

    def run_action(self, number, name, program, status=0, marker=None):
        self.launch("ui", program=program)
        self.expect(b"[Esc] Close")
        self.send(str(number).encode())
        if number != 1:
            self.expect(b"$ agni " + name.encode())
        self.send(b"\r")
        self.expect(RESTORED)
        until = time.monotonic()+120
        while time.monotonic() < until:
            if select.select([self.master],[],[],0.1)[0]:
                self.buffer += os.read(self.master,8192)
            elif self.proc.poll() is not None:
                break
        self.assertEqual(self.proc.wait(timeout=1),status,self.buffer)
        self.assertEqual(termios.tcgetattr(self.slave),self.original)
        if marker:
            self.assertIn(marker,self.buffer)

    def test_real_check(self):
        self.run_action(1,"check",'module main;\nfn main(): i32 { return "bad"; }\n',1,b"error[")

    def test_real_build(self):
        self.run_action(2,"build","module main;\nfn main(): i32 { return 0; }\n")
        self.assertTrue((self.cwd / ".agni").is_dir())

    def test_real_test(self):
        self.run_action(3,"test",'module main;\ntest "menu_probe" {}\nfn main(): i32 { return 0; }\n',
                        0,b"menu_probe")

    def test_real_run(self):
        self.run_action(4,"run","module main;\nfn main(): i32 { return 42; }\n",42)

    def test_real_lint(self):
        self.run_action(5,"lint","module main;\nfn narrow(x:i32):u8 {return x as u8;}\n"
                        "fn main():i32 {if(narrow(7)==7){return 0;} return 1;}\n",0,b"W0925")

    def test_pipes_and_dumb_terminal(self):
        for args in ([], ["ui"], ["--help"], ["--version"]):
            run = subprocess.run([str(TOOL), *args], env=self.env, cwd=self.cwd,
                                 input=b"", capture_output=True, timeout=10)
            self.assertEqual(run.returncode, 0)
            self.assertNotIn(ENTER, run.stdout + run.stderr)
            self.assertIn(b"agni", run.stdout.lower())
        self.env["TERM"] = "dumb"
        self.launch()
        self.assertEqual(self.proc.wait(timeout=10), 0)
        self.assertNotIn(ENTER, self.expect(b"agni"))
        self.assertEqual(termios.tcgetattr(self.slave), self.original)


if __name__ == "__main__":
    unittest.main()
