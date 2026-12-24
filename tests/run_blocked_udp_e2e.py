#!/usr/bin/env python3
"""Firewall shapes through the UDP fault proxy, checked both ways.

    python3 tests/run_blocked_udp_e2e.py --binary build/online-gns-blocked

Four proxies (blocked, up-only, down-only, blocked mid-connection)
and one GNS binary whose four clients must all end unreachable. The
proxy stats are checked too: a down-only run whose server never sent
anything would prove the up-only case twice.
"""

from __future__ import annotations

import argparse
import json
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

SHAPES = {
    "blocked": ["--drop-rate", "1"],
    "up": ["--drop-rate-up", "1", "--drop-rate-down", "0"],
    "down": ["--drop-rate-up", "0", "--drop-rate-down", "1"],
    # Clean long enough to connect and echo, then the wall.
    "mid": ["--block-after-seconds", "2"],
}


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True)
    args = parser.parse_args()

    tmp = Path(tempfile.mkdtemp())
    server_port = free_port()
    proxies = {}
    try:
        arguments = [args.binary, "--server-port", str(server_port)]
        for name, faults in SHAPES.items():
            ready, stats = tmp / f"{name}.json", tmp / f"{name}-stats.json"
            process = subprocess.Popen(
                [sys.executable, str(ROOT / "tools" / "udp_fault_proxy.py"),
                 "--target", f"127.0.0.1:{server_port}",
                 "--ready-file", str(ready), "--stats-file", str(stats),
                 *faults])
            deadline = time.monotonic() + 5
            while not ready.exists():
                if time.monotonic() > deadline or process.poll() is not None:
                    print(f"{name} proxy did not start", file=sys.stderr)
                    return 1
                time.sleep(0.01)
            proxies[name] = (process, stats)
            arguments += [f"--{name}",
                          str(json.loads(ready.read_text())["port"])]
        started = time.monotonic()
        result = subprocess.run(arguments, timeout=60)
        print(f"blocked e2e took {time.monotonic() - started:.1f}s")
    finally:
        for process, _ in proxies.values():
            process.terminate()
        for process, _ in proxies.values():
            process.wait(timeout=5)

    if result.returncode != 0:
        print("a firewall shape did not end unreachable", file=sys.stderr)
        return 1
    observed = {name: json.loads(stats.read_text())
                for name, (_, stats) in proxies.items()}
    for name, stats in observed.items():
        print(f"{name}: {json.dumps(stats)}")
    problems = []
    if observed["blocked"]["up"]["dropped"] == 0:
        problems.append("blocked proxy dropped nothing")
    if observed["up"]["up"]["forwarded"] != 0:
        problems.append("up-blocked proxy forwarded client datagrams")
    if observed["down"]["up"]["forwarded"] == 0:
        problems.append("down-blocked server never saw the client")
    if observed["down"]["down"]["dropped"] == 0:
        problems.append("down-blocked server never answered")
    if observed["mid"]["up"]["forwarded"] == 0:
        problems.append("mid proxy was never clean")
    if observed["mid"]["up"]["dropped"] == 0:
        problems.append("mid proxy never became a wall")
    if problems:
        print("; ".join(problems), file=sys.stderr)
        return 1
    print("blocked udp e2e: every shape was the shape asked for")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
