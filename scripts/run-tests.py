#!/usr/bin/env python3
"""Build and run tests: run-tests.py [--gns | --gns-smoke]."""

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


def compile_test(name: str, sources: list[str], out: Path,
                 gns: bool = False, link_gns: bool = True,
                 winsock: bool = False,
                 defines: list[str] | None = None) -> Path:
    binary = out / (name + ".exe" if WINDOWS else name)
    defines = defines or []
    if WINDOWS:
        command = ["cl", "/nologo", "/std:c++latest", "/EHsc", "/MT",
                   "/W3", "/WX", "/Od", *[f"/D{d}" for d in defines]]
        if gns:
            command.append(f"/I{ROOT / 'vendor' / 'gns' / 'include'}")
        command += sources + [f"/Fe:{binary}", f"/Fo:{out}/"]
        if gns and link_gns:
            command += ["/link", *gns_archives()]
        elif gns or winsock:  # resolve.h wants the socket library
            command += ["/link", "ws2_32.lib"]
    else:
        cxx = os.environ.get("CXX", "clang++" if sys.platform == "darwin" else "c++")
        command = [cxx, "-std=c++23", "-Wall", "-Wextra", "-Wpedantic",
                   "-Werror",
                   # -O0: GCC 13 -O1 false-positives in libstdc++ variant.
                   "-O0", "-pthread", *[f"-D{d}" for d in defines]]
        if gns:
            command.append(f"-I{ROOT / 'vendor' / 'gns' / 'include'}")
        command += sources
        if gns and link_gns:
            command += gns_archives()
        command += ["-o", str(binary)]
    run(command)
    return binary


def compile_and_run(name: str, sources: list[str], out: Path,
                    args: list[str] | None = None, **kwargs) -> Path:
    binary = compile_test(name, sources, out, **kwargs)
    run([str(binary), *(args or [])])
    return binary


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--gns", action="store_true",
                       help="also run every real-UDP GNS test")
    modes.add_argument("--gns-smoke", action="store_true",
                       help="also run only the GNS loopback smoke test "
                            "(the fresh-clone job: the artifact, not the suite)")
    parser.add_argument("--out", default=str(ROOT / "build-tests"))
    options = parser.parse_args()
    out = Path(options.out)
    out.mkdir(parents=True, exist_ok=True)

    run([sys.executable, "tests/test_distribution_scripts.py"])
    run([sys.executable, "tests/test_udp_fault_proxy.py"])
    compile_and_run("online-core-test", ["tests/online_core_test.cpp"], out)
    compile_and_run("online-adaptive-ack-test",
                    ["tests/online_adaptive_ack_test.cpp"], out)
    compile_and_run("online-rollback-test",
                    ["tests/online_rollback_test.cpp"], out)
    compile_and_run("online-handshake-test",
                    ["tests/online_handshake_test.cpp"], out)
    compile_and_run("online-resolve-test",
                    ["tests/online_resolve_test.cpp"], out, winsock=True)
    e2e = compile_and_run("online-e2e-test", ["tests/online_e2e_test.cpp"],
                          out, args=["--backend=local"])
    for cap in ("2", "6"):
        run([str(e2e), "--backend=local", f"--max-peers={cap}",
             "--scenario=capacity_and_extra_client,simultaneous_clients"])
    soak = compile_test("online-soak-test", ["tests/online_soak_test.cpp"], out)
    run([str(soak), "--self-test"])
    run([str(soak), "--rounds", "50"])
    if options.gns or options.gns_smoke:
        compile_and_run("online-gns-test",
                        ["tests/online_gns_test.cpp", "src/online/gns.cpp"],
                        out, gns=True)
    if options.gns:
        e2e_gns = compile_and_run(
            "online-e2e-gns-test",
            ["tests/online_e2e_test.cpp", "src/online/gns.cpp"],
            out, gns=True, defines=["ONLINE_E2E_WITH_GNS"],
            args=["--backend=gns"])
        # A cap nobody configures in CI is a cap that stays four (#23's
        # scenario, as a run of the matrix that already exists).
        run([str(e2e_gns), "--backend=gns", "--max-peers=6",
             "--scenario=capacity_and_extra_client,simultaneous_clients"])
        run([str(e2e_gns), "--backend=gns", "--max-peers=2",
             "--scenario=capacity_and_extra_client,simultaneous_clients"])
        compile_and_run("online-gns-bye-test",
                        ["tests/online_gns_bye_test.cpp", "src/online/gns.cpp"],
                        out, gns=True)
        compile_and_run("gns-fake-bootstrap-test",
                        ["tests/gns_fake_bootstrap_test.cpp"], out,
                        gns=True, link_gns=False)
        compile_and_run("online-gns-thread-test",
                        ["tests/online_gns_thread_test.cpp",
                         "src/online/gns.cpp"], out, gns=True)
        compile_and_run("online-gns-dns-test",
                        ["tests/online_gns_dns_test.cpp", "src/online/gns.cpp"],
                        out, gns=True)
        compile_and_run("online-gns-ipv6-test",
                        ["tests/online_gns_ipv6_test.cpp",
                         "src/online/gns.cpp"], out, gns=True)
        compile_and_run("online-gns-bound-port-test",
                        ["tests/online_gns_bound_port_test.cpp",
                         "src/online/gns.cpp"], out, gns=True)
        compile_and_run("online-soak-gns-test",
                        ["tests/online_soak_test.cpp", "src/online/gns.cpp"],
                        out, gns=True, defines=["ONLINE_SOAK_WITH_GNS"],
                        args=["--backend", "gns", "--rounds", "20"])
        proxy = compile_test("online-gns-proxy-test",
                             ["tests/online_gns_proxy_test.cpp",
                              "src/online/gns.cpp"], out, gns=True)
        run([sys.executable, "tests/run_udp_proxy_e2e.py",
             "--binary", str(proxy)])
        blocked = compile_test("online-gns-blocked-test",
                               ["tests/online_gns_blocked_test.cpp",
                                "src/online/gns.cpp"], out, gns=True)
        run([sys.executable, "tests/run_blocked_udp_e2e.py",
             "--binary", str(blocked)])
    print("run-tests: all selected tests passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
