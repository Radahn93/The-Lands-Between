# The Lands Between

English | [简体中文](README.zh-CN.md)

[![License: BSD-3-Clause](https://img.shields.io/badge/license-BSD--3--Clause-blue.svg)](LICENSE)
![macOS 14, 15 and 26, x86_64](https://img.shields.io/badge/macOS-14%20%2F%2015%20%2F%2026%20x86__64-lightgrey.svg)
![Lilu plugin](https://img.shields.io/badge/Lilu-plugin-orange.svg)
![Status: experimental](https://img.shields.io/badge/status-experimental-yellow.svg)

**The Lands Between** is the home of **TBICMBridge**, a Lilu plugin that lets macOS's own Thunderbolt
stack run on an Intel Alpine Ridge controller while the controller's firmware connection manager (ICM)
stays in charge.

> [!WARNING]
> Experimental kernel extension, developed and tested on one machine. It patches Apple kernel code
> at run time. Keep a known-good EFI on a USB stick before you try it.

**New in 0.4.2** ([changelog](CHANGELOG.md)):

- **Shorter wait:** after another computer, the connector can be used again about 15 s after the unplug instead of 23 s.
- **New switch for Linux:** a Linux computer plugged in right after a Thunderbolt device had a network in one direction only. A
  [reset in between](#from-a-thunderbolt-device-to-a-linux-computer) cures that. Off by default.

**Since 0.4.0:**

- **Fixed:** after a Linux computer, the next Thunderbolt device came up on one lane only and could drop out again and again. The
  plugin now [resets the chip](#chip-reset-after-another-computer) by itself, without a sleep or a restart. Needs the boot-arg
  `-tbxrtpc`, NUC8i5BEK only.
- [Thunderbolt networking](#thunderbolt-networking) is a regular feature now. It still needs the boot-arg `-tbxbridge`.
- **Known limit:** unplug the cable before the *other* computer restarts, otherwise the network does not come back.

## Contents

- [Why "The Lands Between"](#why-the-lands-between)
- [The problem](#the-problem)
- [The idea: translate, don't take over](#the-idea-translate-dont-take-over)
- [The direction came from a person](#the-direction-came-from-a-person)
- [Development approach](#development-approach)
- [Status](#status)
- [Thunderbolt networking](#thunderbolt-networking)
- [Chip reset after another computer](#chip-reset-after-another-computer)
- [Speed](#speed)
- [Requirements and limits](#requirements-and-limits)
- [Install](#install)
- [Boot arguments](#boot-arguments)
- [Diagnostics](#diagnostics)
- [Build from source](#build-from-source)
- [Repository layout](#repository-layout)
- [Contributing](#contributing)
- [Credits](#credits)
- [License](#license)

## Why "The Lands Between"

In *Elden Ring*, the Lands Between is the world where the whole story unfolds. The name describes
what this project does: it lives on the border between two rulers. On one side, Apple's
IOThunderboltFamily believes it is the connection manager; on the other, Intel's ICM firmware
actually controls the hardware. Neither is overthrown. TBICMBridge stands in the land between them
and translates, so each side keeps believing it is in charge.

The project is called The Lands Between. The kext inside keeps its technical name, **TBICMBridge**
(Thunderbolt ICM Bridge), so the boot arguments (`-tbx…`), the IORegistry key and the OpenCore entry
stay short and stable.

## The problem

On a real Mac the Thunderbolt controller runs without firmware connection management: macOS itself
is the connection manager. On most PCs (Intel NUCs, many desktop boards) the Alpine Ridge controller
boots with Intel's ICM firmware in charge. macOS sends its first control packet, never gets an
answer, and System Information says *"Thunderbolt/USB4: No drivers are loaded"*. PCIe devices still
work because the ICM builds the tunnels, but macOS never sees the bus, its ports or the devices.

## The idea: translate, don't take over

Neither side is replaced. The ICM keeps doing the real work (tunnels, link management) and Apple's
IOThunderboltFamily keeps believing it is the connection manager. TBICMBridge sits on the control
channel between them and **only translates**:

| Apple's IOThunderboltFamily does | TBICMBridge does |
|---|---|
| reads router / adapter config space | passes the read to the hardware unchanged |
| writes config space (paths, hop tables, adapter enables, TMU, LC …) | keeps the write away from the hardware and records the bits Apple changed in a shadow copy, so Apple reads back what it wrote |
| sends Reset / CM override / Prepare-to-sleep | completes them itself as successful |
| waits for plug events | turns ICM *device connected / disconnected* events into an Apple rescan |
| knows nothing about the ICM | performs the ICM handshake (`DRIVER_READY`) and unloads the ICM before sleep and shutdown |

```mermaid
flowchart LR
    A["Apple IOThunderboltFamily<br/>(software connection manager)"] -->|control packets| TX["TBICMBridge<br/>TX hook"]
    TX -->|"reads, writes turned into reads,<br/>ICM commands"| NHI["NHI ring 0"]
    NHI --> ICM["Intel ICM firmware<br/>(real connection manager)"]
    ICM --> NHI
    NHI -->|"responses, ICM events"| RX["TBICMBridge<br/>RX hook"]
    RX -->|"read data with shadow applied,<br/>completed writes, rescans"| A
```

Tunnels stay with the ICM. PCIe hot-plug keeps going through your existing ACPI hot-plug setup.

## The direction came from a person

What this project should do, and the ideas that decided the outcome, came from
[Radahn93](https://github.com/Radahn93), who owns the machine and ran every test on it:

| The direction Radahn93 set | What became of it |
|---|---|
| **Let both managers live.** Neither switch the ICM firmware off nor let Apple's software manager take over. Hook the functions through which Apple's driver sends and receives its control packets: reads go to the hardware, writes into a shadow copy, tunnels stay with the ICM, and its plug events are translated for Apple. The two must not disturb each other on the channel they share | the whole kext: [the idea](#the-idea-translate-dont-take-over) above and the two hooks that see every packet. ICM commands ride on Apple's own command objects, so both sides use one queue |
| **Networking between two computers** as the next goal, and later the question whether the low speed was the driver's fault | [Thunderbolt networking](#thunderbolt-networking) on the same principle, with Apple's own driver. For sending it was: 11.9 became 15.3 Gb/s (UDP) |
| **Cut the controller's power, but let Apple's drivers stop by themselves first.** On a Mac they call the ACPI method `RTPC` when they have stopped, which means "I am done, the power may go". The NUC lacks it, so the plugin fills that gap and cuts the power in the pause. Only from the Mac's side, without touching the other computer | the [chip reset](#chip-reset-after-another-computer): the plugin lets Apple's drivers get to the point where they call `RTPC`, cuts the power only when all of them have stopped, and wakes them when it is back |
| **First prove that a restart cures the fault,** before any code is written for it | the test that showed that the chip only needs a fresh start |
| **Only for Thunderbolt.** A USB device or a display on the same connector must never lose its power | the strictest rule of the reset. Radahn93 also noticed that the fault was still there after a USB disk, so the reset now follows once the disk is out |

Claude turned these directions into a driver: it found the functions in Apple's binaries, worked out the protocol, wrote the code, the
tests and the documents, and audited them. The idea of a kext that only translates goes back to nullmoth's nvidia-macos-driver.

## Development approach

The project was built evidence-first: find exactly where Apple's stack stops, read Apple's binary
instead of guessing, change as little as possible, and let the hardware confirm or reject one
hypothesis at a time. The full account, with every test round, is in
[docs/DEVELOPMENT.md](docs/DEVELOPMENT.md).

1. **Find exactly where it stops.** Apple's drivers load and the controller object exists, but no
   router object is ever created, and the NHI reports 8 packets sent and 0 received. Those 8 packets
   are Apple's first read of the root router header plus retries. Linux's ICM driver explains why:
   the ICM answers the host only after a `DRIVER_READY` command, which Apple's stack never sends.
2. **Read Apple's code, not guesses.** Since macOS 11 the drivers exist only inside the boot kernel
   collection. [`tools/kcextract.py`](tools/kcextract.py) extracts a single kext from it with chained
   fixups resolved and kernel symbols attached, so a disassembler shows IOThunderboltFamily with its
   9,251 C++ symbols. Every hook point, packet field and function signature used here comes from that
   code.
3. **Hook the narrowest points.** All of Apple's control traffic passes
   `IOThunderboltControlPath::checkPacketUnderSizeLimit` (after a frame is built, before it is queued)
   and `IOThunderboltControlPath::rxCommandCallback`. Two hooks see every packet; the rest of Apple's
   stack runs unmodified.
4. **Change as little as possible and fail safe.** Reads stay real. A write becomes a read of the same
   address plus a per-bit shadow. ICM commands ride on one of Apple's own command objects, so they
   queue with Apple's traffic instead of competing for the ring. The translation uses no structure offsets, every Apple
   function resolved by name; if anything is missing the plugin stays in pass-through and macOS
   behaves as if it were not installed.
5. **One hypothesis per test round, with the evidence built into the driver.** Counters, a lifecycle
   log and an optional packet trace are published in the IORegistry, and
   [`tools/collect.sh`](tools/collect.sh) captures a round. Each round confirmed or rejected one
   hypothesis and produced one fix, for example: write responses carry the responder's port, not the
   requested one; Apple waits for a PCI bridge that the single-port controller does not have; Apple
   signals GO2SX before the ICM is unloaded; at power-on the ICM is still busy with an attached device.
6. **Audit against the binary.** Two audits before 0.1.0 checked every wrapper's signature against
   Apple's code, replaced fixed offsets with Apple's accessors, removed kernel pointers from
   user-readable output, and made the derived Domain UUID irreversible. A third one after the release
   found a register write that still reached the hardware; 0.2.4 fixes it.

Technical reference (hook table, translation rules, sleep sequence, boot-time injection chain):
[docs/DESIGN.md](docs/DESIGN.md).

## Status

| | |
|---|---|
| Machine | Intel NUC8i5BEK (Bean Canyon), SMBIOS `Macmini8,1` |
| Controller | Alpine Ridge C 2C / JHL6340 (NHI `8086:15d9`) |
| macOS | 26.7.5 (25G450) with 0.2.4, 0.3.0, 0.3.2, 0.4.0 and 0.4.2; 15.8.3 (24H241) with 0.1.0. Both ship IOThunderboltFamily 9.3.3 and AppleThunderboltNHI 7.2.81, but the binaries differ |
| Boot loader | OpenCore with Lilu 1.7.2 ([example config](examples/README.md)) |
| Device | Samsung Portable SSD X5 (Thunderbolt 3) |
| Other computer | a notebook with Thunderbolt 3, running Windows 10 (0.3.0, 0.4.0, 0.4.1) or Ubuntu with Linux 7.0 (0.3.1, 0.3.2, 0.4.0 to 0.4.2) |

Verified on macOS 26.7.5 on 2026-12-31 and 2027-01-01 with `-tbxbridge -tbxrtpc`, for the
[chip reset](#chip-reset-after-another-computer). Builds other than 0.4.2 are internal ones made on the way (0.4.0 has the same machine
code as 0.3.11). "Fault" means that the X5 comes up on the second lane only:

| Test | Build | Result |
|---|---|---|
| Ubuntu, then the X5 (fault), then a reset on request, then the X5 again | 0.3.8 | cured, 2 of 2: both lanes, no drop |
| Ubuntu unplugged, nothing done by hand | 0.3.9 | the reset starts after 5 s, the connector is usable 23 s after the unplug, the X5 is fine |
| the same with the shorter times | 0.4.1, 0.4.2 | the connector is usable 15 s after the unplug, the X5 is fine, 3 of 3 |
| X5 unplugged, Ubuntu plugged in, no reset in between | 0.4.1 | both lanes, but the network works in one direction only, 2 of 2 |
| the same with a reset in between | 0.4.2 | the network works both ways (one run) |
| X5 unplugged, new switch off / on | 0.4.2 | off: no reset; on: reset after 5 s, the connector is usable after 15 s, the X5 is fine |
| X5 plugged in 4 s after Ubuntu, before the reset | 0.3.9 | fault; 5 s after the X5 is unplugged the reset follows, then it is fine |
| X5 plugged in while the power is off | 0.3.9 | fine |
| sleep / wake, and restart of the Mac, asked for during a reset | 0.3.9 | fine; the sleep waits 4.4 s |
| Ubuntu plugged in again after a reset | 0.3.10 | network back: 12.9 to 13.3 Gb/s out, 10.1 to 10.2 Gb/s in |
| USB SSD plugged in after Ubuntu | 0.3.11 | no reset while it is in; 5 s after it is out the reset follows, the X5 is fine |
| Windows 10 unplugged | 0.3.11, 0.4.1 | reset as expected, 7 of 7 |

Not tested: the reset with a display on the connector, on another board than this NUC's, or on another macOS than 26.7.5; a sleep of
several hours after it. With the shorter times of 0.4.2 also not repeated: a sleep or a restart of the Mac during the reset, and a
computer that had restarted while connected.

Verified on macOS 26.7.5 with 0.3.2 and with 0.3.1, the internal build before it, always with `-tbxbridge` set:

| Test | Build | Result |
|---|---|---|
| restart with the Ubuntu notebook connected | 0.3.2 | link up by itself about 16 s after the start |
| unplug the Ubuntu notebook and plug it in again | 0.3.1 | link up 2.4 s after the plug |
| speed to and from the Ubuntu notebook | 0.3.2 | see [Speed](#speed) |
| X5 plugged in after a cold boot, no other computer in that session | 0.3.2 | normal, 40 Gb/s |
| X5: 8 GiB written and read per run, 4 GiB compared by checksum | 0.3.2 | 2116 / 2719 MB/s; checksum matches |

The tests with Windows below were not repeated with 0.3.2.

Verified on macOS 26.7.5 with 0.3.0, always with `-tbxbridge` set. "Test build" is a build of the same day whose
later changes only concern the speed of sending and the restart:

| Test | Build | Result |
|---|---|---|
| connect the PC, unplug and plug it in again | 0.3.0 | link up 0.55 s after the plug |
| restart with the PC connected | 0.3.0 | link up by itself about 9 s after the start |
| cold boot with the PC connected | test build | the same |
| sleep / wake with the PC connected | 0.3.0 | link back about 1.5 s after the wake |
| X5: plug in, eject, plug in again | 0.3.0 | normal, 40 Gb/s |
| X5: 8 GB written and read, 4 GiB compared by checksum | 0.3.0 | 2130 / 2604 MB/s, as with 0.2.4; checksum matches |
| X5: sleep / wake, cold boot | test build | normal |

ICM command failures and CRC errors were 0. Not tested: 0.3.0 and later without `-tbxbridge` on hardware or on macOS 15
hardware, transfers of several hours.

Verified on macOS 26.7.5 with 0.2.4 and with 0.2.3, the internal build before it (0.2.4 only changes how
long root switch creation is retried):

| Test | Build | Result |
|---|---|---|
| cold boot with the X5 attached | 0.2.3, 0.2.4 | device listed; root switch created on the 4th retry, about 0.8 s after `DRIVER_READY` |
| boot without a device | 0.2.3, 0.2.4 | `ICM State = ready`, bus shown |
| hot-plug and unplug | 0.2.3 | device appears and disappears normally |
| sleep / wake without a device and with the X5 | 0.2.3 | ICM unloaded cleanly each time, device back after wake, unplug after wake works |

ICM command failures and CRC errors were 0 throughout.

Verified on macOS 15.8.3 with 0.1.0. **0.2.4 and later have not been run on macOS 15 hardware**; there they are covered
only by the [user-space tests](#build-from-source):

- System Information shows the Thunderbolt bus (vendor, device name, UID, firmware version, port)
  and the attached device.
- Hot-plug and unplug, also after sleep; Apple's `Generation` counter settles after every change.
- Sleep and wake with and without a device attached; `lateSleep` takes about 0.2 s.
- Rebooting with the device attached (root switch creation retried while the ICM is still
  enumerating).
- A Domain UUID derived from the machine, identical across reboots.

### Screenshots

Without TBICMBridge this page says *"Thunderbolt/USB4: No drivers are loaded"*. With 0.1.0 and a
Samsung Portable SSD X5 attached:

![System Information: Thunderbolt bus with a Samsung Portable SSD X5 attached](docs/images/system-information-device.png)

With no device attached:

![System Information: Thunderbolt bus, no device connected](docs/images/system-information-no-device.png)

UIDs, the Domain UUID and the computer name are masked.

## Thunderbolt networking

With the boot-arg `-tbxbridge`, two computers joined by a Thunderbolt cable reach each other through macOS's own **Thunderbolt
Bridge** (`bridge0`). Without it nothing changes, so those who only use disks can leave it out. Apple's driver does the networking; the plugin supplies what is missing
while the ICM is in charge: finding the peer, the UUID the peer knows this computer by, and the data path, which only the
firmware can set up. How it works is described in [docs/DESIGN.md](docs/DESIGN.md#11-thunderbolt-networking).

It has been tested against **one notebook**. With Windows 10 and with Ubuntu: connecting, unplugging and plugging in again, and a
restart of the Mac. With Windows 10 also: sleep and cold boot of the Mac. Another Mac and two peers at once are untested.

**Before the other computer restarts, unplug the cable, and plug it in again when its desktop is back.** If it restarts while
connected, the network does not come back:

| The other computer | What happens | What helps |
|---|---|---|
| Ubuntu (Linux 7.0) | it returns after about 2 s, but on the second lane only | with `-tbxrtpc`: unplug, wait about 40 s for the [chip reset](#chip-reset-after-another-computer), plug in. Without it: restart the Mac with the cable out |
| Windows 10 | the link stays, but Windows does not log in again | unplugging alone does not help: restart Windows once more without the cable, then plug in |

**If the other computer runs Linux, add `-tbxrtpc` as well.** Otherwise the next Thunderbolt device may come up on one lane only, see
[Chip reset after another computer](#chip-reset-after-another-computer). And if a Thunderbolt device was plugged in before it, read
[From a Thunderbolt device to a Linux computer](#from-a-thunderbolt-device-to-a-linux-computer).

**Large packets.** macOS uses 1500-byte packets on the bridge, which held Windows → Mac at 2 Gb/s. Windows uses 65522.
To raise the Mac's side at every start:

```bash
sudo sh tools/bridge-mtu.sh install      # one LaunchDaemon, sets MTU 65518; "uninstall" removes it
```

With that, about 10 to 14 Gb/s leave for the other computer and 8 to 12 Gb/s come back, see [Speed](#speed).

Known weakness: Apple's end-to-end flow control is switched off for sending, because with it only about 0.6 Gb/s got
through. A peer that cannot keep up therefore loses packets. With four parallel connections to the Windows PC, one or two
sometimes stood still for seconds while the others used the bandwidth.

Tools: `tools/peer.py` shows how far the connection got, `tools/speed.py` measures with nothing but `curl` on the other
side.

## Chip reset after another computer

Since 0.4.0, switched on with the boot-arg `-tbxrtpc` in addition to `-tbxbridge`. **Only for the NUC8i5BEK so far.**

**The problem.** After the firmware has set up a network path to a Linux computer, the chip brings up the next Thunderbolt device on
its second lane only: the Samsung X5 then runs on one lane and may drop out again and again. It happened every time we tried it
with Ubuntu, also with 0.3.2. It did not happen after Windows. Waiting does not help; a restart of the Mac with an empty
connector does. Why the chip does this is not known.

**What the plugin does.** Once the other computer is unplugged and the connector has been empty for 5 s, Apple's drivers are brought to
their idle state, the chip's power is cut for 1 s, and everything comes back. No sleep, no restart. The connector can be
used again about 15 s after the unplug (0.4.0: 23 s). If the other computer had restarted while connected, it took about 40 s with 0.4.0;
with 0.4.2 that has not been measured. Anything plugged in a little too early is not disturbed; the reset then follows when it is out
again. Should 1 s ever be too short for the chip to start afresh, the plugin notices and repeats the reset with 3 s.

**When it does not act.**

- Never while anything is plugged in, be it Thunderbolt, USB or a display. After USB or a display it waits until that is out.
- Never after Thunderbolt devices alone, unless you ask for it (see below): only a computer with an approved network path counts.
- Never if the firmware's methods, its settings, the power pin or Apple's drivers are not the known ones. Then it only says so
  in the log.
- After a reset that failed it stays off until the next start of the Mac.

**Before you rely on it** on your own machine, back up your EFI, add the boot-arg, and ask whether the power switch is usable:

```bash
sudo python3 tools/rtpc.py look
```

`python3 tools/rtpc.py status` shows what the reset is doing. `sudo python3 tools/rtpc.py off` switches it off until the next start, the
boot-arg `-tbxnoautocut` permanently. How it works: [docs/DESIGN.md](docs/DESIGN.md#12-chip-reset).

### From a Thunderbolt device to a Linux computer

**The problem.** It is the same kind of fault the other way round. If a Linux computer is plugged in after a Thunderbolt device, without a
reset or a restart of the Mac in between, both lanes come up and the network connects, but it works in one direction only: Linux receives
what the Mac sends, the Mac receives nothing. It happened both times we tried it with the X5 and then Ubuntu. It was found with 0.4.1; 0.4.0
has the same networking code. Windows is not affected.

**What to do.** A reset in between cures it. Few people need that, and it would cost everyone about 15 s after every unplug, so it is a
switch that is **off by default** (0.4.2 or later, with `-tbxbridge -tbxrtpc`):

```bash
sudo python3 tools/rtpc.py device on
```

Then unplug the device, wait about 15 s, and plug in the Linux computer. The switch may be turned on while the device is plugged in, or
when it is out already. It lasts until the next start of the Mac; `device off` ends it sooner. The plugin cannot decide this by itself once
the computer is plugged in: with a plug in, the board powers the chip, and there is nothing the Mac can cut.

## Speed

Measured on the NUC8i5BEK with macOS 26.7.5. Single runs of the same thing differ by several percent, runs on different days
by more, so small differences mean nothing.

**Between two computers** ([Thunderbolt networking](#thunderbolt-networking)): `iperf3`, one 20 Gb/s lane, MTU
65518 on the Mac. The other computer is the same notebook in both columns.

| Gb/s | Windows 10 22H2 (build 19045), 0.3.0 | Ubuntu (Linux 7.0), 0.3.2 |
|---|---|---|
| Mac → notebook, 1 connection | – | 13.4 and 14.1 |
| Mac → notebook, 4 connections | 10 to 12.6 | 13.5 and 13.7 |
| Mac → notebook, 4 connections, `-w 512K` | – | 14.1 and 14.2 |
| what leaves the Mac, UDP without limit | about 15 | 14.1 to 15.3 |
| notebook → Mac, 1 connection | – | 12.1 |
| notebook → Mac, `-P 4 -w 4M -l 1M` | 8.25 | 12.3 (with 0.3.1) |

The columns differ mainly because of the other system, not because of the version: in an earlier session 0.3.1 and Ubuntu
reached 14.6, 14.1 and 15.3 Gb/s in the first three rows and 12.4 Gb/s from the notebook with one connection. The speed
with Windows has not been measured again since 0.3.0.

Why Windows is slower, as far as it is known:

- **Windows → Mac:** the limit is on the Windows side. The same notebook with Ubuntu sends 12.3 Gb/s with the same command.
  Nothing was lost on the way, and in a recording with a test build of 0.3.0 half of the times the Mac looked for new data
  there was none.
- **Mac → Windows:** the Mac sends equally fast to both, about 15 Gb/s with UDP. With TCP about 10,000 packets had to be sent
  again within 10 s, with Ubuntu at most 402. Sending has no flow control, so presumably the Windows side did not keep up;
  where exactly the packets are lost has not been found.
- **Not known** is which part of Windows is responsible. It was an everyday installation with other programs running, Ubuntu
  was started fresh from a USB stick, so other Windows computers may do better.

**What 0.3.2 changes**, compared within one session with Ubuntu. The UDP and receiving rows were switched while data was
flowing (3 s each, two rounds), the TCP sending rows are two runs of 10 s each.
Measured with a test build that is 0.3.2 plus a switch that works while running. "–" was not measured:

| | Apple's way (`tbxfast=0`) | as 0.3.1 sends (`tbxfast=7`) | 0.3.2 |
|---|---|---|---|
| sending, UDP without limit | 10.9 Gb/s | 13.3 Gb/s | **14.7 Gb/s** |
| sending, 1 TCP connection | – | 12.9 Gb/s | **13.8 Gb/s** |
| sending, 4 TCP connections | – | 13.4 Gb/s | 13.6 Gb/s |
| sending, 4 TCP connections, `-w 512K` | – | 14.1 Gb/s | 14.2 Gb/s |
| receiving, 1 TCP connection | 11.8 Gb/s | – | 12.1 Gb/s |
| CPU time of the kernel while receiving, of one core | 141 % | – | **99 %** |

So sending gains with UDP and with a single connection, and nothing that could be told from chance with four. Receiving is
not faster, it takes about a third less CPU time.

**Storage**: Samsung Portable SSD X5, blocks of 1 MiB, 8 GiB per run. Queue depth 8 is the average of three runs, queue
depth 1 a single run:

| MB/s | 0.2.4 | 0.3.0 | 0.3.2 |
|---|---|---|---|
| write, queue depth 8 | 2100 | 2130 | 2116 |
| read, queue depth 8 | 2642 | 2604 | 2719 |
| write, queue depth 1 | 1334 | 1322 | 1239 |
| read, queue depth 1 | 1983 | 1981 | 1901 |

The plugin does not touch the data of a disk, and no version changed anything here on purpose.

## Requirements and limits

- Alpine Ridge NHI only: `8086:1575`, `1577`, `15bf`, `15d2`, `15d9`. Titan Ridge uses a different
  `DRIVER_READY` layout and is refused (the plugin stays in pass-through).
- macOS 14 Sonoma, 15 Sequoia and 26 Tahoe (Darwin 23–25); only 15.8.3 and 26.7.5 have been tested (see
  [Status](#status)). Lilu will not start the plugin on other versions unless you add `-tbxbeta`.
- ICM security level 0 or 1 (devices are approved automatically in SL1). SL2 (secure connect) and SL3
  are not implemented.
- PCIe hot-plug must already work through ACPI on your machine; TBICMBridge does not replace it.
- Not tested: docks, hubs, daisy chains, Thunderbolt 4 hubs on an Alpine Ridge host, DisplayPort
  tunnels. A device chained behind a dock may need the "hidden adapter" handling extended to each
  level; logs are welcome.
- Thunderbolt networking needs the boot-arg `-tbxbridge` ([details](#thunderbolt-networking)); lane
  bonding between two computers is not available, so the link runs at 20 Gb/s.
- The [chip reset](#chip-reset-after-another-computer) is made for the firmware of the NUC8i5BEK and tested on macOS 26.7.5 only.
- Not supported: Target Disk Mode.

## Install

1. Back up your working EFI to a USB stick.
2. Download `TBICMBridge-<version>-RELEASE.zip` from the Releases page (or [build it](#build-from-source))
   and put `TBICMBridge.kext` into `EFI/OC/Kexts/`.
3. In `config.plist` → `Kernel` → `Add`, add an entry **right after Lilu**
   ([`examples/Kernel-Add-snippet.plist`](examples/Kernel-Add-snippet.plist)):
   `BundlePath = TBICMBridge.kext`, `ExecutablePath = Contents/MacOS/TBICMBridge`,
   `PlistPath = Contents/Info.plist`, `MinKernel = 23.0.0`, `MaxKernel = 25.99.99`, `Enabled = true`.
4. Reboot and open System Information → Thunderbolt/USB4.

Updating from 0.1.0: replace the kext and raise `MaxKernel` to `25.99.99`, otherwise OpenCore does not load
it on macOS 26.

To turn it off without removing it, add the boot-arg `-tbxoff`, or boot into Safe Mode (hold Shift):
the plugin does not start in Safe Mode. To remove it, delete the `Kernel → Add` entry and the kext.

## Boot arguments

| Argument | Default | Meaning |
|---|---|---|
| `-tbxoff` | – | do not start at all (Lilu) |
| `-tbxdiag` | off | diagnostics: logging-only hooks, per-write log lines, packet trace in the IORegistry |
| `-tbxdbg` | off | every control packet to the kernel log (very verbose) |
| `tbxmode=0` | 1 | 0 = count and trace only, change nothing, no ICM handshake |
| `tbxwr=` | 1 | 0 = shadow every write; 1 = let the EEPROM control register through (needed for device names); 2 = let every write through (**diagnostic only**) |
| `tbxshadow=` | 0 | 0 = pin only the bits Apple changed; 1 = pin the whole dword |
| `tbxunpin=` | 32 | give a pinned dword back to the hardware after N reads in a burst (0 = never) |
| `tbxhide=` | auto | bit mask of host PCIe down adapters to report as inactive (`0x80` = adapter 7) |
| `-tbxnorescan` | – | do not rescan on ICM events |
| `-tbxnoapprove` | – | do not auto-approve devices in SL1 |
| `-tbxnoallowall` | – | do not send the `ALLOW_ALL_DEVS` mailbox command |
| `-tbxnodefer` | – | keep Apple's original sleep order (GO2SX before the ICM is unloaded) |
| `-tbxnouuid` | – | do not derive a stable Domain UUID |
| `-tbxbridge` | off | Thunderbolt networking with another computer. The five below only matter with it |
| `-tbxnoretrain` | – | do not switch the lanes off and on once when another computer was already connected at boot or wake |
| `-tbxtxe2e` | – | keep Apple's end-to-end flow control for sending (very slow with the tested PC) |
| `tbxfast=` | 15 | work per frame that is left out, add up what you want: 1 = rebuilding the DMA object when sending, 2 = locking empty queues, 4 = rebuilding the DMA object when receiving, 8 = searching for an IOMMU; 0 = as Apple does it |
| `-tbxrtpc` | off | [chip reset](#chip-reset-after-another-computer) after another computer (NUC8i5BEK only) |
| `-tbxnoautocut` | – | with `-tbxrtpc`: no reset by itself, only on request |

## Diagnostics

Everything the plugin knows is published on the controller:

```bash
ioreg -l -r -c IOThunderboltController | grep -A60 '"TBICMBridge"'
```

`ICM State` should be `ready`. `Log` holds the last 256 lifecycle lines (handshake, ICM events,
sleep, root switch retries). For a full report run `tools/collect.sh`; with `-tbxdiag` it also decodes
the control-packet trace. The report contains hardware identifiers, so read it before you post it.

## Build from source

Needs Xcode or the Command Line Tools, and git.

```bash
./build.sh            # clones acidanthera/MacKernelSDK and Lilu 1.7.2 into ./deps on first run
./build.sh debug      # same, with Lilu's DBGLOG enabled
```

The kext ends up in `build/TBICMBridge.kext`. `DEPS_DIR=` and `BUILD_DIR=` override the dependency
and output folders. The script checks the Info.plist version rules and lists every undefined symbol.
GitHub Actions builds every push and attaches the zip to a release when a `v*` tag is pushed
([`.github/workflows/build.yml`](.github/workflows/build.yml)).

```bash
./tests/run.sh                                      # 373 checks in user space, no kext is loaded
python3 tools/check26.py <kext binary> <BootKC> <Lilu binary>   # symbols against a kernel collection
```

The tests run the real translation and ICM sources against a simulated kernel, firmware and Apple driver:
they show what the plugin decides, not how the hardware reacts. `check26.py` confirms that every Apple
function the plugin looks up exists in that macOS build. All three arguments are optional; see the top of
the file for the defaults.

## Repository layout

```
TBICMBridge/          kext sources
  kern_tbx.cpp          Lilu entry, symbol resolution, hooks, boot-args
  tbx_xlate.cpp         TX/RX translation, shadow table, packet trace
  tbx_icm.cpp           NHI MMIO, ICM mailbox and commands, events, sleep, IORegistry status
  tbx_bridge.cpp        Thunderbolt networking (-tbxbridge)
  tbx_rtpc.cpp          chip reset: Apple's drivers go idle and come back (-tbxrtpc)
  tbx_power.cpp         chip reset: the power switch of the NUC8i5BEK
  tbx.hpp, tbx_protocol.hpp   state and Thunderbolt / ICM protocol definitions
  Info.plist
build.sh              command-line build (no Xcode project)
tests/                user-space checks (run.sh)
tools/                collect.sh (report), tbxtrace.py (trace decoder), kcextract.py / kcinfo.py (kernel collection tools),
                      check26.py (symbol check against a macOS build)
                      networking: peer.py (state), speed.py (speed test), bridge-mtu.sh (large packets at every start),
                      xdtrace.py / ringtrace.py / cpuprofile.py (Apple's trace points, ring use, kernel profile; need sudo)
                      chip reset: rtpc.py (state, on/off, on request, after devices)
docs/                 METHOD (guide to a kext of your own), DEVELOPMENT (how this one was built), DESIGN (technical reference),
                      English and Chinese
examples/             MyWatch (starting point for your own kext), OpenCore snippet and the test machine's config.plist
                      (identifiers removed)
```

## Contributing

Bug reports, logs from other Alpine Ridge machines and pull requests are welcome, in English or
Chinese. Please read [CONTRIBUTING.md](CONTRIBUTING.md) first. Security issues go through
[SECURITY.md](SECURITY.md), not public issues. This project follows the
[Code of Conduct](CODE_OF_CONDUCT.md).

## Credits

- Built by [Radahn93](https://github.com/Radahn93) together with Claude, Anthropic's AI model:
  Radahn93 set the direction, proposed the translation between the two managers and the power cut of the controller, and tested every
  build on real hardware ([more](#the-direction-came-from-a-person)); Claude did the reverse engineering, wrote the code and the
  documentation, and ran the audits.
- [Lilu](https://github.com/acidanthera/Lilu) and [MacKernelSDK](https://github.com/acidanthera/MacKernelSDK) by acidanthera.
- The Linux `drivers/thunderbolt` ICM driver and `drivers/net/thunderbolt`, used as the protocol reference (no code copied).
- [OpenUSB4](https://github.com/yuanshuai2017/OpenUSB4), whose notes on networking with the same NUC were compared with
  ours (no code copied).
- The idea of a translation-only kext was inspired by nullmoth's nvidia-macos-driver.

## License

BSD 3-Clause, see [LICENSE](LICENSE).

Not affiliated with or endorsed by Apple or Intel. Apple, macOS and Thunderbolt are trademarks of
their respective owners. Use at your own risk.

The project name is a tribute to *Elden Ring*. This project is not affiliated with or endorsed by
FromSoftware or Bandai Namco; Elden Ring is a trademark of its respective owners.
