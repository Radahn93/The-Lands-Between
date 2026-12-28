#!/usr/bin/env python3
"""Which kernel functions run while data flows over the Thunderbolt Bridge? Records samples, changes nothing.

    sudo python3 tools/cpuprofile.py [runs, default 1]

Records 2 s first (ktrace refuses less) to see that it works. Then waits until data flows over bridge0 (start iperf3 on the other
computer) and records 3 s: every 0.1 ms if possible, what each core is doing.
"""
import os, subprocess, sys, time
from ringtrace import rate

STACK = "2502000c"      # PERF_STK_KData: up to four addresses of a kernel stack


# the first one that works is used
WAYS = (["--type=profile", "-i", "100us"], ["--type=profile", "-i", "250us"], ["--type=profile", "-i", "1ms"],
        ["--type=none", "--kperf=kstack,thinfo@100us"], ["--type=none", "--kperf=kstack,thinfo@1ms"], [])


def record(path, way, seconds):
    if os.path.exists(path):
        os.remove(path)
    p = subprocess.run(["ktrace", "artrace"] + way + ["-t", seconds, "-o", path],
                       capture_output=True, text=True, errors="replace", timeout=180)
    return p.returncode, (p.stdout + p.stderr).strip()[-600:]


def stacks(path):
    p = subprocess.Popen(["ktrace", "trace", "-N", "-R", path], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                         text=True, errors="replace")
    n = lines = 0
    first = []
    for line in p.stdout:
        lines += 1
        if lines <= 6:
            first.append(line.rstrip()[:180])
        n += STACK in line.lower() or "PERF_STK_KData" in line
    p.wait()
    return n, lines, "\n".join(first)


def mine(path):
    if "SUDO_UID" in os.environ and os.path.exists(path):
        os.chown(path, int(os.environ["SUDO_UID"]), int(os.environ["SUDO_GID"]))


def main():
    if os.geteuid():
        sys.exit("run it with sudo")
    base = os.path.join(".", time.strftime("cpuprofile-%Y%m%d-%H%M%S"))
    print("checking the recording ...", flush=True)
    check = base + "-check.ktrace"
    for way in WAYS:
        code, said = record(check, way, "2s")
        n, lines, first = stacks(check) if os.path.exists(check) else (0, 0, "no file")
        mine(check)
        if n:
            break
        print(f"not with {' '.join(way) or 'the defaults'}: exit code {code}, {lines} events\n{said}\n{first}", flush=True)
    else:
        sys.exit("recording does not work, no need to start iperf3")
    print(f"recording works ({' '.join(way) or 'defaults'}), {n} stack events", flush=True)
    for run in range(1, (int(sys.argv[1]) if len(sys.argv) > 1 else 1) + 1):
        print(f"run {run}: waiting for data, start iperf3 on the other computer", flush=True)
        while rate() < 2:
            pass
        time.sleep(2)
        speed = rate()
        path = f"{base}-run{run}.ktrace"
        code, said = record(path, way, "3s")
        mine(path)
        size = os.path.getsize(path) if os.path.exists(path) else 0
        print(f"run {run}: {speed:.1f} Gb/s on bridge0 (sent data counts twice), {size / 1e6:.0f} MB in {path}"
              + (f"\n{said}" if not size else ""), flush=True)
        while rate() > 1:
            pass
    print("done")


if __name__ == "__main__":
    main()
