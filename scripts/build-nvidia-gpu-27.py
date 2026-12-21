#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build helper for UniXNU-nvidia-gpu (host check or macOS 27 arm64e kext)."""

import argparse
import json
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
ABI_JSON = ROOT / "scripts" / "ioaccelerator-base-abi-26C5035r.json"
CORE_SRCS = [
    "hal/HalGa10b.cpp",
    "hal/HalGspRm.cpp",
    "src/NvidiaGmmu.cpp",
    "src/NvidiaMemory.cpp",
    "src/NvidiaChannel.cpp",
    "src/NvidiaClient.cpp",
    "src/NvidiaAccelerator.cpp",
]


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--mode", choices=["host-syntax", "plan"], default="plan")
    args = parser.parse_args()

    abi = json.loads(ABI_JSON.read_text())
    if args.mode == "plan":
        print(f"Bundle: {abi['bundle_id']} ({abi['macos_version']} {abi['macos_build']} {abi['arch']})")
        print(f"Sources: {', '.join(CORE_SRCS)}")
        return 0

    out_dir = ROOT / ".tmp" / "build-host"
    out_dir.mkdir(parents=True, exist_ok=True)
    cxx = "clang++" if subprocess.call(["which", "clang++"], stdout=subprocess.DEVNULL) == 0 else "g++"
    for src in CORE_SRCS:
        obj = out_dir / (pathlib.Path(src).stem + ".o")
        cmd = [
            cxx, "-std=c++17", "-Wall", "-Wextra", "-Werror",
            "-I", str(ROOT / "include"), "-I", str(ROOT / "hal"), "-I", str(ROOT / "src"),
            "-c", str(ROOT / src), "-o", str(obj),
        ]
        rc = subprocess.call(cmd)
        if rc != 0:
            return rc
    print(f"OK: compiled {len(CORE_SRCS)} translation units with {cxx} -Wall -Wextra -Werror")
    return 0


if __name__ == "__main__":
    sys.exit(main())
