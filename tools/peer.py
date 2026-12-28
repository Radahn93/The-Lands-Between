#!/usr/bin/env python3
"""Another computer on the Thunderbolt port: how far does it get? Read-only, no reboot, works with 0.2.4 and 0.3.0.

    python3 tools/peer.py            # check now
    python3 tools/peer.py --watch    # wait up to 2 minutes for the ICM to report something
"""
import plistlib, re, subprocess, sys, time


def run(*a):
    return subprocess.run(a, capture_output=True).stdout


def state():
    top = plistlib.loads(run("ioreg", "-a", "-r", "-c", "IOThunderboltController") or b"<plist><array/></plist>")
    return (top[0].get("TBICMBridge") if top else None) or sys.exit("TBICMBridge is not loaded or its hooks are not active")


t = state()
if "--watch" in sys.argv:
    before, end = t.get("ICM Events", 0), time.time() + 120
    print("waiting for the cable ...")
    while t.get("ICM Events", 0) == before and time.time() < end:
        time.sleep(2)
        t = state()
    time.sleep(12)          # let Apple's driver react; the plugin publishes every 5 s
    t = state()

log, rx = t.get("Log", []), t.get("RX by PDF", {})
links = len(re.findall(rb"<class IOThunderboltXDomainLink,", run("ioreg", "-w0", "-l")))
port = run("ioreg", "-r", "-c", "AppleThunderboltIPPort", "-l", "-w0").decode(errors="replace")
bsd = (re.search(r'"BSD Name" = "(en\d+)"', port) or [None, None])[1]
active = bool(bsd) and "status: active" in run("ifconfig", bsd).decode()
steps = [
    ("firmware reports something on the port", t.get("ICM Events", 0) > 0),
    ("firmware reports another computer", any("XDomain connected" in l for l in log)),
    ("XDomain requests or answers arrive", bool(rx.get("XDReq") or rx.get("XDResp"))),
    ("Apple created a link to the other computer", links > 0),
    ("data path approved (0.3.0 with -tbxbridge)", bool(t.get("Bridge Path Up"))),
    (f"network port {bsd or '?'} active", active),
]
for name, ok in steps:
    print(f"[{'x' if ok else ' '}] {name}")
print(f"\nICM {t.get('ICM State')}, events {t.get('ICM Events')}, networking {'on' if t.get('Bridge') else 'off'}")
print("RX", rx, "\nTX", t.get("TX by PDF", {}))
print("log:")
for line in [l for l in log if re.search(r"ICM: |bridge|command 0x|CRC|retry", l)][-25:]:
    print("  " + line)
