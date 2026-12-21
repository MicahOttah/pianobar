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
BYTES_PER_SECOND = 44100 * 2 * 2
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
        if mode.startswith("gate"):
            gate = self.server.gates[mode]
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
            if mode.startswith("gate"):
                self.wfile.write(body[:third])
                self.wfile.flush()
                gate.wait(20)
                self.wfile.write(body[third:])
            elif mode == "slow":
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
                 "-c:a", "aac", "-b:a", "64k",
                 # decodes to random noise, which cannot be compared
                 "-aac_pns", "0", *flags, str(tmp / name)],
                check=True,
            )
            files[name] = (tmp / name).read_bytes()
        for name, options in (
            ("mono.m4a", ["-ac", "1", "-c:a", "aac", "-b:a", "48k"]),
            ("song.mp3", ["-c:a", "libmp3lame", "-b:a", "128k"]),
        ):
            subprocess.run(
                ["ffmpeg", "-v", "error", "-i", str(tmp / "start.m4a"), *options,
                 str(tmp / name)],
                check=True,
            )
            files[name] = (tmp / name).read_bytes()
        # Pandora sometimes sends AAC as MP3
        files["mp4.mp3"] = files["start.m4a"]
        subprocess.run(
            ["ffmpeg", "-v", "error", "-i", str(tmp / "start.m4a"), "-c", "copy",
             "-f", "adts", "-write_id3v2", "1", "-metadata", "title=Song",
             str(tmp / "aac.mp3")],
            check=True,
        )
        files["aac.mp3"] = (tmp / "aac.mp3").read_bytes()
        assert files["aac.mp3"].startswith(b"ID3")
        assert files["start.m4a"].index(b"moov") < files["start.m4a"].index(b"mdat")
        assert files["end.m4a"].index(b"moov") > files["end.m4a"].index(b"mdat")
        cls.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        cls.server.daemon_threads = True
        cls.server.block_on_close = False
        cls.server.files = files
        cls.server.requests = {}
        cls.server.gates = {}
        cls.server.count_lock = threading.Lock()
        threading.Thread(target=cls.server.serve_forever, daemon=True).start()
        # every scenario has its own server mode, so run all of them at once
        jobs = {
            "normal": ("normal/start.m4a",),
            "end": ("endindex/end.m4a",),
            "mono": ("mono/mono.m4a",),
            "mp3": ("mp3/song.mp3",),
            "mp4asmp3": ("mp4asmp3/mp4.mp3",),
            "aacasmp3": ("aacasmp3/aac.mp3",),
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
            "pcm": bytes(pcm),
            "md5": hashlib.md5(pcm).hexdigest(),
            "exit": proc.returncode,
            "out": out,
        }
        if os.environ.get("VERBOSE"):
            print(name, {k: v for k, v in result.items() if k not in ("out", "pcm")})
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

    def test_format(self):
        for name, expected, channels in (
            ("normal", r"AAC, \d+ kbps, 44\.1 kHz, stereo", 2),
            ("mono", r"AAC, \d+ kbps, 44\.1 kHz, mono", 1),
            ("mp3", r"MP3, 128 kbps, 44\.1 kHz, stereo", 2),
            ("mp4asmp3", r"AAC, \d+ kbps, 44\.1 kHz, stereo", 2),
            ("aacasmp3", r"AAC, \d+ kbps, 44\.1 kHz, stereo", 2),
        ):
            result = self.results[name]
            self.assertEqual((result["exit"], result["code"]), (0, OK), result["out"])
            self.assertRegex(result["out"], rf"(?m)^format={expected}$")
            seconds = result["bytes"] / (44100 * 2 * channels)
            self.assertAlmostEqual(seconds, SONG_SECONDS, delta=0.2)
        self.assertRegex(self.results["missing"]["out"], r"(?m)^format=$")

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


    # -- seeking ---------------------------------------------------------

    def live(self, mode):
        player = LivePlayer(self, mode)
        self.addCleanup(player.close)
        return player

    def check_tail(self, pcm, position):
        """pcm must be the song from position to its very end."""
        self.assertAlmostEqual(
            len(pcm) / BYTES_PER_SECOND, SONG_SECONDS - position, delta=0.1
        )
        # the decoder needs a moment to be in sync with the reference again
        size = int((SONG_SECONDS - position - 0.2) * 44100) * 4
        self.assertEqual(
            hashlib.md5(pcm[-size:]).hexdigest(),
            hashlib.md5(self.results["normal"]["pcm"][-size:]).hexdigest(),
        )

    def test_seek_forward_and_back(self):
        player = self.live("seekboth")
        player.read(2)
        self.assertEqual(player.command("seek 40"), "seek=1")
        player.settle()
        player.read(3)
        self.assertIn(player.time()[0], (42, 43))
        player.command("seek 10")
        player.settle()
        self.check_tail(player.rest(), 10)
        self.assertEqual(self.server.requests["seekboth"], 1)

    def test_seek_relative_accumulates(self):
        player = self.live("seekrel")
        player.read(2)
        for _ in range(3):
            player.command("skip 10")
        player.settle()
        position = player.time()[0]
        self.assertIn(position, (31, 32, 33))
        player.command("skip -100")
        player.settle()
        self.assertEqual(player.time()[0], 0)

    def test_seek_back_when_download_and_decoder_are_done(self):
        player = self.live("seekend")
        player.read(58)
        player.command("seek 30")
        player.settle()
        self.check_tail(player.rest(), 30)

    def test_seek_commands(self):
        player = self.live("seekkeys")
        player.read(1)
        # nothing is played after pausing, so positions are exact
        player.command("pause 1")
        player.settle()
        for keys, position in (
            ("@50", 50), ("@0:20", 20), (">", 30), ("<", 20), ("@", 20),
            ("@1:2:3x", 59), ("<", 49), ("@:", 49),
        ):
            player.command(f"keys {keys}")
            self.assertEqual(player.time()[0], position, keys)
        player.command("pause 0")
        self.check_tail(player.rest(), 49)

    def test_seek_beyond_end(self):
        player = self.live("seekbeyond")
        player.read(1)
        player.command("seek 1000")
        player.settle()
        # settle() may have dropped some of the last second already
        pcm = player.rest()
        self.assertGreater(len(pcm), BYTES_PER_SECOND // 2)
        self.assertLess(len(pcm), BYTES_PER_SECOND * 1.1)
        size = BYTES_PER_SECOND // 2
        self.assertEqual(pcm[-size:], self.results["normal"]["pcm"][-size:])

    def test_seek_waits_for_download(self):
        player = self.live("gatewait")
        player.read(2)
        played, duration, buffered = player.time()
        self.assertEqual(duration, SONG_SECONDS)
        self.assertGreater(buffered, played)
        self.assertLess(buffered, 25)
        player.command("seek 40")
        player.settle()
        # at most the audio frame that was being written
        self.assertLess(len(player.read(1, timeout=0.2)), 16384)
        self.assertEqual(player.read(1, timeout=0.5), b"")
        played, _, buffered = player.time()
        self.assertEqual(played, 40)
        self.assertLessEqual(buffered, played)
        player.gate.set()
        self.check_tail(player.rest(), 40)
        self.assertEqual(self.server.requests["gatewait"], 1)

    def test_latest_seek_wins_while_waiting(self):
        player = self.live("gatelatest")
        player.read(2)
        for position in (50, 40, 5):
            player.command(f"seek {position}")
            player.settle()
        # available already
        self.assertEqual(len(player.read(2)), 2 * BYTES_PER_SECOND)
        self.assertGreater(player.time()[2], player.time()[0])
        player.gate.set()

    def test_skip_song_while_waiting(self):
        player = self.live("gatequit")
        player.read(2)
        player.command("seek 40")
        player.settle()
        player.send("quit")
        player.rest()
        self.assertLess(player.seconds, 0.5)
        self.assertEqual(player.code, OK)

    def test_seek_while_paused(self):
        player = self.live("seekpause")
        player.read(2)
        player.command("pause 1")
        player.settle()
        player.command("seek 30")
        player.settle()
        self.assertEqual(player.read(1, timeout=0.3), b"")
        self.assertEqual(player.time()[0], 30)
        player.command("pause 0")
        self.check_tail(player.rest(), 30)

    def test_volume_is_kept(self):
        player = self.live("seekvolume")
        player.read(1)
        player.command("volume -100")
        player.command("seek 30")
        player.settle()
        self.assertEqual(max(player.read(2)[-1000:]), 0)

    def test_many_seeks(self):
        """Try to provoke deadlocks, especially close to the end."""
        player = self.live("seekmany")
        player.read(1)
        for i in range(300):
            player.command(f"seek {(i * 37) % 61}")
            if i % 3 == 0:
                player.read(0.5, timeout=0.05)
        player.command("seek 59")
        player.settle()
        player.rest()
        self.assertEqual(player.code, OK)


class LivePlayer:
    """Player controlled by commands. Audio is only played when reading it."""

    def __init__(self, test, mode):
        self.test = test
        server = test.server
        self.gate = server.gates.setdefault(mode, threading.Event())
        pipe = Path(test.tmp.name) / f"{mode}.pipe"
        os.mkfifo(pipe)
        self.fd = os.open(pipe, os.O_RDONLY | os.O_NONBLOCK)
        env = {**os.environ, "XDG_CONFIG_HOME": test.tmp.name, "no_proxy": "*"}
        self.proc = subprocess.Popen(
            [BINARY, f"http://127.0.0.1:{server.server_address[1]}/{mode}/start.m4a",
             str(pipe), "stdin"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=env, text=True,
        )
        self.code = self.seconds = None

    def close(self):
        self.gate.set()
        if self.proc.poll() is None:
            self.proc.kill()
        self.proc.communicate()
        os.close(self.fd)

    def send(self, line):
        self.proc.stdin.write(line + "\n")
        self.proc.stdin.flush()

    def command(self, line):
        self.send(line)
        while True:
            reply = self.proc.stdout.readline()
            if not reply or re.match(r"(seek|skip|paused|volume|time|keys)=", reply):
                return reply.strip()

    def time(self):
        return tuple(map(int, self.command("time")[5:].split("/")))

    def read(self, seconds, timeout=10):
        """Read audio, returns less if there is none for timeout seconds."""
        want = int(seconds * 44100) * 4
        data = bytearray()
        last = time.monotonic()
        while len(data) < want and time.monotonic() - last < timeout:
            try:
                chunk = os.read(self.fd, min(want - len(data), 1 << 16))
            except BlockingIOError:
                chunk = b""
            if chunk:
                data += chunk
                last = time.monotonic()
            else:
                if self.proc.poll() is not None:
                    break
                time.sleep(0.002)
        return bytes(data)

    def settle(self):
        """Drop audio from before the last command, which is still in the pipe
        or blocked writing to it."""
        time.sleep(0.15)
        try:
            pending = 1 << 16
            while pending > 0:
                pending -= len(os.read(self.fd, pending)) or pending
        except BlockingIOError:
            pass

    def rest(self):
        """Play until the end."""
        self.proc.stdin.close()
        data = self.read(SONG_SECONDS * 2)
        out = self.proc.stdout.read()
        self.proc.wait(5)
        self.proc.stdin = None
        match = re.search(r"result=(\d+) seconds=([\d.]+)", out)
        self.code, self.seconds = int(match[1]), float(match[2])
        return data


if __name__ == "__main__":
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        BINARY = os.path.abspath(sys.argv.pop(1))
    unittest.main()
