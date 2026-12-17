#!/usr/bin/env python3
"""Decode the TBICMBridge packet trace published on IOThunderboltController.

    python3 tools/tbxtrace.py            # reads ioreg live
    python3 tools/tbxtrace.py dump.plist # or a saved `ioreg -a -r -c IOThunderboltController`
"""
import plistlib, struct, subprocess, sys

PDF = {1: "Read", 2: "Write", 3: "Error", 4: "NotifyAck", 5: "Event", 6: "XDReq", 7: "XDResp",
       8: "Override", 9: "Reset", 10: "ICMEvent", 11: "ICMCmd", 12: "ICMResp", 13: "PrepSleep"}
FLAGS = [(1, "TX"), (2, "RX"), (4, "shadowed"), (8, "swallowed"), (16, "overlay"), (32, "icm"), (64, "consumed")]
SPACE = {0: "hops", 1: "port", 2: "switch", 3: "counters"}


def load(argv):
    if len(argv) > 1:
        data = open(argv[1], "rb").read()
    else:
        data = subprocess.check_output(["ioreg", "-a", "-r", "-c", "IOThunderboltController"])
    top = plistlib.loads(data)
    node = top[0] if isinstance(top, list) else top
    if not isinstance(node, dict) or "TBICMBridge" not in node:
        sys.exit("IOThunderboltController has no TBICMBridge property: the kext did not load or its hooks are "
                 "not active. Check: kmutil showloaded --list-only | grep TBICM, and "
                 "log show --last boot --predicate 'eventMessage CONTAINS \"TBICMBridge\"'")
    return node["TBICMBridge"]


def main():
    st = load(sys.argv)
    for k in sorted(st):
        if k not in ("Trace", "Log"):
            print(f"{k:24} {st[k]}")
    log = st.get("Log", [])
    if log:
        print(f"\n{len(log)} log lines (seconds since boot)")
        for line in log:
            print("  " + line)
    raw, nxt = st.get("Trace", b""), st.get("Trace Next", 0)
    if not raw:
        print("\nno packet trace (published only with -tbxdiag or -tbxdbg)")
    n = len(raw) // 24
    rows = []
    for i in range(n):
        t, route, addr, length, pdf, flags = struct.unpack_from("<QQIHBB", raw, i * 24)
        if t:
            rows.append((t, route, addr, length, pdf, flags))
    rows.sort()
    print(f"\n{len(rows)} trace entries (oldest first)")
    for t, route, addr, length, pdf, flags in rows:
        f = ",".join(name for bit, name in FLAGS if flags & bit)
        off, ln, port, sp, seq = addr & 0x1FFF, (addr >> 13) & 0x3F, (addr >> 19) & 0x3F, (addr >> 25) & 3, (addr >> 27) & 3
        if pdf in (10, 11, 12):
            detail = f"icm code 0x{addr & 0xff:02x} flags 0x{(addr >> 8) & 0xff:02x}"
        else:
            detail = f"{SPACE[sp]:8} port {port:2} off 0x{off:04x} len {ln:2} seq {seq}"
        print(f"{t:>16} {f:28} {PDF.get(pdf, pdf):9} route 0x{route:012x} {detail} ({length} B)")


if __name__ == "__main__":
    main()
