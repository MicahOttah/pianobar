#!/usr/bin/env python3
"""Run the player against a local, misbehaving HTTP server.

Requires ffmpeg (the program) to create the test song. The binary to test can
be passed as first argument, the default is ./player_test next to this file.
"""

import hashlib
import os
import re
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from concurrent.futures import ThreadPoolExecutor
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

HERE = Path(__file__).resolve().parent
BINARY = str(HERE / "player_test")
SONG_SECONDS = 60
OK, SOFTFAIL = 0, 2


class Handler(BaseHTTPRequestHandler):
    """The first path component is the mode, the second one the file."""

    def log_message(self, *args):
        pass

    def do_GET(self):
        _, mode, name = self.path.split("/")
        data = self.server.files[name]
        with self.server.count_lock:
            self.server.requests[mode] = self.server.requests.get(mode, 0) + 1
            number = self.server.requests[mode]
        if mode == "missing":
            self.send_error(404)
            return
        if mode == "hang":
            time.sleep(8)
            return

        start = 0
        header = self.headers.get("Range")
        if header and mode != "droprestart":
            start = int(re.match(r"bytes=(\d+)-", header)[1])
        body = data[start:]
        self.send_response(206 if start else 200)
        if start:
            self.send_header(
                "Content-Range", f"bytes {start}-{len(data) - 1}/{len(data)}"
            )
        if mode != "nolength":
            self.send_header("Content-Length", str(len(body)))
        self.end_headers()

        third = len(data) // 3
        if mode == "drop":
            body = body[:third + 1]
        elif mode == "droprestart":
            body = body[: third * number + 1]
        elif mode == "dead":
            body = body[:third] if number == 1 else b""
        elif mode == "stall":
            body = body[:third]
        try:
            if mode == "slow":
                step = len(data) // 20
                for pos in range(0, len(body), step):
                    self.wfile.write(body[pos : pos + step])
                    time.sleep(0.1)
            else:
                self.wfile.write(body)
            if mode == "stall":
                self.wfile.flush()
                time.sleep(8)
        except (BrokenPipeError, ConnectionResetError):
            pass


class PlayerTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(dir=os.environ.get("TEST_TMP", HERE))
        tmp = Path(cls.tmp.name)
        files = {}
        for name, flags in (
            ("start.m4a", ["-movflags", "+faststart"]),
            ("end.m4a", []),
        ):
            subprocess.run(
                ["ffmpeg", "-v", "error", "-f", "lavfi", "-i",
                 f"aevalsrc=0.3*sin(2*PI*t*(200+5*t))|0.3*sin(2*PI*t*300):d={SONG_SECONDS}",
                 "-c:a", "aac", "-b:a", "64k", *flags, str(tmp / name)],
                check=True,
            )
            files[name] = (tmp / name).read_bytes()
        assert files["start.m4a"].index(b"moov") < files["start.m4a"].index(b"mdat")
        assert files["end.m4a"].index(b"moov") > files["end.m4a"].index(b"mdat")
        cls.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        cls.server.daemon_threads = True
        cls.server.block_on_close = False
        cls.server.files = files
        cls.server.requests = {}
        cls.server.count_lock = threading.Lock()
        threading.Thread(target=cls.server.serve_forever, daemon=True).start()
        # every scenario has its own server mode, so run all of them at once
        jobs = {
            "normal": ("normal/start.m4a",),
            "end": ("endindex/end.m4a",),
            "slow": ("slow/start.m4a",),
            "nolength": ("nolength/start.m4a",),
            "drop": ("drop/start.m4a",),
            "droprestart": ("droprestart/start.m4a",),
            "dead": ("dead/start.m4a",),
            "missing": ("missing/start.m4a",),
            "hangquit": ("hang/start.m4a", "quit", "700"),
            "stallquit": ("stall/start.m4a", "quit", "700"),
            "stallintr": ("stall/start.m4a", "interrupt", "700"),
        }
        with ThreadPoolExecutor(4) as pool:
            futures = {k: pool.submit(cls.play, k, *v) for k, v in jobs.items()}
            cls.results = {k: f.result() for k, f in futures.items()}

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()
        cls.server.server_close()
        cls.tmp.cleanup()

    @classmethod
    def play(cls, name, path, *args):
        pipe = Path(cls.tmp.name) / f"{name}.pipe"
        os.mkfifo(pipe)
        url = f"http://127.0.0.1:{cls.server.server_address[1]}/{path}"
        # keeps the pipe readable, even if the player never opens it
        fd = os.open(pipe, os.O_RDONLY | os.O_NONBLOCK)
        env = {**os.environ, "XDG_CONFIG_HOME": cls.tmp.name, "no_proxy": "*"}
        proc = subprocess.Popen(
            [BINARY, url, str(pipe), *args],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env,
        )
        pcm = bytearray()
        started = time.monotonic()
        first = None
        while True:
            running = proc.poll() is None
            try:
                chunk = os.read(fd, 1 << 16)
            except BlockingIOError:
                chunk = b""
            if chunk:
                first = first or time.monotonic() - started
                pcm += chunk
            elif not running:
                break
            else:
                time.sleep(0.002)
            if time.monotonic() - started > 30:
                proc.kill()
                break
        os.close(fd)
        out = proc.communicate()[0].decode(errors="replace")
        match = re.search(r"result=(\d+) seconds=([\d.]+)", out)
        result = {
            "code": int(match[1]) if match else None,
            "seconds": float(match[2]) if match else None,
            "first": first,
            "bytes": len(pcm),
            "md5": hashlib.md5(pcm).hexdigest(),
            "exit": proc.returncode,
            "out": out,
        }
        if os.environ.get("VERBOSE"):
            print(name, {k: v for k, v in result.items() if k != "out"})
        return result

    def check_complete(self, name):
        result = self.results[name]
        self.assertEqual(result["exit"], 0, result["out"])
        self.assertEqual(result["code"], OK, result["out"])
        self.assertEqual(result["md5"], self.results["normal"]["md5"], result["out"])

    def test_normal(self):
        self.check_complete("normal")
        seconds = self.results["normal"]["bytes"] / (44100 * 2 * 2)
        self.assertAlmostEqual(seconds, SONG_SECONDS, delta=0.2)
        self.assertEqual(self.server.requests["normal"], 1)

    def test_index_at_end(self):
        self.check_complete("end")
        self.assertEqual(self.server.requests["endindex"], 1)

    def test_plays_while_downloading(self):
        self.check_complete("slow")
        # the download takes about two seconds
        self.assertGreater(self.results["slow"]["seconds"], 1.5)
        self.assertLess(self.results["slow"]["first"], 1.0)

    def test_unknown_length(self):
        self.check_complete("nolength")
        self.assertEqual(self.server.requests["nolength"], 1)

    def test_dropped_connection_resumes(self):
        self.check_complete("drop")

    def test_dropped_connection_without_range_support(self):
        self.check_complete("droprestart")

    def test_server_gone_plays_what_is_there(self):
        result = self.results["dead"]
        self.assertEqual(result["exit"], 0, result["out"])
        self.assertGreater(result["bytes"], self.results["normal"]["bytes"] // 5)
        self.assertLess(result["bytes"], self.results["normal"]["bytes"] // 2)

    def test_missing_file(self):
        self.assertEqual(self.results["missing"]["code"], SOFTFAIL)
        self.assertIn("404", self.results["missing"]["out"])

    def test_skip_while_connecting(self):
        result = self.results["hangquit"]
        self.assertEqual(result["code"], OK, result["out"])
        self.assertLess(result["seconds"], 0.5)
        self.assertNotIn("Unable to open", result["out"])

    def test_skip_while_stalled(self):
        result = self.results["stallquit"]
        self.assertEqual(result["code"], OK, result["out"])
        self.assertLess(result["seconds"], 0.5)

    def test_interrupt_while_stalled(self):
        result = self.results["stallintr"]
        self.assertEqual(result["code"], OK, result["out"])
        self.assertLess(result["seconds"], 0.5)


if __name__ == "__main__":
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        BINARY = os.path.abspath(sys.argv.pop(1))
    unittest.main()
