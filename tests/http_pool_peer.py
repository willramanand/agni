"""Check retry, timeout and size behavior against a real local peer."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import subprocess
from threading import Thread


class Peer(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *_):
        pass

    def do_GET(self):
        data = self.rfile.read(int(self.headers.get("Content-Length", "0")))
        if self.server.mode == "host":
            self.server.override = (self.headers.get_all("Host"), self.headers.get_all("Content-Length"))
        seen = self.server.seen
        seen.append((self.command, data, self.client_address[1]))
        if self.server.mode in ("get", "post") and len(seen) == 2:
            # The complete request has been received. Close before sending a response.
            self.close_connection = True
            return
        if self.server.mode == "zero-read":
            # A client that expires must close the connection while the peer is silent.
            # Release a valid response before the overall timeout for an unbounded read.
            self.connection.settimeout(2)
            try:
                if not self.connection.recv(1):
                    self.close_connection = True
                    return
            except TimeoutError:
                pass
            except (ConnectionResetError, ConnectionAbortedError):
                self.close_connection = True
                return
        body = self.server.body
        self.send_response_only(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)
        if self.server.mode in ("header-over", "empty-body"):
            self.close_connection = True

    do_POST = do_GET


def exercise(exe):
    count = 0
    failures = []
    for api in ("sync", "async", "ctx"):
        for mode, body, allowed in (("get", b"OK", (0,)), ("post", b"OK", (2, 3)),
                                    ("host", b"OK", (0,)), ("zero", b"OK", (4,)), ("body", b"OK", (0,)),
                                    ("body", b"OK!", (5,)),
                                    ("header-exact", b"OK", (0,)), ("header-over", b"OK", (6,)),
                                    ("empty-body", b"", (0,)), ("empty-body", b"!", (5,)),
                                    ("zero-connect", b"OK", (4,)), ("zero-read", b"OK", (4,)),
                                    ("cancelled", b"OK", (8,)), ("expired", b"OK", (4,))):
            if api == "async" and mode in ("cancelled", "expired"):
                continue
            with ThreadingHTTPServer(("127.0.0.1", 0), Peer) as server:
                server.seen = []
                server.mode, server.body = mode, body
                worker = Thread(target=server.serve_forever, args=(0.02,), daemon=True)
                worker.start()
                try:
                    url = f"http://127.0.0.1:{server.server_port}/operation"
                    child = subprocess.run([exe, api, url, mode], capture_output=True, timeout=25)
                finally:
                    server.shutdown()
                    worker.join(timeout=3)
                seen = server.seen
                calls = [(method, data) for method, data, _ in seen]
                expected = [("GET", b"")]
                reuse = True
                if mode in ("get", "post"):
                    expected += [("POST", b"once")] if mode == "post" else [("GET", b"")] * 2
                    reuse = len(seen) >= 2 and seen[0][2] == seen[1][2]
                    if mode == "get":
                        reuse = reuse and len(seen) == 3 and seen[2][2] != seen[1][2]
                elif mode == "host":
                    expected = [("POST", b"once")]
                    if getattr(server, "override", None) != (["service.test"], ["4"]):
                        failures.append((api, mode, "wrong Host or Content-Length"))
                elif mode in ("zero", "zero-connect", "cancelled", "expired"):
                    expected = []
                if child.returncode not in allowed or calls != expected or not reuse:
                    failures.append((api, mode, len(body), child.returncode, calls, reuse))
                count += 1
    if failures:
        raise AssertionError(failures)
    return count


if __name__ == "__main__":
    import sys
    print(exercise(sys.argv[1]))
