"""Identical HTTP redirect cases for blocking, async and explicit-context clients."""
from contextlib import ExitStack, contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import socket
import subprocess
from threading import Thread
from time import sleep


class Origin(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def handle_request(self):
        length = int(self.headers.get("Content-Length", "0"))
        data = self.rfile.read(length)
        # Only comparisons escape the server. Never print received credentials.
        names = ("Authorization", "Proxy-Authorization", "Cookie", "X-Api-Key",
                 "X-Amz-Security-Token", "Set-Cookie")
        auth = tuple(self.headers.get_all(k) for k in names)
        intact = auth == (["Bearer fixture-marker"], ["fixture-proxy"], ["fixture=1"],
                          ["fixture-api", "fixture-alt"], ["fixture-session"], ["fixture-cookie"])
        absent = all(v is None for v in auth)
        form = (self.command, data == b"marker-body", length, self.headers.get("Content-Type"))
        self.server.seen.append((self.path, intact, absent, form))
        if self.path.startswith("/wait"):
            sleep(0.29)
        redirect = self.server.routes.get(self.path)
        if redirect is None:
            self.send_response(200)
            self.send_header("Content-Length", "2")
            self.end_headers()
            try:
                self.wfile.write(b"ok")
            except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
                if self.path != "/wait-final":
                    raise
        else:
            self.send_response(redirect[0])
            self.send_header("Location", redirect[1])
            self.send_header("Content-Length", "0")
            self.end_headers()

    do_GET = handle_request
    do_POST = handle_request


class IPv6Server(ThreadingHTTPServer):
    address_family = socket.AF_INET6


@contextmanager
def origin(v6=False):
    server_type, address = (IPv6Server, "::1") if v6 else (ThreadingHTTPServer, "127.0.0.1")
    with server_type((address, 0), Origin) as server:
        server.routes = {}
        server.seen = []
        thread = Thread(target=server.serve_forever, args=(0.02,), daemon=True)
        thread.start()
        try:
            yield server
        finally:
            server.shutdown()
            thread.join(timeout=3)


def exercise(exe):
    failures = []
    count = 0
    with ExitStack() as stack:
        a, b = (stack.enter_context(origin()) for _ in range(2))
        v6 = stack.enter_context(origin(True))
        first = f"http://127.0.0.1:{a.server_port}"
        second = f"//127.0.0.1:{b.server_port}"
        ipv6 = f"http://[::1]:{v6.server_port}"
        v6.routes["/ip"] = (307, f"//[0:0:0:0:0:0:0:1]:{v6.server_port}/target#gone")
        a.routes.update({
            "/relative": (307, "../here/./end?ok#discard"),
            "/absolute": (307, first + "/a/../end#discard"),
            "/query?a": (307, "?b#discard"),
            "/cross": (307, second + "/return"),
            "/loop": (307, "#fragment"),
            "/empty": (302, ""),
            "/bad": (302, "//127.0.0.1:/x"),
            "/user": (302, "//@127.0.0.1/x"),
            "/unsupported": (302, "ftp://127.0.0.1/x"),
            "/wait": (307, "/wait-final"),
        })
        b.routes["/return"] = (307, first + "/end")
        post = ("POST", True, 11, "text/plain")
        get = ("GET", False, 0, None)
        def same(path, form=post):
            return (path, True, False, form)

        def stripped(path):
            return (path, False, True, post)

        for mode in ("sync", "async", "ctx"):
            def case(url, code, expected_a, expected_b=None, policy="follow"):
                nonlocal count
                a.seen.clear()
                b.seen.clear()
                r = subprocess.run([str(exe), mode, url, policy], capture_output=True, timeout=12)
                count += 1
                if (r.returncode, a.seen, b.seen) != (code, expected_a, expected_b or []):
                    failures.append((mode, count, code, r.returncode, list(a.seen), list(b.seen)))

            for code in (301, 302, 303, 307, 308):
                path = f"/code-{code}"
                a.routes[path] = (code, "/end")
                case(first + path, 0, [same(path), same("/end", get if code < 307 else post)])
            for path, final in (("/relative", "/here/end?ok"), ("/absolute", "/end"),
                                ("/query?a", "/query?b"), ("/%2F%20?a%2F#x", None)):
                expected = [same(path.split("#")[0])]
                if final:
                    expected.append(same(final))
                case(first + path, 0, expected, policy="same")
            v6.seen.clear()
            case(ipv6 + "/ip", 0, [], policy="same")
            if v6.seen != [same("/ip"), same("/target")]:
                failures.append((mode, "IPv6 origin", list(v6.seen)))
            case(first + "/cross", 0, [same("/cross"), stripped("/end")], [stripped("/return")])
            case(first + "/cross", 10, [same("/cross")], policy="same")
            case(first + "/loop", 10, [same("/loop")] * 4)
            case(first + "/empty", 11, [same("/empty")])
            for rejected in ("/bad", "/user", "/unsupported"):
                case(first + rejected, 11, [same(rejected)])
            for bad in ("http://127.0.0.1:0/", "http://127.0.0.1:/", "ftp://127.0.0.1/",
                        "http://@127.0.0.1/", first + "/space here", first + "/x\tz"):
                case(bad, 11, [])
            case(first + "/wait", 12, [same("/wait"), same("/wait-final")], policy="deadline")
    if failures:
        raise AssertionError(f"{len(failures)}/{count} redirect cases failed: {failures!r}")
    return count
