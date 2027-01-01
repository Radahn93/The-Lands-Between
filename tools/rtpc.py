#!/usr/bin/env python3
"""The reset of an empty Thunderbolt chip (boot-arg -tbxrtpc, TBICMBridge 0.4.0 or later). Does nothing without an argument.

    python3 tools/rtpc.py status       what the automatic reset is doing; only reads
    sudo python3 tools/rtpc.py look    can the power switch of this board be used? Only reads, anything may be plugged in
    sudo python3 tools/rtpc.py off     no automatic reset until the next start of the Mac ("on" switches it on again)
    sudo python3 tools/rtpc.py device on
                                       0.4.2 or later: reset after a Thunderbolt device as well, for a Linux computer that is
                                       plugged in after it. Off by default, lasts until the next start ("device off")
    sudo python3 tools/rtpc.py cut     one reset now. The connector has to be empty: no Thunderbolt, USB or DisplayPort"""
import plistlib, subprocess, sys, time

RESULT = {2: 'everything as hoped', 3: 'a step did not work, see the lines above', 4: 'refused, nothing was touched',
          5: 'the chip did NOT come back. Leave the connector empty and restart from the Apple menu'}


def driver():
    raw = subprocess.run(['/usr/sbin/ioreg', '-a', '-r', '-d1', '-c', 'IOThunderboltController'], capture_output=True, timeout=30).stdout
    found = plistlib.loads(raw) if raw else []
    return found[0].get('TBICMBridge', {}) if found else {}


def sysctl(*a):
    return subprocess.run(['/usr/sbin/sysctl', *a], capture_output=True, text=True, timeout=30)


def status():
    d = driver()
    if 'Auto Cut' not in d:
        sys.exit('TBICMBridge 0.4.0 or later with the boot-arg -tbxrtpc is not running here')
    why = f" ({d['Auto Cut Why']})" if 'Auto Cut Why' in d else ''
    after = f"; after a Thunderbolt device as well: {'on' if d['Cut After Device'] else 'off'}" if 'Cut After Device' in d else ''
    return f"automatic reset: {d['Auto Cut']}{why}; done since the start of the Mac: {d['Auto Cuts']}{after}"


def main(argv):
    device = len(argv) == 3 and argv[1] == 'device' and argv[2] in ('on', 'off')
    if not device and (len(argv) != 2 or argv[1] not in ('status', 'look', 'on', 'off', 'cut')):
        print(__doc__)
        return 2
    what = argv[1]
    print(status())
    if what == 'status':
        return 0
    if device or what in ('on', 'off'):
        r = sysctl(f'debug.{"tbxcutdevice" if device else "tbxautocut"}={int(argv[-1] == "on")}')
        print(r.stderr.strip() or 'now: ' + ' '.join(argv[1:]))
        return r.returncode
    seen = set(map(str, driver()['Log']))

    def show():
        for line in map(str, driver()['Log']):
            if line not in seen:
                seen.add(line)
                if 'rtpc' in line:
                    print(line, flush=True)
    if what == 'look':
        r = sysctl('debug.tbxrtpc=8')
        time.sleep(1)
        show()
        print(r.stderr.strip(), end='')
        return r.returncode
    if input('Save your work. Is the connector empty? Type GO to cut the power of the chip for some seconds > ').strip() != 'GO':
        return 2
    r = sysctl('debug.tbxrtpc=7')
    if r.returncode:
        show()
        print('not started:', r.stderr.strip())
        return 1
    state, end = 1, time.time() + 300
    while state == 1 and time.time() < end:
        time.sleep(1)
        show()
        v = sysctl('-n', 'debug.tbxrtpc').stdout.strip()
        state = int(v) if v.isdigit() else 1
    time.sleep(2)
    show()
    print('result:', RESULT.get(state, 'not finished after 300 s'))
    return 0 if state == 2 else 1


if __name__ == '__main__':
    sys.exit(main(sys.argv))
