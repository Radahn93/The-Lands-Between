#!/usr/bin/env python3
"""Check TBICMBridge against the IOThunderboltFamily / AppleThunderboltNHI of a kernel collection.
usage: check26.py [kext binary] [BootKC] [Lilu binary]
 1. every symbol the source resolves or routes exists there (lateSleep: exactly one of the two forms)
 2. every undefined symbol of the kext is exported by the kernel, IOPCIFamily or Lilu
 3. no class of that name exists already
exit code 0 = all fine"""
import os, re, subprocess, sys
HERE = os.path.dirname(os.path.abspath(__file__)); sys.path.insert(0, HERE)
from kcextract import entries, entry_symbols
kext = sys.argv[1] if len(sys.argv) > 1 else HERE + '/../build/TBICMBridge.kext/Contents/MacOS/TBICMBridge'
kc = sys.argv[2] if len(sys.argv) > 2 else '/System/Library/KernelCollections/BootKernelExtensions.kc'
lilu = sys.argv[3] if len(sys.argv) > 3 else '/Volumes/EFI/EFI/OC/Kexts/Lilu.kext/Contents/MacOS/Lilu'
src = open(HERE + '/../TBICMBridge/kern_tbx.cpp').read()
want = sorted(set(re.findall(r'"(_+(?:ZN|IOThunder|Acpi)\w+)"', src)))
d = open(kc, 'rb').read(); E = entries(d)
tab = {k: {n for n, t, s, de, v in entry_symbols(d, E[k][1]) if v and (t & 0x0e) == 0x0e} for k in
       ('com.apple.iokit.IOThunderboltFamily', 'com.apple.driver.AppleThunderboltNHI',
        'com.apple.iokit.IOUSBHostFamily', 'com.apple.driver.usb.AppleUSBXHCIPCI',
        'com.apple.driver.AppleACPIPlatform')}   # the last three only with -tbxrtpc
have = set().union(*tab.values()); LS = {'__ZN23IOThunderboltController9lateSleepEv', '__ZN23IOThunderboltController9lateSleepEb'}
# only in macOS 26, where commands keep their mapper; without them those hooks are left out
NEW = {'__ZN28IOThunderboltTransmitCommand12bindToMapperE11OSSharedPtrI8IOMapperE',
       '__ZN27IOThunderboltReceiveCommand12bindToMapperE11OSSharedPtrI8IOMapperE',
       '__ZNK26IOThunderboltTransmitQueue10copyMapperEv', '__ZNK25IOThunderboltReceiveQueue10copyMapperEv'}
miss = [w for w in want if w not in have and w not in LS | NEW]; ls = LS & have; bad = 0
print(f'IOThunderboltFamily / NHI symbols: {len(want)} referenced, missing: {miss or "none"}; lateSleep form: {sorted(ls)}')
print('only in macOS 26, here:', {w: w in have for w in sorted(NEW & set(want))})
bad += bool(miss) + (len(ls) != 1) + (not LS <= set(want))
exp = set()
for k in ('com.apple.kernel', 'com.apple.iokit.IOPCIFamily'):
    exp |= {n for n, t, s, de, v in entry_symbols(d, E[k][1]) if (t & 1) and (t & 0x0e) in (0x0e, 2) and not (t & 0x10)}
nm = lambda *a: [l.split()[-1] for l in subprocess.run(['nm', *a], capture_output=True, text=True, check=True).stdout.splitlines() if l.strip()]
exp |= set(nm('-gU', lilu)); und = nm('-u', kext); m2 = [u for u in und if u not in exp]
print(f'undefined symbols: {len(und)}, unresolved: {m2 or "none"}'); bad += bool(m2) + (len(und) < 100)
hit = [k for k, (vm, fo) in E.items() if any('11TBICMBridge' in n for n, *_ in entry_symbols(d, fo))]
print('class name conflicts:', hit or 'none'); bad += bool(hit)
sys.exit(1 if bad else 0)
