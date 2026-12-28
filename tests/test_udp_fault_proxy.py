#!/usr/bin/env python3
import socket
import tempfile
import threading
import time
from pathlib import Path

from proxy_harness import finish, start_proxy
CHECKS = 0
TMP = tempfile.TemporaryDirectory()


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
    tmp = Path(tempfile.mkdtemp(dir=TMP.name))
    return start_proxy(echo.port, tmp, faults=faults,
                       capture=True)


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
