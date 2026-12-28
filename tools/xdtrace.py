#!/usr/bin/env python3
"""Record what Apple's Thunderbolt drivers do while the cable to another computer is plugged in. No reboot.

    sudo python3 tools/xdtrace.py [seconds] [output file]     # 60 s, asks to pull the cable and plug it in again
    sudo python3 tools/xdtrace.py --now [seconds] [file]      # 10 s of what is going on now, cable untouched

Apple's drivers emit kernel trace events only if a bit in gThunderboltTraceFlags is set (boot-arg "tblog"). The
same variable can be changed through the sysctl debug.Thunderbolt: {'TBTT', 0 = get / 1 = set, value}. This sets
the bits that are needed, runs ktrace, and puts the old value back. Checked in 26.7.5 only.
"""
import ctypes, os, struct, subprocess, sys, time

MAGIC, GET, SET = 0x54425454, 0, 1
PATHS, CONFIG, NETWORK = 0x1, 0x2, 0x10000   # IOThunderboltPath and others; config commands; AppleThunderboltIP
WANTED = PATHS | CONFIG | NETWORK
SPACE = {0: "hops", 1: "port", 2: "switch", 3: "counters"}
EVENTS = {"53401cc": "path number in the login of the peer", "534027c": "receive path wanted, path number",
          "5340280": "receive path, source port and hop range", "5340284": "receive path, destination port and hop range",
          "534028c": "receive path failed with", "53404d4": "path table count is odd",
          "53404d8": "path table: wrong last port", "53404dc": "path table: wrong first port"}
libc = ctypes.CDLL(None, use_errno=True)


def flags(op, value=0):
    new = ctypes.create_string_buffer(struct.pack("<III", MAGIC, op, value), 12)
    old, size = ctypes.create_string_buffer(12), ctypes.c_size_t(12)
    get = op == GET
    if libc.sysctlbyname(b"debug.Thunderbolt", old if get else None, ctypes.byref(size) if get else None,
                         new, ctypes.c_size_t(12)):
        sys.exit("debug.Thunderbolt: " + os.strerror(ctypes.get_errno()))
    return struct.unpack("<III", old.raw)[2] if get else None


def failed_writes(lines):
    """Config writes that were answered with an error. Two events describe a write: 5341ffc (object, route, space,
    port) and right behind it 534138c (offset, length, sequence); 534002c follows if it failed."""
    count, head, cmd = {}, None, None
    for line in lines:
        f = line.split()
        if len(f) < 9:
            continue
        code, a = f[4].lower(), f[5:9]
        if code == "5341ffc":
            head = a
        elif code == "534138c" and head:
            cmd = f"route 0x{head[1]} {SPACE.get(int(head[2], 16), head[2])} port {int(head[3], 16)} " \
                  f"offset 0x{a[0]} length {int(a[1], 16)}"
        elif code == "534002c":
            count[cmd] = count.get(cmd, 0) + 1
    return count


def main():
    if os.geteuid():
        sys.exit("run it with sudo")
    now = "--now" in sys.argv
    if now:
        sys.argv.remove("--now")
    seconds = int(sys.argv[1]) if len(sys.argv) > 1 else 10 if now else 60
    out = sys.argv[2] if len(sys.argv) > 2 else os.path.join(".", time.strftime("xdtrace-%Y%m%d-%H%M%S.txt"))
    out = os.path.normpath(out)
    before = flags(GET)
    try:
        flags(SET, before | WANTED)
        if flags(GET) != before | WANTED:
            sys.exit("the trace flags did not change")
        print(f"recording for {seconds} s: " + ("leave the cable where it is" if now else
              "pull the cable NOW, wait 5 s, plug it in again"), flush=True)
        with open(out, "w") as f:
            subprocess.run(["ktrace", "trace", "-T", str(seconds), "-f", "S0x0534"], stdout=f)
    finally:
        flags(SET, before)
        if os.path.exists(out) and "SUDO_UID" in os.environ:
            os.chown(out, int(os.environ["SUDO_UID"]), int(os.environ["SUDO_GID"]))
    lines = open(out, errors="replace").read().splitlines()
    print(f"trace flags back to 0x{flags(GET):x}; {max(len(lines) - 2, 0)} events in {out}")
    for line in lines[2:]:
        for code, what in EVENTS.items():
            if code in line.lower():
                print(f"{what}:\n    {' '.join(line.split())}")
    for cmd, n in failed_writes(lines).items():
        print(f"write answered with an error, {n} times: {cmd}")


if __name__ == "__main__":
    main()
