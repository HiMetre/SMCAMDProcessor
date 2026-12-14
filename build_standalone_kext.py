#!/usr/bin/env python3
"""Standalone Release builder for AMDRyzenCPUPowerManagement.kext using CommandLineTools + MacKernelSDK."""
from pathlib import Path
import os
import subprocess
import sys

ROOT = Path(__file__).resolve().parent
WORKSPACE = ROOT.parent
MACKERNEL_SDK = Path(os.environ.get("MACKERNEL_SDK", str(WORKSPACE / "NootedRed/MacKernelSDK")))
LILU_DIR = Path(os.environ.get("LILU_DIR", str(WORKSPACE / "NootedRed/Lilu/Lilu")))

BUILD_DIR = ROOT / "build/Release"
OBJ_DIR = BUILD_DIR / "obj"

C_SOURCES = [
    "AMDRyzenCPUPowerManagement/pmAMDRyzen.c",
    "AMDRyzenCPUPowerManagement/symresolver/kernel_resolver.c",
]

CPP_SOURCES = [
    "AMDRyzenCPUPowerManagement/AMDRyzenCPUPowerManagement.cpp",
    "AMDRyzenCPUPowerManagement/AMDRyzenCPUPMUserClient.cpp",
    "AMDRyzenCPUPowerManagement/SuperIO/ISSuperIONCT668X.cpp",
    "AMDRyzenCPUPowerManagement/SuperIO/ISSuperIONCT67XXFamily.cpp",
    "AMDRyzenCPUPowerManagement/SuperIO/ISSuperIOIT86XXEFamily.cpp",
]

VERSION = "0.7.2"
BUNDLE_ID = "wtf.spinach.AMDRyzenCPUPowerManagement"
PRODUCT_NAME = "AMDRyzenCPUPowerManagement"

INFO_C = f'''#include <mach/mach_types.h>

extern kern_return_t _start(kmod_info_t *ki, void *data);
extern kern_return_t _stop(kmod_info_t *ki, void *data);
extern kern_return_t amdryzencpupm_kern_start(kmod_info_t *ki, void *data);
extern kern_return_t amdryzencpupm_kern_stop(kmod_info_t *ki, void *data);

__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL({BUNDLE_ID}, "{VERSION}", _start, _stop)
__private_extern__ kmod_start_func_t *_realmain = amdryzencpupm_kern_start;
__private_extern__ kmod_stop_func_t *_antimain = amdryzencpupm_kern_stop;
__private_extern__ int _kext_apple_cc = __APPLE_CC__;
'''


def main() -> int:
    if not MACKERNEL_SDK.is_dir():
        sys.stderr.write(f"MacKernelSDK not found at {MACKERNEL_SDK}\n")
        return 1
    if not LILU_DIR.is_dir():
        sys.stderr.write(f"Lilu headers not found at {LILU_DIR}\n")
        return 1

    OBJ_DIR.mkdir(parents=True, exist_ok=True)

    common = [
        "-target", "x86_64-apple-macos10.13",
        "-mkernel",
        "-O2",
        "-fno-builtin",
        "-fno-non-call-exceptions",
        "-fno-asynchronous-unwind-tables",
        "-nostdlib",
        "-Wall",
        "-Wno-deprecated-declarations",
        "-Wno-unused-variable",
        "-Wno-unused-function",
        "-Wno-incompatible-pointer-types",
        "-DPMRYZEN_IDLE_IO_CSTATE",
        f"-DPRODUCT_NAME={PRODUCT_NAME}",
        f"-DMODULE_VERSION={VERSION}",
        "-DKERNEL", "-DKERNEL_PRIVATE", "-DDRIVER_PRIVATE", "-DAPPLE", "-DNeXT",
        f"-I{ROOT}/AMDRyzenCPUPowerManagement",
        f"-I{LILU_DIR}",
        f"-I{MACKERNEL_SDK}",
        f"-I{MACKERNEL_SDK}/Headers",
    ]

    objs = []

    for rel in C_SOURCES:
        src = ROOT / rel
        obj = OBJ_DIR / (rel.replace("/", "_") + ".o")
        objs.append(str(obj))
        cmd = ["clang", "-x", "c", "-c", "-std=gnu11"] + common + [str(src), "-o", str(obj)]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            sys.stderr.write(f"Compile failed for {rel}:\n{r.stderr}\n")
            return 1
        if r.stderr.strip():
            sys.stderr.write(f"[warn {rel}]\n{r.stderr}")

    for rel in CPP_SOURCES:
        src = ROOT / rel
        obj = OBJ_DIR / (rel.replace("/", "_") + ".o")
        objs.append(str(obj))
        cmd = [
            "clang++", "-x", "c++", "-c", "-std=gnu++14",
            "-fapple-kext",
            "-fno-exceptions", "-fno-rtti",
        ] + common + [str(src), "-o", str(obj)]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            sys.stderr.write(f"Compile failed for {rel}:\n{r.stderr}\n")
            return 1
        if r.stderr.strip():
            sys.stderr.write(f"[warn {rel}]\n{r.stderr}")

    info_c = BUILD_DIR / f"{PRODUCT_NAME}_info.c"
    info_c.write_text(INFO_C)
    info_o = OBJ_DIR / f"{PRODUCT_NAME}_info.o"
    r = subprocess.run(
        ["clang", "-x", "c", "-c", "-std=gnu11"] + common + [str(info_c), "-o", str(info_o)],
        capture_output=True, text=True,
    )
    if r.returncode != 0:
        sys.stderr.write(f"Compile failed for {info_c.name}:\n{r.stderr}\n")
        return 1
    objs.append(str(info_o))

    kext = BUILD_DIR / f"{PRODUCT_NAME}.kext"
    macos = kext / "Contents/MacOS"
    macos.mkdir(parents=True, exist_ok=True)
    out_bin = macos / PRODUCT_NAME

    link_cmd = [
        "clang++",
        "-target", "x86_64-apple-macos10.13",
        "-mkernel", "-fapple-kext",
        "-nostdlib", "-static",
        "-Xlinker", "-kext",
        "-Xlinker", "-dead_strip",
        "-Xlinker", "-no_deduplicate",
        f"-L{MACKERNEL_SDK}/Library/x86_64",
    ] + objs + ["-lkmod", "-o", str(out_bin)]
    r = subprocess.run(link_cmd, capture_output=True, text=True)
    if r.returncode != 0:
        sys.stderr.write(f"Link failed:\n{r.stderr}\n")
        return 1

    subprocess.run(["strip", "-S", "-x", str(out_bin)], check=True)

    info_txt = (ROOT / f"{PRODUCT_NAME}/Info.plist").read_text()
    for k, v in [
        ("$(DEVELOPMENT_LANGUAGE)", "en"),
        ("$(EXECUTABLE_NAME)", PRODUCT_NAME),
        ("$(PRODUCT_BUNDLE_IDENTIFIER)", BUNDLE_ID),
        ("$(PRODUCT_NAME)", PRODUCT_NAME),
        ("$(MARKETING_VERSION)", VERSION),
        ("$(CURRENT_PROJECT_VERSION)", VERSION),
    ]:
        info_txt = info_txt.replace(k, v)
    (kext / "Contents/Info.plist").write_text(info_txt)

    print(f"Built {kext} ({out_bin.stat().st_size} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
