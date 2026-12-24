#!/usr/bin/env python3
"""Compile and run the ECS adapter test against an Afterhours checkout.

    python3 tests/run_ecs_test.py --afterhours ~/w/afterhours

This repository does not vendor Afterhours, on purpose: core.h has no
ECS dependency and ecs.h is the one header that does. So the path is an
argument, the revision is printed, and a missing checkout is an error
naming what to pass rather than a skip that reads as a pass.
"""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--afterhours", required=True,
                        help="an Afterhours checkout (the folder with src/ecs.h)")
    parser.add_argument("--cxx", default=os.environ.get("CXX", "clang++"))
    args = parser.parse_args()

    afterhours = Path(args.afterhours).expanduser().resolve()
    if not (afterhours / "src" / "ecs.h").exists():
        print(f"{afterhours} has no src/ecs.h; pass an Afterhours checkout",
              file=sys.stderr)
        return 2
    revision = subprocess.run(
        ["git", "-C", str(afterhours), "rev-parse", "--short", "HEAD"],
        capture_output=True, text=True)
    print(f"afterhours: {afterhours} at "
          f"{revision.stdout.strip() or 'unknown revision'}")

    with tempfile.TemporaryDirectory() as tmp:
        # <afterhours/src/...> is how consumers include it, whatever
        # their checkout folder is called.
        (Path(tmp) / "afterhours").symlink_to(afterhours)
        binary = Path(tmp) / "online-ecs-test"
        compile_result = subprocess.run(
            [args.cxx, "-std=c++23", "-Wall", "-Wextra", "-Wpedantic",
             "-Werror", f"-I{tmp}", f"-isystem{afterhours / 'vendor'}",
             str(ROOT / "tests" / "online_ecs_test.cpp"), "-o", str(binary)])
        if compile_result.returncode != 0:
            return compile_result.returncode
        return subprocess.run([str(binary)]).returncode


if __name__ == "__main__":
    raise SystemExit(main())
