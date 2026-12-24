#!/usr/bin/env python3
"""Package/fetch round-trip for the GNS distribution scripts.

Uses a fake archive in a temp copy of scripts/: what is under test is
the checksum, platform naming, and path refusal, not GameNetworkingSockets.
CI's fresh-clone job is the real-artifact proof.
"""

from __future__ import annotations

import shutil
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CHECKS = 0


def check(condition: bool, what: str) -> None:
    global CHECKS
    CHECKS += 1
    if not condition:
        raise AssertionError(what)


def sh(root: Path, *args: str, ok: bool = True) -> subprocess.CompletedProcess:
    result = subprocess.run(["sh", *args], cwd=root, text=True,
                            capture_output=True)
    if ok and result.returncode != 0:
        raise AssertionError(f"{args} failed:\n{result.stdout}\n{result.stderr}")
    return result


def make_tree(base: Path) -> Path:
    root = base / "checkout"
    shutil.copytree(ROOT / "scripts", root / "scripts")
    lib = root / "vendor" / "gns" / "lib"
    lib.mkdir(parents=True)
    (root / "vendor" / "gns" / "VERSION").write_text("gns=v1.6.1\n")
    (lib / "libGameNetworkingSockets_s.a").write_bytes(b"fake-gns")
    (lib / "libprotobuf.a").write_bytes(b"fake-protobuf")
    return root


def main() -> int:
    if sys.platform == "win32":
        print("distribution script test: skipped on Windows (CI fresh-clone covers it)")
        return 0
    with tempfile.TemporaryDirectory() as tmp:
        base = Path(tmp)
        root = make_tree(base)
        platform = sh(root, "scripts/gns-platform.sh").stdout.strip()
        check("-" in platform, "platform id names os and arch")

        sh(root, "scripts/package-gns.sh", str(base / "dist"))
        archive = base / "dist" / f"afterhours-gns-{platform}.tar.gz"
        check(archive.is_file(), "package writes the platform archive")
        check(Path(str(archive) + ".sha256").is_file(), "package writes its sha256")

        # A consumer checkout with no vendor/ at all.
        consumer = base / "consumer"
        shutil.copytree(ROOT / "scripts", consumer / "scripts")
        sh(consumer, "scripts/fetch-gns.sh", "--from-file", str(archive))
        check((consumer / "vendor/gns/lib/libGameNetworkingSockets_s.a")
              .read_bytes() == b"fake-gns", "fetch installs the archive")
        link = sh(consumer, "scripts/gns-link-line.sh").stdout
        check(link.index("GameNetworkingSockets") < link.index("protobuf"),
              "link line puts GNS before its dependencies")

        # Tampered archive: same name, different bytes, old checksum.
        archive.write_bytes(archive.read_bytes() + b"tamper")
        result = sh(consumer, "scripts/fetch-gns.sh", "--from-file",
                    str(archive), ok=False)
        check(result.returncode != 0 and "SHA256 mismatch" in result.stderr,
              "fetch refuses a tampered archive")

        # No checksum at all is also a refusal, not a warning.
        Path(str(archive) + ".sha256").unlink()
        result = sh(consumer, "scripts/fetch-gns.sh", "--from-file",
                    str(archive), ok=False)
        check(result.returncode != 0, "fetch has no unverified mode")

        # An archive that escapes gns/ is refused even with a good sum.
        evil = base / "evil"
        (evil / "gns").mkdir(parents=True)
        (evil / "gns" / "VERSION").write_text("gns=v1.6.1\n")
        (evil / "outside.txt").write_text("nope")
        evil_archive = base / "dist" / f"afterhours-gns-{platform}.tar.gz"
        with tarfile.open(evil_archive, "w:gz") as tar:
            tar.add(evil / "gns", arcname="gns")
            tar.add(evil / "outside.txt", arcname="outside.txt")
        import hashlib
        digest = hashlib.sha256(evil_archive.read_bytes()).hexdigest()
        Path(str(evil_archive) + ".sha256").write_text(
            f"{digest}  {evil_archive.name}\n")
        result = sh(consumer, "scripts/fetch-gns.sh", "--from-file",
                    str(evil_archive), ok=False)
        check(result.returncode != 0 and "outside gns" in result.stderr,
              "fetch refuses paths outside gns/")

        result = sh(root, "scripts/fetch-gns.sh", ok=False)
        check(result.returncode == 2, "fetch without a source is a usage error")
    print(f"distribution script tests passed ({CHECKS} checks)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
