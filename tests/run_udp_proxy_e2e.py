#!/usr/bin/env python3
"""Run GNS through the UDP fault proxy and check the faults happened.

    python3 tests/run_udp_proxy_e2e.py --binary build/online-gns-proxy-test

A green run means two things, and both are checked: every reliable
message arrived, and the proxy's own stats show datagrams were really
dropped in both directions. Either alone is a test of nothing.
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


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True)
    parser.add_argument("--seed", type=int, default=7)
    parser.add_argument("--drop-rate", type=float, default=0.15)
    parser.add_argument("--latency-ms", type=float, default=15)
    parser.add_argument("--jitter-ms", type=float, default=20)
    parser.add_argument("--duplicate-rate", type=float, default=0.05)
    parser.add_argument("--corrupt-rate", type=float, default=0.02)
    parser.add_argument("--messages", type=int, default=40)
    args = parser.parse_args()

    tmp = Path(tempfile.mkdtemp())
    ready, stats = tmp / "ready.json", tmp / "stats.json"
    server_port = free_port()
    proxy = subprocess.Popen(
        [sys.executable, str(ROOT / "tools" / "udp_fault_proxy.py"),
         "--target", f"127.0.0.1:{server_port}",
         "--seed", str(args.seed),
         "--drop-rate", str(args.drop_rate),
         "--latency-ms", str(args.latency_ms),
         "--jitter-ms", str(args.jitter_ms),
         "--duplicate-rate", str(args.duplicate_rate),
         "--corrupt-rate", str(args.corrupt_rate),
         "--ready-file", str(ready), "--stats-file", str(stats)])
    try:
        deadline = time.monotonic() + 5
        while not ready.exists():
            if time.monotonic() > deadline or proxy.poll() is not None:
                print("proxy did not start", file=sys.stderr)
                return 1
            time.sleep(0.01)
        proxy_port = json.loads(ready.read_text())["port"]
        result = subprocess.run(
            [args.binary, "--server-port", str(server_port),
             "--proxy-port", str(proxy_port),
             "--messages", str(args.messages)],
            timeout=60)
    finally:
        proxy.terminate()
        proxy.wait(timeout=5)

    observed = json.loads(stats.read_text())
    print(f"proxy stats: {json.dumps(observed)}")
    if result.returncode != 0:
        print("GNS did not get every reliable message through", file=sys.stderr)
        return 1
    for direction in ("up", "down"):
        if observed[direction]["dropped"] == 0:
            print(f"no datagrams dropped {direction}; this proved nothing",
                  file=sys.stderr)
            return 1
    print("udp proxy e2e: reliable traffic survived real datagram loss")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
