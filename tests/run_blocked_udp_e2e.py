#!/usr/bin/env python3
"""Four firewall shapes; all clients unreachable, proxy stats checked."""

import argparse
import json
import subprocess
import sys
import tempfile
import time
from pathlib import Path

from proxy_harness import free_port, start_proxy

SHAPES = {
    "blocked": ["--drop-rate", "1"],
    "up": ["--drop-rate-up", "1", "--drop-rate-down", "0"],
    "down": ["--drop-rate-up", "0", "--drop-rate-down", "1"],
    "mid": ["--block-after-seconds", "2"],
}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True)
    args = parser.parse_args()

    temporary = tempfile.TemporaryDirectory()
    tmp = Path(temporary.name)
    server_port = free_port()
    proxies = {}
    try:
        arguments = [args.binary, "--server-port", str(server_port)]
        for name, faults in SHAPES.items():
            try:
                process, port, stats = start_proxy(server_port, tmp, name, faults)
            except RuntimeError as error:
                print(error, file=sys.stderr)
                return 1
            proxies[name] = (process, stats)
            arguments += [f"--{name}", str(port)]
        started = time.monotonic()
        result = subprocess.run(arguments, timeout=60)
        print(f"blocked e2e took {time.monotonic() - started:.1f}s")
    finally:
        for process, _ in proxies.values():
            process.stdin.close()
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
