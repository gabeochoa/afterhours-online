#!/usr/bin/env python3
"""Build and run the library tests, on any of the CI platforms.

    python3 scripts/run-tests.py          # header-only core + local e2e
    python3 scripts/run-tests.py --gns    # plus the real-UDP GNS smoke test

This exists so CI, the fresh-clone job, and a developer all compile the
same files with the same flags. It is not a build system for games: a
game still adds src/online/gns.cpp and vendor/gns to its own build (see
scripts/gns-link-line.sh).
"""

from __future__ import annotations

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
    lib = ROOT / "vendor" / "gns" / "lib"
    archives = sorted(
        p for p in lib.iterdir() if p.suffix in (".a", ".lib")
    ) if lib.is_dir() else []
    gns = [p for p in archives if "GameNetworkingSockets_s" in p.name]
    deps = [p for p in archives if p not in gns]
    if not gns:
        raise SystemExit("run-tests: vendor/gns has no GNS archive; "
                         "run scripts/fetch-gns.sh or scripts/build-gns.sh")
    if sys.platform.startswith("linux"):
        return [str(gns[0]), "-Wl,--start-group",
                *[str(p) for p in deps], "-Wl,--end-group",
                "-lpthread", "-ldl", "-lz"]
    if sys.platform == "darwin":
        return [str(gns[0]), *[str(p) for p in deps], "-lz",
                "-framework", "Security", "-framework", "CoreFoundation"]
    return [str(gns[0]), *[str(p) for p in deps],
            "ws2_32.lib", "crypt32.lib", "bcrypt.lib", "advapi32.lib",
            "user32.lib"]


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
                   # -O0: GCC 13 at -O1 reports maybe-uninitialized
                   # inside libstdc++ variant move assignment, in code
                   # this library does not own. Warnings stay errors.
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
