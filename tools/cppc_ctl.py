#!/usr/bin/env python3
"""Userland helper for AMDRyzenCPUPowerManagement CPPC2 (selectors 20-23)."""
import ctypes
import struct
import sys

IOKIT = ctypes.cdll.LoadLibrary("/System/Library/Frameworks/IOKit.framework/IOKit")
LIBC = ctypes.cdll.LoadLibrary("/usr/lib/libSystem.B.dylib")

IOKIT.IOServiceMatching.restype = ctypes.c_void_p
IOKIT.IOServiceMatching.argtypes = [ctypes.c_char_p]
IOKIT.IOServiceGetMatchingService.restype = ctypes.c_uint32
IOKIT.IOServiceGetMatchingService.argtypes = [ctypes.c_uint32, ctypes.c_void_p]
IOKIT.IOServiceOpen.restype = ctypes.c_int
IOKIT.IOServiceOpen.argtypes = [
    ctypes.c_uint32, ctypes.c_uint32, ctypes.c_uint32, ctypes.POINTER(ctypes.c_uint32)
]
IOKIT.IOServiceClose.restype = ctypes.c_int
IOKIT.IOServiceClose.argtypes = [ctypes.c_uint32]
IOKIT.IOConnectCallMethod.restype = ctypes.c_int
IOKIT.IOConnectCallMethod.argtypes = [
    ctypes.c_uint32, ctypes.c_uint32,
    ctypes.POINTER(ctypes.c_uint64), ctypes.c_uint32,
    ctypes.c_void_p, ctypes.c_size_t,
    ctypes.POINTER(ctypes.c_uint64), ctypes.POINTER(ctypes.c_uint32),
    ctypes.c_void_p, ctypes.POINTER(ctypes.c_size_t),
]
LIBC.mach_task_self.restype = ctypes.c_uint32


def open_service():
    svc = IOKIT.IOServiceGetMatchingService(0, IOKIT.IOServiceMatching(b"AMDRyzenCPUPowerManagement"))
    if not svc:
        raise RuntimeError("AMDRyzenCPUPowerManagement service not found")
    conn = ctypes.c_uint32(0)
    kr = IOKIT.IOServiceOpen(svc, LIBC.mach_task_self(), 0, ctypes.byref(conn))
    if kr != 0:
        raise RuntimeError(f"IOServiceOpen failed: 0x{kr & 0xffffffff:08x}")
    return conn.value


def call(conn, sel, in_scalars=(), out_sc_cnt=4, out_buf_sz=1024):
    in_arr = (ctypes.c_uint64 * len(in_scalars))(*in_scalars) if in_scalars else None
    out_sc = (ctypes.c_uint64 * out_sc_cnt)() if out_sc_cnt else None
    sc_cnt = ctypes.c_uint32(out_sc_cnt)
    out_buf = bytearray(out_buf_sz) if out_buf_sz else None
    buf_sz = ctypes.c_size_t(out_buf_sz)
    kr = IOKIT.IOConnectCallMethod(
        conn, sel,
        in_arr, len(in_scalars),
        None, 0,
        out_sc, ctypes.byref(sc_cnt) if out_sc_cnt else None,
        (ctypes.c_char * out_buf_sz).from_buffer(out_buf) if out_buf_sz else None,
        ctypes.byref(buf_sz) if out_buf_sz else None,
    )
    if kr != 0:
        raise RuntimeError(f"selector {sel} failed: 0x{kr & 0xffffffff:08x}")
    sc = list(out_sc[:sc_cnt.value]) if out_sc_cnt else []
    buf = bytes(out_buf[:buf_sz.value]) if out_buf_sz else b""
    return sc, buf


def decode_cap1(cap1):
    return (
        cap1 & 0xFF,
        (cap1 >> 8) & 0xFF,
        (cap1 >> 16) & 0xFF,
        (cap1 >> 24) & 0xFF,
    )


def parse_u8(s):
    v = int(s, 0)
    if not (0 <= v <= 255):
        raise ValueError(f"value out of range 0..255: {s}")
    return v


def cmd_status(conn):
    _, buf = call(conn, 20, out_sc_cnt=0, out_buf_sz=64)
    sup, valid, active, cap0, req0, en_raw, st_raw, packed = struct.unpack("<8Q", buf)
    lo, lnl, nom, hi = decode_cap1(cap0)
    epp = packed & 0xFF
    maxp = (packed >> 8) & 0xFF
    minp = (packed >> 16) & 0xFF
    desp = (packed >> 24) & 0xFF
    print(f"CPPC Supported : {bool(sup)}")
    print(f"CPPC CAP Valid : {bool(valid)}")
    print(f"CPPC Active    : {bool(active)}")
    print(f"Boot CAP1      : 0x{cap0:08X} (lowest={lo}, lowestNL={lnl}, nominal={nom}, highest={hi})")
    print(f"CPPC_ENABLE    : 0x{en_raw:X}")
    print(f"CPPC_REQ[0]    : 0x{req0:08X} (max={req0 & 0xFF}, min={(req0 >> 8) & 0xFF}, des={(req0 >> 16) & 0xFF}, epp=0x{(req0 >> 24) & 0xFF:02X})")
    print(f"CPPC_STATUS    : 0x{st_raw:X}")
    print(f"Policy         : epp=0x{epp:02X} ({epp}), max={maxp} (0=auto), min={minp} (0=auto), des={desp} (0=autonomous)")

    sc, cbuf = call(conn, 21, out_sc_cnt=1, out_buf_sz=512)
    n = sc[0]
    caps = struct.unpack(f"<{n}Q", cbuf[:n * 8])
    print(f"\nPer-logical-CPU CAP1 ({n} threads):")
    for i, c in enumerate(caps):
        lo, lnl, nom, hi = decode_cap1(c)
        print(f"  CPU {i:2d}: 0x{c:08X}  lowest={lo:3d}  lowestNL={lnl:3d}  nominal={nom:3d}  highest={hi:3d}")


def cmd_gfx_status(conn):
    _, buf = call(conn, 25, out_sc_cnt=0, out_buf_sz=48)
    sup, auto_en, cur_mhz, applied_min, base_min, packed = struct.unpack("<6Q", buf)
    auto_max = packed & 0xFFFFFFFF
    busy_pct = (packed >> 32) & 0xFFFFFFFF
    print(f"GFXClk Supported : {bool(sup)}")
    print(f"GFXClk Auto      : {bool(auto_en)} (max={auto_max} MHz)")
    print(f"GFXClk Live      : {cur_mhz} MHz")
    print(f"GFXClk Floor     : applied={applied_min} MHz, base={base_min} MHz")
    print(f"GPU Activity     : {busy_pct}%")


def main():
    args = sys.argv[1:]
    conn = open_service()
    try:
        if not args or args[0] == "status":
            cmd_status(conn)
        elif args[0] == "enable":
            call(conn, 23, out_sc_cnt=0, out_buf_sz=0)
            print("CPPC2 enabled at runtime.")
            cmd_status(conn)
        elif args[0] == "epp" and len(args) == 2:
            val = parse_u8(args[1])
            call(conn, 22, in_scalars=(val,), out_sc_cnt=0, out_buf_sz=0)
            print(f"Set CPPC EPP = 0x{val:02X} ({val})")
            cmd_status(conn)
        elif args[0] == "set" and len(args) == 5:
            vals = tuple(parse_u8(x) for x in args[1:5])
            call(conn, 22, in_scalars=vals, out_sc_cnt=0, out_buf_sz=0)
            print(f"Set CPPC epp=0x{vals[0]:02X} max={vals[1]} min={vals[2]} des={vals[3]}")
            cmd_status(conn)
        elif args[0] == "gfx":
            if len(args) == 1:
                cmd_gfx_status(conn)
            elif args[1] == "auto" and len(args) in (3, 4):
                en = 1 if int(args[2], 0) else 0
                mx = int(args[3], 0) if len(args) == 4 else 0
                call(conn, 25, in_scalars=(en, mx), out_sc_cnt=0, out_buf_sz=0)
                cmd_gfx_status(conn)
            elif args[1] == "min" and len(args) == 3:
                mhz = int(args[2], 0)
                call(conn, 24, in_scalars=(mhz,), out_sc_cnt=0, out_buf_sz=0)
                cmd_gfx_status(conn)
            elif args[1] == "workload" and len(args) == 3:
                mask = int(args[2], 0)
                _, buf = call(conn, 25, out_sc_cnt=0, out_buf_sz=48)
                _, auto_en, _, _, _, packed = struct.unpack("<6Q", buf)
                arg_mask = 0xFFFFFFFF if mask == 0 else mask
                call(conn, 25, in_scalars=(auto_en, packed & 0xFFFFFFFF, arg_mask), out_sc_cnt=0, out_buf_sz=0)
                print(f"Set SMU WorkloadMask = 0x{mask & 0x3D:02X}")
                cmd_gfx_status(conn)
            else:
                print("Usage: cppc_ctl.py gfx [auto <0|1> [maxMHz] | min <MHz> | workload <mask>]")
                return 2
        else:
            print("Usage:")
            print("  cppc_ctl.py status")
            print("  cppc_ctl.py enable")
            print("  cppc_ctl.py epp <0..255|0x00..0xFF>")
            print("  cppc_ctl.py set <epp> <maxPerf> <minPerf> <desPerf>")
            print("  cppc_ctl.py gfx [auto <0|1> [maxMHz] | min <MHz> | workload <mask>]")
            return 2
    finally:
        IOKIT.IOServiceClose(conn)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
