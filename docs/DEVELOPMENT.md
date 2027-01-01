# How The Lands Between was developed

English | [简体中文](DEVELOPMENT.zh-CN.md)

This document explains the reasoning behind TBICMBridge, the kext at the heart of The Lands Between,
in the order the problems were solved: how
the failure was located, how Apple's code was made readable, why the hooks sit where they do, and
how each test round on real hardware changed the driver. The technical reference is
[DESIGN.md](DESIGN.md); the list of changes per version is in the [CHANGELOG](../CHANGELOG.md). To do the same on your own
hardware, start with [METHOD.md](METHOD.md).

Addresses quoted below are unslid addresses from the macOS 15.8.3 (24H241) boot kernel collection.
They are for orientation only; the driver resolves everything by symbol name.

## Contents

1. [Starting point](#1-starting-point)
2. [Working method](#2-working-method)
3. [Locating the failure](#3-locating-the-failure)
4. [Making Apple's code readable](#4-making-apples-code-readable)
5. [Reverse engineering the control path](#5-reverse-engineering-the-control-path)
6. [Protocol reference: the Linux ICM driver](#6-protocol-reference-the-linux-icm-driver)
7. [Design decisions and trade-offs](#7-design-decisions-and-trade-offs)
8. [Hypotheses before the first boot](#8-hypotheses-before-the-first-boot)
9. [Test rounds on hardware](#9-test-rounds-on-hardware)
10. [Audits](#10-audits)
11. [How results were verified](#11-how-results-were-verified)
12. [Lessons learned](#12-lessons-learned)
13. [Open questions](#13-open-questions)
14. [Appendix: key addresses](#appendix-key-addresses)

## 1. Starting point

| | |
|---|---|
| Machine | Intel NUC8i5BEK (Bean Canyon), SMBIOS `Macmini8,1` |
| Controller | Alpine Ridge C 2C (JHL6340): NHI `8086:15d9`, bridge `8086:15da`, xHCI `8086:15db`, below root port RP05 |
| macOS | 15.8.3 (24H241), Darwin 24.6.0 |
| Apple drivers | IOThunderboltFamily 9.3.3, AppleThunderboltNHI 7.2.81 (both inside BootKernelExtensions.kc) |
| Boot loader | OpenCore, Lilu 1.7.2; ACPI hot-plug for RP05 (`_E40 → XE40` + SSDT) |
| Tools | Ghidra (through the REA analysis server), llvm-objdump, small Python scripts, Xcode clang |

**Symptom.** System Information said *"Thunderbolt/USB4: No drivers are loaded"*. PCIe hot-plug and
sleep on the Thunderbolt port already worked, thanks to the ICM plus ACPI hot-plug.

**Goal.** The plan came from Radahn93: a translation-only kext, in the spirit of nullmoth's nvidia-macos-driver. Hook the
functions through which Apple's driver sends and receives control packets, and

- pass reads to the real hardware;
- swallow writes, keep them in a shadow copy and return Apple's own value when it reads back;
- leave real operations such as building tunnels to the ICM;
- translate ICM plug events into notifications Apple's driver understands.

**Non-goals.** Do not disable the ICM, do not let Apple's driver take real control of the controller,
and do not break the hot-plug and sleep behaviour that already worked.

## 2. Working method

Five rules shaped every step:

1. **Evidence before code.** Each change starts from an observation on the machine, not from an
   assumption about how Apple's driver probably works.
2. **The binary is the specification.** Packet formats, hook points, object lifetimes and function
   signatures are read from Apple's code. Linux is used only as the reference for the ICM protocol.
3. **Smallest possible intervention.** Hook as few functions as possible, at the narrowest point, and
   keep Apple's own logic running unchanged.
4. **Fail safe.** Resolve every Apple function by name and check it. If anything is missing or
   unexpected, stay in pass-through so the machine behaves as if the kext were not installed.
5. **Diagnostics are part of the product.** The driver publishes counters, a lifecycle log and an
   optional packet trace in the IORegistry, and `tools/collect.sh` captures a test round in one go.
   Each round tests one hypothesis.

## 3. Locating the failure

Observed with `kmutil`, `ioreg`, `system_profiler` and the unified log:

1. Both Apple drivers were loaded.
2. The registry chain `NHI0 → AppleThunderboltHAL → AppleThunderboltNHIType3 → IOThunderboltController`
   existed, but below the controller there were only `IOThunderboltLocalNode` and
   `IOThunderboltPort`: **no `IOThunderboltSwitch` at all**.
3. `AppleThunderboltHAL` reported `Total Tx Packets = 8`, `Total Rx Packets = 0`.
4. The kernel log stopped after the receive ring was allocated.

So the control ring sent 8 packets and never received one. Reverse engineering (next sections)
showed these were the first read of the root router header and its retries. Without that read the
root switch is never created, and without a root switch nothing else appears.

## 4. Making Apple's code readable

Since macOS 11 the kext bundles in `/System/Library/Extensions` no longer contain executables; the
code lives in `BootKernelExtensions.kc` (an `MH_FILESET` with 211 entries on this machine). To analyse
IOThunderboltFamily on its own, `tools/kcinfo.py` and `tools/kcextract.py` were written to cut one
`LC_FILESET_ENTRY` out as a standalone `MH_KEXT_BUNDLE`. Three problems had to be solved:

| Problem | Symptom | Resolution |
|---|---|---|
| Pointer format | the expected chained-pointer format 8 was actually **11** | format 11 is `DYLD_CHAINED_PTR_X86_64_KERNEL_CACHE`: same bit fields as 8, stride **1 byte** |
| `segment_offset` | the `__HIB` segment computed to `0xffff…f00000`, out of range | the value is relative to the Mach header and `__HIB` lies before it, so it wraps; take vmaddr / fileoff by segment index instead |
| Fixup target base | every extracted vtable pointer was 0x100000 too high | targets are relative to the **lowest segment `__HIB`**, not `__TEXT`; after the fix vtables and decompiler output matched |

Two zero-filled segments (`__KC_LO`, `__KC_HI`) carry 36,546 kernel and family symbols at their real
addresses, so calls into the kernel show up with names (`_IOLog`, `IOBufferMemoryDescriptor::withCapacity` …).
The extracted IOThunderboltFamily has 9,251 symbols with full C++ names (23,482 fixups applied), and
AppleThunderboltNHI 1,914 symbols (4,637 fixups).

## 5. Reverse engineering the control path

### 5.1 How the root switch is created

`IOThunderboltConnectionManager::createRootSwitch()` reads the root router header with a pre-built read
command (route 0, switch space, offset 0, 5 dwords) through `submitSynchronous()` and passes the IDs to
`IOThunderboltController::createSwitchForDeviceHeader()`. `IOThunderboltConnectionManager::scan()`
calls it first. A missing root switch therefore means exactly this one synchronous read failed.

### 5.2 Packet format

From `IOThunderboltConfigReadCommand::prepareForExecution` and the write counterpart:

```
dword0 = BE(route_hi)   dword1 = BE(route_lo)
dword2 = BE(offset[12:0] | len[18:13] | port[24:19] | space[26:25] | seq[28:27])
data[len] ...           CRC = BE(_IOThunderboltCRC32(pkt, n))
tx->setLength(); tx->setEOF(pdf); tx->setSOF(pdf)     // the PDF travels in the descriptor, not in the frame
```

Scanning every `setEOF` call gives the PDFs Apple sends: 1 read, 2 write, 3 error, 4 notify-ack, 6/7
XDomain, 8 CM override, 9 reset, 0xd prepare-to-sleep. A write response must echo length, port,
space, offset and sequence number (`IOThunderboltConfigWriteCommand::processResponse`).

### 5.3 The transmit choke point

Both `submitRequestQueueWorkToTransmitter` and `submitResponseQueueWorkToTransmitter` call
`cmd->prepareForExecution(tx)`, then **`checkPacketUnderSizeLimit(cmd, tx)`** through the vtable, and
only then `txQueue->submit(tx)`. In release builds that function only compares the frame length and
returns true. Hooking it gives the command object *and* the finished frame, just before the frame
reaches the hardware. Apple's request queue releases one request at a time.

### 5.4 The receive path

`rxCommandCallback(ctx, status, rx)` first offers a frame to the registered listeners, then to the
current request's or response's `processResponse()`, and completes or resubmits it. When `status` is
`kIOReturnAborted` all of that is skipped: the frame is recycled and the transmitter is kicked. That
gives a clean way to *consume* a frame: call the original with Aborted.
`completeCommand(cmd, status)` does nothing unless `cmd` is the current request or response, so
calling it directly is safe; `complete()` of read and write commands only reads error flags that
`prepareForExecution` cleared.

### 5.5 Plug events

`IOThunderboltControlPath::fakePlugEvent` ends in `ud2` in release builds: **calling it panics**.
Real PDF 5 plug packets are handled by `IOThunderboltSwitch::listenerCallback`, which ends in
`IOThunderboltConnectionManager::startRescan()`. Turning an ICM event into a `startRescan()` call has
the same effect as Apple processing a plug packet, without forging a receive frame.

### 5.6 Other facts that shaped the design

- `createSwitchForDeviceHeader` maps `8086:15da` to `IOThunderboltSwitchType3`: Apple supports this chip.
- The receive ring is created with SOF/EOF PDF masks `0xffff`, so ICM frames (PDF 10 and 12) reach the
  callback.
- AppleThunderboltNHI never touches the ICM mailbox, `FW_STS` or `REG_RESET`: the ICM started by the
  firmware keeps running under macOS.
- Every Apple function the driver needs is an external symbol of its kext, so Lilu can resolve it by
  name.

## 6. Protocol reference: the Linux ICM driver

Constants were checked against Linux `drivers/thunderbolt` (`icm.c`, `nhi_regs.h`, `tb_msgs.h`):

- PDFs: read 1, write 2, error 3, notify-ack 4, event 5, XDomain 6/7, override 8, reset 9,
  **ICM event 10, ICM command 11, ICM response 12**.
- NHI registers: `REG_INMAIL_DATA` 0x39900, `REG_INMAIL_CMD` 0x39904, `REG_OUTMAIL_CMD` 0x3990c
  (opmode in bits 11:8), `REG_FW_STS` 0x39944 (bit 0 ICM enabled, bit 31 NVM authenticated).
- Mailbox commands: `SAVE_DEVS` 5, `DRV_UNLOADS` 7, `ALLOW_ALL_DEVS` 0x23. ICM commands:
  `DRIVER_READY` 3, `APPROVE_DEVICE` 4. ICM events: device connected 3, disconnected 4.
- Linux start-up on Alpine Ridge: check the ICM is running → wait for NVM authentication and read the
  opmode → `ALLOW_ALL_DEVS` in CM mode → reset both physical ports → `DRIVER_READY` → only then read
  routers. Suspend: `SAVE_DEVS`, then `DRV_UNLOADS`; resume: `DRIVER_READY` again.

TBICMBridge follows this sequence except for **resetting the physical ports**, which would drop
devices that were already connected at boot.

## 7. Design decisions and trade-offs

| Question | Chosen | Rejected, and why |
|---|---|---|
| Where to hook transmit | `checkPacketUnderSizeLimit` | every `prepareForExecution`: too many classes and misses two-phase commands; the NHI transmit ring: too low, no command object |
| Where to hook receive | `rxCommandCallback`, consume with Aborted | registering an own listener: needs subclassing Apple classes and cannot guarantee being first |
| How to swallow a write | rewrite it into a read of the same address, then `completeCommand(cmd, 0)` | forging a write response: requires injecting a receive frame; returning false: re-queues the command instead of dropping it |
| Shadow semantics | per bit: `mask = hw ^ apple`, read back `(hw & ~mask) \| (apple & mask)` | pinning the whole dword freezes status and self-clearing bits (still available as `tbxshadow=1`) |
| Self-clearing bits | hand a pinned dword back after 32 reads in a short burst | without it Apple times out polling "command done" bits |
| Reset, CM override, prepare-to-sleep | rewrite into a 1-dword read of route 0, complete as success | dropping: Apple retries; reading the target route: fails for an unplugged device |
| Channel for ICM commands | ride on one of Apple's own read commands via `submitSynchronous()` | writing descriptors into ring 0 directly: two masters on one ring |
| Plug notifications | queue ICM events, call `startRescan()` 250 ms later from a thread | `fakePlugEvent` panics; synthesising PDF 5 needs a route lookup and triggers Apple's notify-ack |
| Device approval | approve automatically only in SL1 and only if not yet approved | without it, devices plugged in SL1 would wait for approval after `DRIVER_READY` |
| Port reset at start-up | **not done** | would disconnect devices attached at boot |
| EEPROM writes | let the EEPROM control register (route, capability + 4, one dword, switch space) through; up to 0.1.0 it was 8 dwords, see [§10](#10-audits) | shadowing them hides device DROMs, so System Information shows no device names; Linux reads DROMs the same way |
| Sleep | unload the ICM after Apple's controller `lateSleep`, redo the handshake before `earlyWakeScan` / `wakeScan`, clear the shadow | keeps the ICM in the "no driver" state during sleep, which is the state that already worked |
| Titan Ridge | refused (Alpine Ridge allow-list) | different `DRIVER_READY` response layout |
| Late hook installation | if no scan has passed through after 10 s, handshake and rescan ourselves (up to 3 times) | otherwise a Lilu hook installed after Apple's first scan would leave the root switch missing for good |
| Structure offsets | none in the translation path; only exported functions | survives layout changes; a missing symbol disables the plugin |

## 8. Hypotheses before the first boot

| # | Hypothesis | Evidence that would confirm it | If wrong |
|---|---|---|---|
| H1 | The ICM ignores host reads until `DRIVER_READY`; this explains Rx = 0 | `ICM State = ready`, ICM responses and read responses counted | the receive ring itself is broken: a different problem |
| H2 | The ICM runs in CM mode (opmode 3) with `ICM_EN` set | `FW Mode`, `FW_STS` in the IORegistry | the controller is not ICM-managed and the plugin is unnecessary |
| H3 | Real reads plus shadowed writes are enough for Apple to enumerate the root router and its ports | `IOThunderboltSwitchType3` with port children; no endless polling in the trace | add per-register exceptions or tune auto-unpin |
| H4 | Hot-plug and sleep keep working after `DRIVER_READY` | repeated plug / sleep cycles with and without a device | bisect with `-tbxnoallowall`, `-tbxnoapprove` |
| H5 | Apple's PCIe adapter drivers do not fight ACPI hot-plug | no panic, PCI devices appear and disappear normally | block those kexts in OpenCore |
| H6 | Lilu installs the hooks before Apple's first scan | log order `hooks installed` → `IOThunderboltController` → `[scan] ICM ready` | rely on the kick fallback |

## 9. Test rounds on hardware

Every round was booted, exercised (cold boot, hot-plug, unplug, sleep / wake, reboot with a device)
and captured with `tools/collect.sh`.

| Round | Build | What was observed | Root cause | Change |
|---|---|---|---|---|
| 1 | pre.2 | the kernel refused to load the kext | `OSBundleCompatibleVersion` 1.0.0 > `CFBundleVersion` | version taken from the build; `build.sh` now enforces the rule |
| 2 | pre.2 | handshake OK, `IOThunderboltSwitchType3` created, HAL Tx 14 / Rx 14 instead of 8 / 0. **H1 confirmed** | – (published counters were a stale snapshot) | pre.3: periodic publishing, lifecycle `Log` |
| 3 | pre.3 | Apple's writes to the root router failed after 4 retries each; no ports enumerated | a response carries the **responder's upstream port** (5), not the requested port (0); Linux skips that field too | pre.4: address matching ignores the port; responses matched to the single in-flight request |
| 4 | pre.4 | System Information shows the bus, Intel, UID, firmware 33.0 and the port; HAL 3332 / 3332, no error responses. **H3 confirmed** | EEPROM window did not check the config space (not triggered) | pre.5: window limited to switch space; per-write log |
| 5 | pre.5 | hot-plug and unplug work, the NVMe disk appears (**H4, H5 confirmed for plug**); but with the device attached Apple's `Generation` stays −1 and System Information loses the bus details; sleep entry takes 11 s | unknown | pre.6: logging-only hooks on scan counters and Apple's sleep sequence |
| 6 | pre.6 | root causes found (see below) | ① Apple waits for a PCI bridge that does not exist; ② GO2SX is signalled before the ICM is unloaded | pre.7 |
| 7 | pre.7 | `Generation` never −1 again, the device is listed; `lateSleep` 11.1 s → 0.16 s | – | – |
| 8 | pre.7 | rebooting with the device attached: no root switch; Domain UUID differs every boot | ICM still enumerating at power-on; Apple generates a random UUID when firmware provides none | pre.8: root switch retries; derived Domain UUID |
| 9 | pre.8 | reboot with the device: root switch after 2 retries, device listed; unplug normal | – | – |
| 10 | 0.1.0 | boot, reboot, hot-plug, reboot with the device (2 retries, as before), sleep / wake with the device; Domain UUID identical across boots | – | release |
| 11 | 0.2.3 | first run on macOS 26.7.5: handshake, bus, hot-plug, unplug, sleep / wake without a device and with the X5 all normal; no ICM command failures, no CRC errors | – | – |
| 12 | 0.2.3 | cold boot on 26.7.5 with the device attached: root switch only on the 4th of 5 retries | the connection manager's own read command still waits 50 ms per try (see 9.5) | 0.2.4: retry by time |
| 13 | 0.2.4 | the same cold boot: 4th retry again, now with 2.4 s to spend; device listed at 40 Gb/s; a boot without a device is normal too | – | release |

Rounds 14–21 are about networking: see [9.6](#96-thunderbolt-networking-rounds-1421).

Rounds 1–10 ran on macOS 15.8.3, rounds 11–21 on macOS 26.7.5. 0.2.2 (the audit fixes alone) and 0.2.3 are internal
builds; 0.2.2 was never booted by itself, so its fixes had their first hardware test in round 11.

### 9.1 What the shadow actually caught (round 5)

With per-write logging, all 13 writes Apple makes to the root router at boot were visible. Most wrote
the value already in the hardware (mask 0). The others set a plug-events-delay bit, a vendor
capability enable bit and link-controller bits, and one sequence wrote a 4-character command word,
a parameter and a doorbell into the router's IECS mailbox. Apple then polled the command word waiting
for the firmware to clear it; after 32 reads of its own value the auto-unpin handed the register back
to the hardware, Apple read 0 and treated the command as done. The command never reached the
hardware, exactly as intended.

### 9.2 `Generation` stuck at −1 (rounds 5–7)

- System Information's Thunderbolt reporter retries for 15 s while the controller's `Generation` is −1
  and then omits the switches. `Generation` is −1 while any scan counter is held.
- The logging hooks showed the controller scan count returning to 0 normally, but a *client* scan count
  taken by `AppleThunderboltPCIUpAdapter` on the device was released only on unplug.
- In the extracted PCIe adapter drivers: the up-adapter's path routing waits until every PCIe down
  adapter upstream is *activated*; a down adapter activates only after it has found its own PCI bridge.
- Host adapter 6 maps to PCI device 1 and was active. Host adapter 7 maps to PCI device 4, but behind
  the upstream bridge of this single-port JHL6340 only devices 0, 1 and 2 exist. Adapter 7 could never
  activate, so the up-adapter waited forever.
- Fix: when Apple reads the type of a host down adapter whose bridge is missing, report it as unused.
  The device's up-adapter then finds the tunnel the ICM already built, enables its adapter and releases
  the scan count in about 0.34 s.

### 9.3 Sleep entry took 11 s (rounds 5–7)

- `AppleThunderboltNHIType3::lateSleep` starts with `signalGo2Sx()`, a write of `(2 << 1) | 1` to the
  PCIE2TBT mailbox, and only then lets the bus driver and TBICMBridge do their sleep traffic.
- From the moment GO2SX is signalled the ICM stops answering: 116 requests × 4 retries, then
  `SAVE_DEVS` / `DRV_UNLOADS` time out. The system log showed `lateSleep took 11117 ms`.
- Linux does the opposite: unload the ICM first, signal GO2SX last.
- Fix: hold Apple's `signalGo2Sx()` while the ICM is loaded, unload the ICM, then send GO2SX right before
  Apple's `waitForOk2Go2Sx()` (or when `lateSleep` returns). Result: no unanswered request,
  `SAVE_DEVS 0x0 DRV_UNLOADS 0x0`, OK to GO2SX in a few milliseconds, `lateSleep` 159 ms.

### 9.4 Reboot with a device attached (rounds 8–9)

- `DRIVER_READY` succeeded at 1.71 s, Apple's eight reads of the root router went unanswered until
  2.42 s, and the ICM reported the boot-attached device at 2.49 s: it was busy for 75 ms longer than
  Apple waited. Later rescans never retry the root switch.
- `createRootSwitch()` creates the NHI port only on its first call, keeps it on failure and clears the
  port's busy state. A retry must therefore set the port busy again, call the original and clear busy
  only if it fails again, exactly mirroring Apple's first call.
- Fix: up to 5 retries about 0.8 s apart (about the 5 s Linux waits), only while the ICM is alive.
- Domain UUID: `IOThunderboltLocalNode` inherits `ThunderboltUUID` from the registry or generates a random
  one. TBICMBridge now sets a machine-derived value on the NHI when none exists.

### 9.5 macOS 26 (rounds 11–13)

macOS 26.7.5 ships IOThunderboltFamily 9.3.3 and AppleThunderboltNHI 7.2.81, the same version numbers as 15.8.3, but
different binaries. Comparing the two showed:

- `IOThunderboltController::lateSleep()` became `lateSleep(bool)`. `AppleThunderboltNHI::lateSleepInternal()`
  still calls it at the same point, always with false. Without the new form the core hooks fail and the plugin stays inactive.
- The default command timeout went from 100 ms to 50 ms per try, so one command (four tries) waits 200 ms
  instead of 400 ms. TBICMBridge sets it back right after a command is initialised.
- Error responses are matched to their route more strictly. Nothing to change.
- The other functions the plugin needs exist under the same names; the logic for sending, receiving, CRC,
  EEPROM access, the GO2SX order and PCIe adapter matching is unchanged.

Round 12 showed a gap in the timeout fix. `createResources()` builds the connection manager's read command
before `poweredStart`, when it is not yet known that the ICM is running, so that command keeps its 50 ms. It is
the very command that reads the root router. Five retries were then worth about 1.2 s instead of 2.4 s, and
the root switch appeared 805 ms after `DRIVER_READY`. Retrying by time gives macOS 26 the same margin as macOS 15.

### 9.6 Thunderbolt networking (rounds 14–21)

The other computer was a Windows 10 notebook. All builds are test builds of 0.3.0; the last one is the release.

| Round | What was observed | Cause | Change |
|---|---|---|---|
| 14 | both computers find each other, but every login of the peer fails with `0xe00002bc` | the NHI port's highest HopID is 0: the DROM marks adapter 5 as disabled, so Apple never reads it | set the limit from the NHI's ring count |
| 15 | our own login never completes, although the peer accepts it | for the same reason Apple addresses the NHI as port 0, where there is nothing | fill in the number the router uses for itself |
| 16 | Apple times out on exactly these requests | Apple compares the port in the answer, which now said 5 | put port 0 back into the answer |
| 17 | network up, but only 75 MB/s to the PC | end-to-end flow control on the transmit ring lets about 20,000 frames/s through | off for sending |
| 18 | 11 Gb/s to the PC; re-plug, sleep, cold boot and the X5 are fine | – | – |
| 19 | no gain from a guess about Apple's register reads; after a restart the link stays down | the firmware does not mark an old connection after a restart, only after a power-off | at boot, reset the lanes with or without the mark |
| 20 | restart works; four shortcuts, switched while data was flowing: 11.9 → 15.3 Gb/s | two of the four carry the whole gain | keep those two |
| 21 | the release: link after restart, re-plug and sleep, X5 speed and checksum | – | release |

Finding the limit of the sending side took several wrong turns, which is why the steps are listed:

- A slow PC, `curl` and packet loss were each suspected first. Thirteen times fewer losses changed the speed by 4 %.
- An unlimited UDP stream does not wait for the other side. The send queue stood full and 11.8 Gb/s left the Mac, so the
  limit was here.
- Packets of 8100 and 8300 bytes need two and three frames. The speed dropped by a quarter: the cost is per frame.
- Apple's trace points (`tools/ringtrace.py`) showed the transmit ring almost empty: the controller waited for the CPU.
- What exactly the CPU did was then guessed, wrongly (round 19). Kernel samples (`tools/cpuprofile.py`) gave the answer at once:
  copying 26 %, queue locks 17 %, looking for an IOMMU mapper 12 %, rebuilding the DMA object 12 %.
- Remembering the missing mapper looked as good as the others in the samples and gained nothing when measured, so it is
  not in the release. (That measurement was void, see 9.7.)

### 9.7 The other direction (0.3.1 and 0.3.2)

An independent review of the networking code led to 0.3.1: six fixes for rare moments, such as a cable pulled while its lanes
are about to be reset. They are listed in the [changelog](../CHANGELOG.md).

Up to then only Windows had been at the other end, and 8.25 Gb/s was the best the Mac had received. The same notebook with
Ubuntu sent 12.4 Gb/s to 0.3.1: Windows had been the limit, not the Mac. Kernel samples of the receiving side then showed:

- Apple's receiving thread was busy 85 % of the time. Rebuilding the DMA object took 22 % of its work and searching for an
  IOMMU 16 %, both useless without one.
- The receive ring was nevertheless empty after nearly every frame. In that recording the other computer or the link set the pace, so the
  samples promised less CPU time, not more speed.

The search for the IOMMU had been tried for 0.3.0 and dropped as useless. That test had hooked
`IOThunderboltController::copyMapper()`, which the two queues never call: they have a `copyMapper()` of their own. Hooked in the
right place, it is worth 1.4 Gb/s of what leaves the Mac.

Each shortcut was then switched off by itself while data was flowing (two rounds of 3 s, Ubuntu at the other end):

| | sending, UDP without limit | receiving, 1 TCP connection | kernel CPU while receiving, of one core |
|---|---|---|---|
| all on | 14.7 Gb/s | 12.1 Gb/s | 99 % |
| without 1, DMA object when sending | 13.6 Gb/s | – | – |
| without 2, locks of empty queues | 13.5 Gb/s | – | – |
| without 4, DMA object when receiving | – | 12.4 Gb/s | 117 % |
| without 8, search for an IOMMU | 13.3 Gb/s | 12.0 Gb/s | 116 % |
| all off, Apple's way | 10.9 Gb/s | 11.8 Gb/s | 141 % |

As expected, receiving did not become faster; the differences between 11.8 and 12.4 Gb/s are chance. With TCP the gain in sending
shrinks to 7 % for one connection and disappears in the scatter for four.

### 9.8 The second lane (0.4.0)

With a Linux computer at the other end a fault showed up that Windows had never caused: whatever was plugged in next, a Samsung X5,
came up on the second lane only and dropped out again and again. It took the internal builds 0.3.3 to 0.3.11 to get rid of it.

**What was tried.** A bad contact and the orientation of the plug were ruled out. Telling the firmware another HopID did not cure it.
0.3.6 could leave out or change single steps of the connection and keep all registers of the
router for a comparison; nine rounds did not find the cause. What was certain: it takes an approved network path, waiting 160 s
does not help, and a restart of the Mac with an empty connector does. Why the chip does it is still not known.

**From a restart to a power cut.** Comparing registers had led nowhere, and the way out was a different question. Radahn93 asked whether the
fault could be cured from the Mac's side alone: cut the controller's power, with the plugin standing in for the ACPI method `RTPC` that
the NUC lacks, so that Apple's drivers stop by themselves first. Before any code was written, a restart with an empty connector showed
that a fresh start is all the chip needs. Disassembly showed that Apple's drivers already know how to let go of this chip: once they have
stopped, they call `RTPC(0)` themselves, which means "I am done, the power may go". A Mac has this method and the NUC
does not.

| Build | What was tried | Result |
|---|---|---|
| 0.3.7 | bring all drivers to that point and back, power left on | the whole PCI tree sleeps and comes back; the fault stays |
| 0.3.8 | the same, and cut the power for 3 s in between | chip starts afresh, **fault cured, 2 of 2** |
| 0.3.9 | do it by itself once the computer is unplugged | as hoped, also with a sleep, a restart or a plug at a bad moment; one bug, see below |
| 0.3.10 | wait for the real sleep of the controller | the bug is gone, shown in the same situation |
| 0.3.11 | after USB or a display: reset once they are out | works after a USB disk; released as 0.4.0 |

**Two bugs that only the hardware showed:**

- The first build of 0.3.8 could not read one firmware setting. Apple's `evaluateObject()` refuses names of more than four characters,
  and the simulated kernel of the tests did not. The plugin now calls ACPICA itself, and the simulation refuses them too.
- After Ubuntu had restarted while connected, something woke the controller just as Apple's idle timer fired. Apple then lets
  the controller sleep at the second attempt. 0.3.9 did not unload the ICM there, cut the power all the same, and the connector stayed
  dead until a restart. Now
  the ICM must have been unloaded for this very sleep, otherwise the power stays on.

**What is left.** If the other computer restarts while connected, it returns with the same fault (Ubuntu) or does not log in again
(Windows). With the plug in, the board powers the chip itself, so there is nothing the Mac can cut: the cable has to come out.

### 9.9 Less waiting, and the other direction (0.4.2)

**Where 23 seconds went.** 5 s until the connector counts as empty, 10 s of Apple's idle timer, 3 s without power, 3 s for the chip's firmware,
and about 1.5 s for the drivers. The first and the fourth are needed. The length of Apple's timer turned out to be a field that is read
anew at every start, so a round can shorten it and put it back.

| Idle timer / without power | Connector usable after the unplug | Chip started afresh |
|---|---|---|
| 10 s / 3 s | 22.5 s | yes |
| 2 s / 3 s | 17.2 s | yes |
| 2 s / 1 s | 14.9 to 15.3 s | yes, each of 5 times after a computer |

The estimate for the second line had been 14.6 s. The chip did not lose its power when it was told to, 7.2 s after the unplug, but only
10.0 s after it. In a round that ran later, after a USB disk, it was off at once. In all earlier rounds the switch had come after 15 s, so
nobody had seen it. About 15 s is therefore as short as this gets.

**A fault found on the way.** For the last test Ubuntu was plugged in right after the X5, and could not reach the Mac. Its counters showed that
it received what the Mac sent; the Mac had received nothing. A second try after the X5 failed the same way; after a reset it worked.
It is the fault of 9.8 the other way round, and the same reset cures it. Because few people need that and everyone would have to wait after
every unplug, Radahn93 decided that it stays off unless asked for. Radahn93 also suggested to recognise Linux when it is plugged in, and to
decide then. It can be recognised within about 3 s, but with the plug in the power cannot be cut any more.

## 10. Audits

**Audit 1 (pre.9)**: every source file re-read line by line. No crash or hardware write leak was found;
seven issues were fixed (late ICM response racing a timed-out carrier, retries while the ICM is dead,
stale shadow timestamps, needless timers, silent failure paths). Diagnostics were switched off by
default so a normal user gets only counters and the lifecycle log.

**Audit 2 (0.1.0)**: every hook checked against Apple's binary in a decompiler.

- Return types of all wrappers match Apple's functions (for example `NHIType3::lateSleep` is `void`,
  `checkPacketUnderSizeLimit` returns a bool, `signalGo2Sx` returns 0). One wrapper
  (`IOThunderboltEEPROM::setCapabilityOffset`) returned a value where Apple's returns `void`; harmless,
  but corrected.
- `IOThunderboltPort::setBusyState` exists only in the base class, so calling it by symbol is correct.
- Root switch retries read two fields of the connection manager by offset; replaced by Apple's
  exported `getNHIPort()` / `getRootSwitch()` plus a class check, so a layout change on another macOS
  version cannot hand a garbage pointer to Apple.
- Privacy: the Domain UUID had been an XOR of the system-id with a constant visible in the source,
  hence reversible. It is now a SHA-1 name-based UUID (version 5 layout), implemented inside the kext so
  no new kernel symbols are needed and checked against 16 reference vectors. Kernel pointers were
  removed from the IORegistry log, which every user can read.
- Concurrency: one probe path took no lock; it now uses the handshake lock.
- Escape hatch: the plugin no longer starts in Safe Mode.

**Audit 3 (after 0.1.0, fixed in 0.2.4)**: a fresh review of the code against Apple's binary and Linux.

- **A write leak.** The EEPROM window covered 8 registers, although Apple's EEPROM code only ever writes one
  of them (capability + 4). Its neighbour, capability + 1, is the plug-event mask, and `enablePlugEvents()`
  writes it. In two pairs of captures without a device, `Writes Passed` rose from 1906 to 1908 over one sleep / wake cycle: off
  before sleep, on after wake. Passed writes were counted but not logged, so nobody had noticed. Linux does not touch
  this register in ICM mode.
- **Hot-plug did not depend on that leak.** Unplug events also arrived in a capture where no write had reached
  the hardware, because the ICM detects plugging by itself. After the fix, hot-plug and unplug were
  confirmed on hardware in round 11.
- Six more findings: windows that outlived their device, responses used without a CRC check, passing
  conditions remembered for good, ICM responses accepted before their command code was compared, work still
  running after shutdown, and a possible hang when sleep meets a handshake.
- The findings became checks in `tests/`. The same set passes 13 of 37 on 0.1.0 (the 13 that describe existing
  behaviour) and 37 of 37 with the fixes; the macOS 26 work added 8 more.

## 11. How results were verified

- **Counters must agree.** TBICMBridge's TX / RX counts were compared with the HAL's own statistics
  in every round (for example 3332 / 3332).
- **Apple's own state.** `IOThunderboltSwitch` objects in the registry, `Generation`, System
  Information output, `lateSleep took … ms` in the system log.
- **Symbols.** Every build lists its undefined symbols; each was matched against the exports of the
  kernel, Lilu and IOPCIFamily. 0.1.0 uses exactly the same 338 external symbols as the
  hardware-tested pre.8; 0.2.4 adds two (`IOLockTryLock`, `version_major`), 0.3.0 one more (`memcmp`), 0.3.2 none, 0.4.0 fourteen, 0.4.2 none.
- **Reproducible builds.** Two builds of the same source differ only in the linker-generated
  `LC_UUID`.
- **Version rules.** `build.sh` fails if `OSBundleCompatibleVersion` exceeds `CFBundleVersion`, the
  mistake that kept the first test build from loading.

## 12. Lessons learned

- A Thunderbolt response's port field names the responder's port; never match it against the request.
- Each swallowed write must be completed exactly once, whatever arrives late.
- Apple's stack assumes Mac hardware: one PCI bridge per PCIe down adapter, the OS as connection
  manager, GO2SX as the first step of sleep. Each assumption had to be found in the binary and
  satisfied at the narrowest point.
- Release-build code paths differ from debug ones: `fakePlugEvent` panics.
- Review the packaging (Info.plist) as carefully as the code.
- Prefer exported accessors over field offsets, even when the offsets are verified for one version.
- Anything derived from hardware identifiers and shown to the user must not be reversible.
- Log what is let through, not only what is blocked: an exception that is only counted hides its own mistakes.
- The same version number does not mean the same binary. Compare the code on every macOS release.
- Measure where the time goes before changing anything, and measure every change by itself.
- "No effect" may mean that the change never ran. Count how often a hook is used before believing its measurement.
- Code that never runs on Apple's hardware is untested code: "no IOMMU" was such a case.
- A simulation is only as strict as its author. When the hardware refuses something that the tests allowed, correct the simulation as well.
- If the cause stays hidden, ask what cures the fault and whether that can be had for less.

## 13. Open questions

- Titan Ridge and other controllers: different `DRIVER_READY` layout.
- Security levels SL2 / SL3 (key-based approval) are not implemented.
- Docks and daisy chains: the "hidden adapter" fix currently looks only at the host router.
- Networking has been tested with one notebook only (Windows and Ubuntu). Open: another Mac, two peers at once, transfers of hours,
  and whether the firmware can bond both lanes between two computers.
- Why the chip uses only its second lane after a Linux computer (9.8), why a Linux computer is not heard after a Thunderbolt device (9.9), and whether other boards can cut its power.
- Without flow control for sending, single connections can stall when several run in parallel to a slower peer.
- Commands that Apple sends through a router's IECS mailbox are shadowed, not delivered; no side effect
  has been observed, but USB-C power-delivery behaviour is where to look if one appears.
- When Apple sets a single enable bit in a register full of read-only status bits, those bits stay
  pinned until auto-unpin (about 0.3 s per device plug); a per-register read-only mask would avoid it.

## Appendix: key addresses

Unslid addresses in macOS 15.8.3 (24H241), for orientation only.

| Symbol | Address |
|---|---|
| IOThunderboltControlPath::checkPacketUnderSizeLimit | 0xffffff8002a4c0f2 |
| IOThunderboltControlPath::rxCommandCallback | 0xffffff8002a4a000 |
| IOThunderboltControlPath::completeCommand | 0xffffff8002a4a3b6 |
| IOThunderboltControlPath::submitRequestQueueWorkToTransmitter | 0xffffff8002a496e2 |
| IOThunderboltControlPath::submitResponseQueueWorkToTransmitter | 0xffffff8002a4997c |
| IOThunderboltControlPath::fakePlugEvent (panics in release) | 0xffffff8002a4bcdc |
| IOThunderboltConnectionManager::scan / rescan / wakeScan / earlyWakeScan | 0x…a456fe / a45d96 / a453ba / a44d4c |
| IOThunderboltConnectionManager::createRootSwitch | 0xffffff8002a468ce |
| IOThunderboltConnectionManager::startRescan | 0xffffff8002a45a96 |
| IOThunderboltController::poweredStart / lateSleep / systemWillShutdown | 0x…a294e6 / a2ca5c / a2e3c8 |
| IOThunderboltController::createSwitchForDeviceHeader | 0xffffff8002a2f990 |
| IOThunderboltConfigReadCommand::prepareForExecution | 0xffffff8002a4cb78 |
| IOThunderboltConfigWriteCommand::prepareForExecution / processResponse | 0x…a5082c / a50b40 |
| IOThunderboltSwitch::listenerCallback / processPlugEvent | 0x…a77c4e / a78332 |
| IOThunderboltEEPROM::setRouteString / setCapabilityOffset | 0x…af796c / af781e |
