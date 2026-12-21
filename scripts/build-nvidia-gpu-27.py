#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build helper for UniXNU-nvidia-gpu (host check or macOS 27 arm64e XNU archive)."""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import shutil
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
    "src/NvidiaGpuAddon.cpp",
]
XNU_ONLY_SRCS = [
    "src/NvidiaXnuProbe.cpp",
]
LLVM_OBJCOPY_DIRS = (
    "/opt/homebrew/opt/llvm@22/bin",
    "/opt/homebrew/opt/llvm/bin",
    "/usr/local/opt/llvm@22/bin",
    "/usr/local/opt/llvm/bin",
)


def find_llvm_objcopy() -> str:
    found = shutil.which("llvm-objcopy")
    if found:
        return found
    found = shutil.which("llvm-objcopy", path=os.pathsep.join(LLVM_OBJCOPY_DIRS))
    if found:
        return found
    raise SystemExit("build-nvidia-gpu-27.py: llvm-objcopy not found")


def find_tegra_bpmp(tree: pathlib.Path, device: str | None) -> pathlib.Path:
    candidates = []
    env_dir = os.environ.get("UNIXNU_TEGRA_COMMON_DIR")
    if env_dir:
        candidates.append(pathlib.Path(env_dir))
    if device:
        candidates.append(pathlib.Path(device).resolve().parent / "UniXNU-tegra234-common")
    for base in (ROOT, tree.resolve()):
        for parent in (base, *base.parents):
            candidates.append(parent / "UniXNU-tegra234-common")
    for repo in candidates:
        p = repo / "kits" / "Tegra234Platform" / "TegraBpmp.c"
        if p.is_file():
            return p
    raise SystemExit("build-nvidia-gpu-27.py: UniXNU-tegra234-common/kits/Tegra234Platform/TegraBpmp.c not found")


def compile_xnu_cpp(record: dict, src: pathlib.Path, dst: pathlib.Path, sdk: str, extra: list[str]) -> None:
    cmd, args, i = [], record["arguments"], 0
    while i < len(args):
        value = args[i]
        if value == record["file"]:
            cmd.append(str(src))
        elif value == "-o":
            cmd += ["-o", str(dst)]
            i += 1
        elif value in ("-MF", "-MT", "-MJ"):
            i += 1
        elif value == "-Xclang" and i + 1 < len(args) and args[i + 1].startswith("-W"):
            i += 1
        elif not value.startswith("-W"):
            cmd.append(value)
        i += 1
    cmd += [
        "-isysroot", sdk,
        "-Os", "-Wall", "-Wextra", "-Werror",
        "-Wno-unused-parameter", "-Wno-unnecessary-virtual-specifier",
        "-Wno-c99-designator", "-Wno-reorder-init-list",
        "-Wno-deprecated-enum-enum-conversion",
        "-Wno-overloaded-virtual",
        *extra,
    ]
    subprocess.check_call(cmd, cwd=record["directory"])


def compile_xnu_c(record: dict, src: pathlib.Path, dst: pathlib.Path, sdk: str, extra: list[str]) -> None:
    cmd, args, i = [], record["arguments"], 0
    cxx_only = {
        "-fno-exceptions", "-fno-rtti", "-fapple-kext",
        "-fcheck-new", "-fno-builtin-operator-new",
        "--driver-mode=g++", "-fsized-deallocation",
        "-fc++-static-destructors=none",
    }
    while i < len(args):
        value = args[i]
        if i == 0 and value.endswith("clang++"):
            cmd.append(value[:-2])
        elif value == record["file"]:
            cmd.append(str(src))
        elif value == "-o":
            cmd += ["-o", str(dst)]
            i += 1
        elif value in ("-MF", "-MT", "-MJ"):
            i += 1
        elif value == "-xc++":
            cmd.append("-xc")
        elif value == "-x" and i + 1 < len(args) and args[i + 1] == "c++":
            cmd += ["-x", "c"]
            i += 1
        elif value.startswith("-std=c++") or value.startswith("-std=gnu++"):
            cmd.append("-std=c11")
        elif value == "-Xclang" and i + 1 < len(args) and args[i + 1].startswith("-W"):
            i += 1
        elif value in cxx_only:
            pass
        elif not value.startswith("-W"):
            cmd.append(value)
        i += 1
    cmd += ["-isysroot", sdk, "-Os", "-Wall", "-Wextra", "-Werror", *extra]
    subprocess.check_call(cmd, cwd=record["directory"])


def check_no_weak_imports(archive: pathlib.Path) -> None:
    nm_out = subprocess.check_output(["xcrun", "nm", "-m", str(archive)], text=True)
    bad = [
        line.strip()
        for line in nm_out.splitlines()
        if "(undefined)" in line and "weak" in line
    ]
    if bad:
        raise SystemExit(
            "build-nvidia-gpu-27.py: forbidden weak undefined imports found:\n  "
            + "\n  ".join(bad)
        )


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--mode", choices=["host-syntax", "plan", "macos-xnu"], default="plan")
    parser.add_argument("--tree", type=pathlib.Path, default=pathlib.Path.cwd())
    parser.add_argument("--device", type=str, default=os.environ.get("UNIXNU_DEVICE"))
    args = parser.parse_args()

    abi = json.loads(ABI_JSON.read_text())
    if args.mode == "plan":
        print(f"Bundle: {abi['bundle_id']} ({abi['macos_version']} {abi['macos_build']} {abi['arch']})")
        print(f"Sources: {', '.join(CORE_SRCS + XNU_ONLY_SRCS)}")
        return 0

    if args.mode == "host-syntax":
        out_dir = ROOT / ".tmp" / "build-host"
        out_dir.mkdir(parents=True, exist_ok=True)
        cxx = "clang++" if subprocess.call(["which", "clang++"], stdout=subprocess.DEVNULL) == 0 else "g++"
        for src in CORE_SRCS:
            obj = out_dir / (pathlib.Path(src).stem + ".o")
            cmd = [
                cxx, "-std=c++17", "-Wall", "-Wextra", "-Werror",
                "-I", str(ROOT / "include"),
                "-I", str(ROOT / "hal"),
                "-I", str(ROOT / "src"),
                "-c", str(ROOT / src), "-o", str(obj),
            ]
            rc = subprocess.call(cmd)
            if rc != 0:
                return rc
        print(f"OK: compiled {len(CORE_SRCS)} translation units with {cxx} -Wall -Wextra -Werror")
        return 0

    # macos-xnu mode -> {tree}/build/nvidia-gpu/libNvidiaGpu.a
    tree = args.tree.resolve()
    bpmp_c = find_tegra_bpmp(tree, args.device)
    objcopy = find_llvm_objcopy()
    record_path = (
        tree
        / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
    )
    if not record_path.is_file():
        raise SystemExit(f"build-nvidia-gpu-27.py: missing {record_path}")
    record = json.loads(record_path.read_text().strip().rstrip(","))

    sdk = subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()
    out_dir = tree / "build" / "nvidia-gpu"
    out_dir.mkdir(parents=True, exist_ok=True)
    xnu_osfmk = tree / ".cache" / "xnu-work" / "osfmk"
    extra = [
        "-I", str(ROOT / "include"),
        "-I", str(ROOT / "hal"),
        "-I", str(ROOT / "src"),
        "-I", str(bpmp_c.parent),
    ]
    if xnu_osfmk.is_dir():
        extra += ["-I", str(xnu_osfmk)]

    triple = "arm64e-apple-ios27.0"
    rec_args = record["arguments"]
    for idx, val in enumerate(rec_args):
        if val in ("-target", "--target") and idx + 1 < len(rec_args):
            triple = rec_args[idx + 1]
            break
        if val.startswith("--target="):
            triple = val.split("=", 1)[1]
            break

    ioaccel_bindings = {
        "__ZN13IOAccelerator10gMetaClassE": 0xFFFFFE000CC22B38,
        "__ZN13IOAcceleratorC2EPK11OSMetaClass": 0xFFFFFE000AAE62E0,
        "__ZN13IOAcceleratorD2Ev": 0xFFFFFE000AAE6350,
    }
    ioaccel_slide = 0x1F000000000

    objs = []
    for rel in CORE_SRCS + XNU_ONLY_SRCS:
        src = ROOT / rel
        obj = out_dir / (src.stem + ".o")
        compile_xnu_cpp(record, src, obj, sdk, extra)
        if src.name == "NvidiaAccelerator.cpp":
            late = out_dir / "NvidiaAccelerator.late.o"
            subprocess.check_call([
                objcopy,
                "--remove-section=__DATA,__mod_init_func",
                "--globalize-symbol=__GLOBAL__sub_I_NvidiaAccelerator.cpp",
                str(obj),
                str(late),
            ])
            nm_u = subprocess.check_output(["xcrun", "nm", "-u", str(late)], text=True)
            ioaccel_undef = {
                line.strip()
                for line in nm_u.splitlines()
                if "13IOAccelerator" in line
            }
            expected = set(ioaccel_bindings.keys())
            if ioaccel_undef != expected:
                raise SystemExit(
                    f"build-nvidia-gpu-27.py: unexpected IOAccelerator imports: got {sorted(ioaccel_undef)}, expected {sorted(expected)}"
                )
            text_asm = ""
            addr_asm = ""
            for sym, addr in sorted(ioaccel_bindings.items()):
                if sym.endswith("gMetaClassE"):
                    addr_asm += f".globl {sym}\n.set {sym}, {addr + ioaccel_slide:#x}\n"
                else:
                    addr_asm += f".globl {sym}.original\n.set {sym}.original, {addr + ioaccel_slide:#x}\n"
                    text_asm += f".globl {sym}\n{sym}:\n bti c\n b {sym}.original\n"
            addr_s = out_dir / "original-addresses.S"
            bind_s = out_dir / "original-bindings.S"
            addr_o = out_dir / "original-addresses.o"
            bind_o = out_dir / "original-bindings.o"
            addr_s.write_text(addr_asm)
            bind_s.write_text(text_asm)
            subprocess.check_call(["xcrun", "clang", "-target", triple, "-mkernel", "-isysroot", sdk, "-c", str(addr_s), "-o", str(addr_o)])
            subprocess.check_call(["xcrun", "clang", "-target", triple, "-mkernel", "-isysroot", sdk, "-c", str(bind_s), "-o", str(bind_o)])
            objs.extend([late, addr_o, bind_o])
        else:
            objs.append(obj)

    bpmp_obj = out_dir / "TegraBpmp.o"
    compile_xnu_c(record, bpmp_c, bpmp_obj, sdk, ["-I", str(bpmp_c.parent)])
    objs.append(bpmp_obj)

    archive = out_dir / "libNvidiaGpu.a"
    archive.unlink(missing_ok=True)
    subprocess.check_call(["xcrun", "ar", "rcs", str(archive), *[str(o) for o in objs]])
    check_no_weak_imports(archive)
    print(f"NvidiaGpu: {archive} ({len(objs)} objects, 0 weak undefined imports PASS)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
