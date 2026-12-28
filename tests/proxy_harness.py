import json
import socket
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def start_proxy(target: int, tmp: Path, name: str = "proxy",
                faults=(), capture: bool = False):
    ready, stats = tmp / f"{name}.json", tmp / f"{name}-stats.json"
    process = subprocess.Popen(
        [sys.executable, str(ROOT / "tools" / "udp_fault_proxy.py"),
         "--target", f"127.0.0.1:{target}", "--ready-file", str(ready),
         "--stats-file", str(stats), "--stop-on-stdin-close", *faults],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE if capture else None,
        stderr=subprocess.STDOUT if capture else None, text=capture)
    deadline = time.monotonic() + 5
    while not ready.exists():
        if time.monotonic() > deadline or process.poll() is not None:
            output = process.stdout.read() if capture else ""
            process.stdin.close()
            raise RuntimeError(f"{name} proxy did not start: {output}")
        time.sleep(0.01)
    return process, json.loads(ready.read_text())["port"], stats


def finish(process, stats_path: Path) -> dict:
    process.stdin.close()  # terminate() loses the stats on Windows
    process.wait(timeout=5)
    return json.loads(stats_path.read_text())
