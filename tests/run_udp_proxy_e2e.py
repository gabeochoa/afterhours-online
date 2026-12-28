#!/usr/bin/env python3
"""GNS through the fault proxy; checks delivery and that drops happened."""

import argparse
import json
import subprocess
import sys
import tempfile
from pathlib import Path

from proxy_harness import finish, free_port, start_proxy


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
    server_port = free_port()
    faults = [item for name in ("seed", "drop_rate", "latency_ms", "jitter_ms",
                                "duplicate_rate", "corrupt_rate")
              for item in (f"--{name.replace('_', '-')}", str(getattr(args, name)))]
    temporary = tempfile.TemporaryDirectory()
    tmp = Path(temporary.name)
    try:
        proxy, proxy_port, stats = start_proxy(
            server_port, tmp, faults=faults)
    except RuntimeError as error:
        print(error, file=sys.stderr)
        return 1
    try:
        result = subprocess.run(
            [args.binary, "--server-port", str(server_port),
             "--proxy-port", str(proxy_port),
             "--messages", str(args.messages)], timeout=60)
    finally:
        observed = finish(proxy, stats)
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
