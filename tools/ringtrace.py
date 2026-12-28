#!/usr/bin/env python3
"""Is the controller or the CPU the slow part? Looks into the send and receive ring of the Thunderbolt network.

    sudo python3 tools/ringtrace.py [runs, default 2]

First records a few pings to see that recording works. Then waits until data flows over bridge0 (start iperf3 on
the other computer), records 0.2 s of Apple's ring trace points, prints the result, waits until the data stops, and
does the same for the next run. Nothing is changed but the trace flags, which are put back. Checked in 26.7.5 only.

Send ring: frames that are still waiting after the finished ones were collected. Always many: the controller is
slow. Often none: the CPU does not deliver fast enough. Receive ring: free buffers left when the driver looks. Never
near none: the other side is not held up by us.
"""
import os, re, statistics, subprocess, sys, time
from xdtrace import GET, SET, flags

RINGS = 0x10            # trace flag of the rings in AppleThunderboltNHI
SIZE = 4096             # entries of both rings of the Thunderbolt network
TX, RX = "53440bc", "5344058"    # checkForCompletedDescriptors: ring, producer index, consumer index
KEEP = {TX, RX, "53440b4", "5344050", "53440a8", "5344038"}    # and index writes, interrupts


def rate():
    def look():
        f = subprocess.run(["netstat", "-I", "bridge0", "-b"], capture_output=True, text=True).stdout.splitlines()
        f = f[1].split()
        return time.time(), int(f[6]) + int(f[9])
    a = look()
    time.sleep(0.5)
    b = look()
    return (b[1] - a[1]) * 8 / (b[0] - a[0]) / 1e9


def record(options, on, ping=None):
    """ktrace needs a moment to start, so it runs for whole seconds and the trace flag is on only for a part of it."""
    before = flags(GET)
    p = subprocess.Popen(["ktrace", "trace", "-T", "3"] + options + ["-f", "S0x0534"], stdout=subprocess.PIPE,
                         stderr=subprocess.PIPE, text=True, errors="replace")
    try:
        time.sleep(1.5)
        flags(SET, before | RINGS)
        if ping:
            subprocess.run(["ping", "-c", "5", "-i", "0.1", "-t", "1", ping], capture_output=True)
        time.sleep(on)
    finally:
        flags(SET, before)
    text, err = p.communicate(timeout=120)
    lines = text.splitlines()
    kept = [x for x in lines if len(x.split()) > 8 and x.split()[4].lower() in KEEP]
    return kept, len(lines), "\n".join(lines[:4]) + "\n" + err.strip()[-400:]


def seconds(clock):
    h, m, s = clock.split(":")
    return int(h) * 3600 + int(m) * 60 + float(s)


def analyze(lines):
    looks = {}
    for line in lines:
        f = line.split()
        if len(f) > 8 and f[4].lower() in (TX, RX):
            looks.setdefault((f[4].lower(), int(f[5], 16)), []).append((seconds(f[1]), int(f[6], 16), int(f[7], 16)))
    out = []
    for (code, ring), v in sorted(looks.items()):
        # ring 0 is the control channel; after a gap of 5 ms (lost events) the index may have gone round
        pairs = [(x, y) for x, y in zip(v, v[1:]) if 0 <= y[0] - x[0] < 0.005]
        if len(pairs) < 20 or not ring:
            continue
        done = [(y[2] - x[2]) % SIZE for x, y in pairs]
        left = [(x[1] - x[2]) % SIZE - d for (x, y), d in zip(pairs, done)]
        gaps = [(y[0] - x[0]) * 1e6 for x, y in pairs]
        span = sum(gaps) / 1e6
        q = statistics.quantiles(left, n=20)
        out.append(f"{'send' if code == TX else 'receive'} ring {ring}: {sum(done) / span:.0f} frames/s, "
                   f"{len(v)} looks in {span * 1000:.0f} ms, {statistics.median(gaps):.0f} us apart (longest "
                   f"{max(gaps):.0f}), {statistics.median(done):.0f} frames each (most {max(done)})\n    "
                   f"{'still waiting for the controller' if code == TX else 'free buffers left'}: median "
                   f"{statistics.median(left):.0f}, lowest 5 % {q[0]:.0f}, least {min(left)}, below 32 in "
                   f"{100 * sum(x < 32 for x in left) / len(left):.0f} % of the looks")
    return out or ["no ring events of the network in this recording"]


def main():
    if os.geteuid():
        sys.exit("run it with sudo")
    out = os.path.join(".", time.strftime("ringtrace-%Y%m%d-%H%M%S.txt"))
    runs = int(sys.argv[1]) if len(sys.argv) > 1 else 2
    arp = subprocess.run(["arp", "-an", "-i", "bridge0"], capture_output=True, text=True).stdout
    peer = [m[1] for m in re.finditer(r"\((169\.254\.[\d.]+|\d+\.\d+\.\d+\.\d+)\) at ([0-9a-f:]+) ", arp)
            if m[2] != "ff:ff:ff:ff:ff:ff" and not m[1].startswith("224.") and "permanent" not in
            arp[m.start():].split("\n")[0]]
    if not peer:
        sys.exit("the other computer is not in the ARP table of bridge0; ping it once and start again\n" + arp)
    print(f"checking the recording with a few pings to {peer[0]} ...", flush=True)
    for options in (["-b", "256"], []):
        kept, count, head = record(options, 0.1, peer[0])
        if any(x.split()[4].lower() in (TX, RX) and int(x.split()[5], 16) for x in kept):
            break
        print(f"nothing recorded with {options or 'the default buffer'}: {count} lines\n{head}", flush=True)
    else:
        sys.exit(f"recording does not work, no need to start iperf3; trace flags 0x{flags(GET):x}")
    print(f"recording works, {len(kept)} ring events", flush=True)
    with open(out, "w") as f:
        if "SUDO_UID" in os.environ:
            os.chown(out, int(os.environ["SUDO_UID"]), int(os.environ["SUDO_GID"]))
        for n in range(1, runs + 1):
            print(f"run {n} of {runs}: waiting for data, start iperf3 on the other computer", flush=True)
            while rate() < 2:
                pass
            time.sleep(1)
            speed = rate()
            kept, count, head = record(options, 0.2)
            result = [f"run {n}: {speed:.1f} Gb/s on bridge0 before the recording (sent data counts twice), "
                      f"{count} events"] + analyze(kept)
            print("\n".join(result), flush=True)
            f.write("\n".join(["# " + x for x in result + head.splitlines()] + kept) + "\n")
            f.flush()
            while rate() > 1:
                pass
    print(f"trace flags back to 0x{flags(GET):x}; saved in {out}")


if __name__ == "__main__":
    main()
