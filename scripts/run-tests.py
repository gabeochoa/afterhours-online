#!/usr/bin/env python3
"""Build and run tests: run-tests.py [--gns]."""

import argparse
import os
import shlex
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
WINDOWS = sys.platform == "win32"


def run(command: list[str]) -> None:
    print("+", " ".join(shlex.quote(part) for part in command), flush=True)
    subprocess.run(command, cwd=ROOT, check=True)


def gns_archives() -> list[str]:
    result = subprocess.run(["sh", "scripts/gns-link-line.sh"], cwd=ROOT,
                            capture_output=True, text=True)
    if result.returncode:
        raise SystemExit(result.stderr.strip() or "gns-link-line failed")
    return shlex.split(result.stdout)


def compile_and_run(name: str, sources: list[str], out: Path,
                    gns: bool = False, defines: list[str] | None = None,
                    args: list[str] | None = None) -> Path:
    binary = out / (name + ".exe" if WINDOWS else name)
    defines = defines or []
    if WINDOWS:
        command = ["cl", "/nologo", "/std:c++latest", "/EHsc", "/MT",
                   "/W3", "/O2", *[f"/D{d}" for d in defines]]
        if gns:
            command.append(f"/I{ROOT / 'vendor' / 'gns' / 'include'}")
        command += sources + [f"/Fe:{binary}", f"/Fo:{out}/"]
        if gns:
            command += ["/link", *gns_archives()]
    else:
        cxx = os.environ.get("CXX", "clang++" if sys.platform == "darwin" else "c++")
        command = [cxx, "-std=c++23", "-Wall", "-Wextra", "-Wpedantic",
                   "-Werror",
                   # -O0: GCC 13 -O1 false-positives in libstdc++ variant.
                   "-O0", *[f"-D{d}" for d in defines]]
        if gns:
            command.append(f"-I{ROOT / 'vendor' / 'gns' / 'include'}")
        command += sources
        if gns:
            command += gns_archives()
        command += ["-o", str(binary)]
    run(command)
    run([str(binary), *(args or [])])
    return binary


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--gns", action="store_true",
                        help="also build and run the GNS loopback smoke test")
    parser.add_argument("--out", default=str(ROOT / "build-tests"))
    options = parser.parse_args()
    out = Path(options.out)
    out.mkdir(parents=True, exist_ok=True)

    run([sys.executable, "tests/test_distribution_scripts.py"])
    compile_and_run("online-core-test", ["tests/online_core_test.cpp"], out)
    compile_and_run("online-e2e-test", ["tests/online_e2e_test.cpp"], out,
                    args=["--backend=local"])
    if options.gns:
        compile_and_run("online-gns-test",
                        ["tests/online_gns_test.cpp", "src/online/gns.cpp"],
                        out, gns=True)
    print("run-tests: all selected tests passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
