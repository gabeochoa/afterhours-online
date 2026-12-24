#!/usr/bin/env python3
"""The proxy itself, against a plain UDP echo server.

GNS through it is tests/run_udp_proxy_e2e.py; this proves the faults
are the faults asked for, so a green GNS run cannot mean a proxy that
quietly forwarded everything.
"""

from __future__ import annotations

import json
import socket
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CHECKS = 0


def check(condition: bool, what: str) -> None:
    global CHECKS
    CHECKS += 1
    if not condition:
        raise AssertionError(what)


class Echo:
    def __init__(self):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.settimeout(0.1)
        self.port = self.sock.getsockname()[1]
        self.stop = False
        self.seen = []
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()

    def run(self):
        while not self.stop:
            try:
                data, address = self.sock.recvfrom(65535)
            except TimeoutError:
                continue
            self.seen.append(data)
            self.sock.sendto(data, address)

    def close(self):
        self.stop = True
        self.thread.join()
        self.sock.close()


def run_proxy(echo: Echo, *faults: str):
    tmp = Path(tempfile.mkdtemp())
    ready, stats = tmp / "ready.json", tmp / "stats.json"
    process = subprocess.Popen(
        [sys.executable, str(ROOT / "tools" / "udp_fault_proxy.py"),
         "--target", f"127.0.0.1:{echo.port}", "--ready-file", str(ready),
         "--stats-file", str(stats), *faults],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    deadline = time.monotonic() + 5
    while not ready.exists():
        if time.monotonic() > deadline or process.poll() is not None:
            raise AssertionError(f"proxy did not start: {process.stdout.read()}")
        time.sleep(0.01)
    return process, json.loads(ready.read_text())["port"], stats


def finish(process, stats_path: Path) -> dict:
    process.terminate()
    process.wait(timeout=5)
    return json.loads(stats_path.read_text())


def exchange(port: int, payloads: list[bytes], wait: float = 0.6) -> list[bytes]:
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.settimeout(0.05)
    for payload in payloads:
        sock.sendto(payload, ("127.0.0.1", port))
    got = []
    deadline = time.monotonic() + wait
    while time.monotonic() < deadline:
        try:
            got.append(sock.recvfrom(65535)[0])
        except TimeoutError:
            pass
    sock.close()
    return got


def main() -> int:
    echo = Echo()
    try:
        process, port, stats = run_proxy(echo)
        check(exchange(port, [b"one", b"two"]) == [b"one", b"two"],
              "a clean proxy forwards both ways")
        result = finish(process, stats)
        check(result["up"]["forwarded"] == 2 and result["down"]["forwarded"] == 2,
              "and counts them")

        process, port, stats = run_proxy(echo, "--drop-rate", "1")
        check(exchange(port, [b"gone"] * 5, wait=0.3) == [],
              "total loss is total")
        result = finish(process, stats)
        check(result["up"]["dropped"] == 5, "dropped is counted, not inferred")

        process, port, stats = run_proxy(echo, "--duplicate-rate", "1",
                                         "--drop-rate-down", "0")
        got = exchange(port, [b"twice"])
        check(len(got) >= 2, "duplication duplicates")
        finish(process, stats)

        process, port, stats = run_proxy(echo, "--latency-ms", "250")
        started = time.monotonic()
        got = exchange(port, [b"slow"], wait=1.5)
        elapsed = time.monotonic() - started
        check(got == [b"slow"] and elapsed >= 0.45,
              "latency applies in both directions")
        finish(process, stats)

        # Same seed, same loss pattern: a failing run can be replayed.
        patterns = []
        for _ in range(2):
            process, port, stats = run_proxy(
                echo, "--seed", "42", "--drop-rate-up", "0.5",
                "--drop-rate-down", "0")
            got = exchange(port, [f"m{i}".encode() for i in range(30)])
            patterns.append(sorted(got))
            result = finish(process, stats)
            check(0 < result["up"]["dropped"] < 30, "partial loss is partial")
        check(patterns[0] == patterns[1], "a seed replays the same network")

        process, port, stats = run_proxy(echo, "--corrupt-rate", "1",
                                         "--drop-rate-down", "0")
        echo.seen.clear()
        exchange(port, [b"0123456789"], wait=0.3)
        check(echo.seen and echo.seen[0] != b"0123456789" and
              len(echo.seen[0]) == 10,
              "corruption flips a bit, it does not resize the datagram")
        finish(process, stats)

        process, port, stats = run_proxy(echo, "--block-after-seconds", "0.4")
        check(exchange(port, [b"early"], wait=0.25) == [b"early"],
              "clean before the wall")
        time.sleep(0.3)
        check(exchange(port, [b"late"], wait=0.3) == [],
              "and a firewall after it")
        result = finish(process, stats)
        check(result["up"]["forwarded"] >= 1 and result["up"]["dropped"] >= 1,
              "both halves are in the stats")
    finally:
        echo.close()
    print(f"udp_fault_proxy tests passed ({CHECKS} checks)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
