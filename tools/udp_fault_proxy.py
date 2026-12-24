#!/usr/bin/env python3
"""UDP fault proxy: seeded loss/delay/jitter/dup/corruption, stats on exit.

    python3 tools/udp_fault_proxy.py --target 127.0.0.1:7777 --drop-rate 0.15
"""

import argparse
import heapq
import json
import random
import selectors
import signal
import socket
import sys
import time
from pathlib import Path


def parse_address(text: str) -> tuple[str, int]:
    host, sep, port = text.rpartition(":")
    if not sep or not host:
        raise argparse.ArgumentTypeError(f"expected host:port, got {text!r}")
    return host.strip("[]"), int(port)


class Direction:
    def __init__(self, name: str, seed: int, args: argparse.Namespace):
        self.name = name
        self.rng = random.Random(seed)
        self.args = args
        self.seen = 0
        self.dropped = 0
        self.duplicated = 0
        self.corrupted = 0
        self.forwarded = 0
        self.started = time.monotonic()

    @property
    def drop_rate(self) -> float:
        specific = self.args.drop_rate_up if self.name == "up" else self.args.drop_rate_down
        return self.args.drop_rate if specific is None else specific

    def transform(self, data: bytes) -> list[tuple[float, bytes]]:
        self.seen += 1
        # A firewall that arrives mid-match: clean until the deadline,
        # then nothing, in whichever directions this proxy carries.
        blocked = (self.args.block_after_seconds > 0 and
                   time.monotonic() - self.started >=
                   self.args.block_after_seconds)
        if blocked or self.seen <= self.args.drop_first or self.rng.random() < self.drop_rate:
            self.dropped += 1
            return []
        if data and self.rng.random() < self.args.corrupt_rate:
            mutated = bytearray(data)
            at = self.rng.randrange(len(mutated))
            mutated[at] ^= 1 << self.rng.randrange(8)
            data = bytes(mutated)
            self.corrupted += 1
        delay = self.args.latency_ms / 1000.0
        if self.args.jitter_ms:
            delay += self.rng.uniform(0, self.args.jitter_ms / 1000.0)
        out = [(delay, data)]
        if self.rng.random() < self.args.duplicate_rate:
            self.duplicated += 1
            out.append((delay, data))
        self.forwarded += len(out)
        return out

    def stats(self) -> dict:
        return {
            "seen": self.seen,
            "dropped": self.dropped,
            "duplicated": self.duplicated,
            "corrupted": self.corrupted,
            "forwarded": self.forwarded,
        }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--listen", type=parse_address, default=("127.0.0.1", 0))
    parser.add_argument("--target", type=parse_address, required=True)
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--drop-rate", type=float, default=0.0)
    parser.add_argument("--drop-rate-up", type=float, default=None)
    parser.add_argument("--drop-rate-down", type=float, default=None)
    parser.add_argument("--drop-first", type=int, default=0,
                        help="drop the first N datagrams in each direction")
    parser.add_argument("--duplicate-rate", type=float, default=0.0)
    parser.add_argument("--corrupt-rate", type=float, default=0.0)
    parser.add_argument("--latency-ms", type=float, default=0.0)
    parser.add_argument("--jitter-ms", type=float, default=0.0)
    parser.add_argument("--block-after-seconds", type=float, default=0.0,
                        help="then drop everything")
    parser.add_argument("--ready-file", default="")
    parser.add_argument("--stats-file", default="")
    args = parser.parse_args()
    for name in ("drop_rate", "duplicate_rate", "corrupt_rate"):
        if not 0.0 <= getattr(args, name) <= 1.0:
            parser.error(f"--{name.replace('_', '-')} must be in 0..1")

    family = socket.AF_INET6 if ":" in args.listen[0] else socket.AF_INET
    listener = socket.socket(family, socket.SOCK_DGRAM)
    listener.bind(args.listen)
    listener.setblocking(False)
    port = listener.getsockname()[1]

    up = Direction("up", args.seed, args)
    down = Direction("down", args.seed + 1, args)
    selector = selectors.DefaultSelector()
    selector.register(listener, selectors.EVENT_READ, ("listener", None))
    clients: dict[tuple, socket.socket] = {}
    queue: list[tuple[float, int, socket.socket, bytes, tuple | None]] = []
    sequence = 0
    stopping = False

    def stop(_signum, _frame):
        nonlocal stopping
        stopping = True

    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)

    if args.ready_file:
        # Atomic: callers spin on this file existing.
        ready = Path(args.ready_file)
        temporary = ready.with_suffix(ready.suffix + ".tmp")
        temporary.write_text(json.dumps(
            {"port": port, "target": list(args.target)}) + "\n")
        temporary.replace(ready)
    print(f"udp_fault_proxy: {args.listen[0]}:{port} -> "
          f"{args.target[0]}:{args.target[1]} seed={args.seed}", flush=True)

    try:
        while not stopping:
            timeout = 0.05
            if queue:
                timeout = max(0.0, min(timeout, queue[0][0] - time.monotonic()))
            for key, _ in selector.select(timeout):
                kind, client_address = key.data
                sock = key.fileobj
                try:
                    data, address = sock.recvfrom(65535)
                except (BlockingIOError, ConnectionResetError,
                        ConnectionRefusedError):
                    # ICMP refused: peer left or has not arrived.
                    continue
                if kind == "listener":
                    upstream = clients.get(address)
                    if upstream is None:
                        upstream = socket.socket(family, socket.SOCK_DGRAM)
                        upstream.setblocking(False)
                        upstream.connect(args.target)
                        clients[address] = upstream
                        selector.register(upstream, selectors.EVENT_READ,
                                          ("upstream", address))
                    direction, dest_sock, dest = up, upstream, None
                else:
                    direction, dest_sock, dest = down, listener, client_address
                now = time.monotonic()
                for delay, payload in direction.transform(data):
                    sequence += 1
                    heapq.heappush(queue, (now + delay, sequence,
                                           dest_sock, payload, dest))
            now = time.monotonic()
            while queue and queue[0][0] <= now:
                _, _, sock, payload, dest = heapq.heappop(queue)
                try:
                    if dest is None:
                        sock.send(payload)
                    else:
                        sock.sendto(payload, dest)
                except (BlockingIOError, ConnectionResetError, OSError):
                    pass
    finally:
        stats = {"port": port, "up": up.stats(), "down": down.stats(),
                 "clients": len(clients)}
        if args.stats_file:
            Path(args.stats_file).write_text(json.dumps(stats, indent=2) + "\n")
        print(f"udp_fault_proxy stats: {json.dumps(stats)}", flush=True)
        selector.close()
        listener.close()
        for upstream in clients.values():
            upstream.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
