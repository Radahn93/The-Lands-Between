# Changelog — The Lands Between

English | [简体中文](CHANGELOG.zh-CN.md)

All notable changes to this project are documented here. Version numbers are those of the TBICMBridge kext. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and the project uses
[Semantic Versioning](https://semver.org/).

`0.1.0` is the first public release. Everything before it is listed as `0.1.0-pre.N`: these were
internal test builds made while the driver was being developed on the test machine and were never
published as downloads. The same goes for 0.2.2 and 0.2.3, whose changes are part of 0.2.4, for 0.3.1, which is part of
0.3.2, for 0.3.3 to 0.3.11, which are part of 0.4.0, and for 0.4.1, which is part of 0.4.2. The reasoning behind each step is in [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md).

## 0.4.2 — 2027-01-01

Shortens the chip reset from about 23 s to about 15 s, and can do it after a Thunderbolt device as well, for a Linux computer that is
plugged in next. Includes the internal build 0.4.1. Everything here only matters with `-tbxrtpc`, on the NUC8i5BEK.

### Changed
- **The connector can be used again about 15 s after another computer is unplugged, instead of 23 s.** For its own rounds the plugin
  shortens Apple's idle timer from 10 s to 2 s and puts Apple's value back afterwards, and the chip stays without power for 1 s instead
  of 3 s. If 1 s was not enough for the chip to start afresh, the plugin notices, repeats the reset with 3 s and keeps that until the
  next start of the Mac. Less than about 15 s is not possible this way: the chip keeps its power until 10 s after the unplug.
- Right before the power is cut, two more checks: the chip's firmware must have confirmed that it was saved and unloaded, and USB, displays
  and Thunderbolt are looked at once more.
- The start-up log no longer calls Thunderbolt networking experimental.

### Added
- **A switch for going from a Thunderbolt device to a Linux computer**, off by default: `sudo python3 tools/rtpc.py device on`. Without a
  reset in between, the network of that computer works in one direction only: the Mac receives nothing. Found with 0.4.1, and 0.4.0 has
  the same networking code. Windows is not affected. See the
  [README](README.md#from-a-thunderbolt-device-to-a-linux-computer).
- sysctls `debug.tbxcutdevice` (that switch), `debug.tbxcuttimer` and `debug.tbxcutoff` (the two times in ms, until the next start), and
  `Cut After Device`, `Cut Timer` and `Cut Off Time` in the IORegistry.
- 36 more checks in `tests/`, 373 in all.

### Known limits
- With the shorter times, a sleep or a restart of the Mac during a reset, and a computer that had restarted while connected, have only
  been tested in the simulation. On hardware they were tested with the longer ones.

## 0.4.0 — 2026-12-31

Cures the fault that a Linux computer leaves in the Thunderbolt chip, and makes Thunderbolt networking a regular feature. Includes the
internal builds 0.3.3 to 0.3.11; 0.4.0 has the same machine code as 0.3.11.

### Fixed
- **After a Linux computer, the next Thunderbolt device came up on its second lane only and could drop out again and again.** All
  versions with networking are affected (0.3.0 to 0.3.2), until the Mac is restarted with an empty connector. With the new boot-arg
  `-tbxrtpc` the plugin now cuts the power of the empty chip for 3 s once the computer is unplugged, and brings everything back: no
  sleep, no restart. Made for the NUC8i5BEK and tested on macOS 26.7.5 only; where the firmware or Apple's drivers are not the
  known ones, nothing is touched. Never while anything is plugged in, be it Thunderbolt, USB or a display.
  See the [README](README.md#chip-reset-after-another-computer).
- `tools/kcextract.py` stopped with an error for IOThunderboltFamily of macOS 26, because its header has no room for two more
  segments. The header now moves in front of the code. Addresses do not change, and the output for macOS 15.8.3 is the same as
  before.

### Known limits
- If the **other** computer restarts while connected, the network does not come back. Unplug the cable before the restart and plug it
  in again when its desktop is back. What helps afterwards is in the [README](README.md#thunderbolt-networking).
- The reset has not been tested with a display on the connector, or after a sleep of several hours.

### Changed
- Thunderbolt networking is no longer marked experimental. It still needs `-tbxbridge`, so nothing changes for those who only use
  disks.

### Added
- Boot-args `-tbxrtpc` (chip reset) and `-tbxnoautocut` (only on request), and [`tools/rtpc.py`](tools/rtpc.py): state, on, off, on
  request, and a check whether the power switch of this board can be used.
- IORegistry: `Auto Cut`, `Auto Cut Why`, `Auto Cuts` and `Chip Needs Cut`; with `-tbxbridge` also `Lanes`, a record of what the two
  lanes of the connector do.
- For experiments, off by default: `debug.tbxtrial` changes single steps of the connection to another computer, `debug.tbxsnap` keeps
  the router's registers for a comparison.
- 146 more checks in `tests/`, now 337.
- [docs/METHOD.md](docs/METHOD.md): a guide to the method behind this project, for making a kext of your own on other hardware.
- [`examples/MyWatch`](examples/MyWatch/MyWatch.cpp): a small kext that only watches, as a starting point. It builds; it has not been
  started on hardware.

## 0.3.2 — 2026-12-30

Faster sending, less CPU time when receiving, and fixes from an independent review of the networking code. Everything here
concerns `-tbxbridge`. Includes the internal build 0.3.1.

### Added
- Two more steps are left out for every frame on a machine without an IOMMU, on macOS 26 only: rebuilding the DMA object of a
  receive buffer, and searching the registry for an IOMMU in both directions. Compared live with Ubuntu at the other end:

  | | Apple's way | as 0.3.1 sends | 0.3.2 |
  |---|---|---|---|
  | sending, UDP without limit | 10.9 Gb/s | 13.3 Gb/s | 14.7 Gb/s |
  | sending, 1 TCP connection | – | 12.9 Gb/s | 13.8 Gb/s |
  | sending, 4 TCP connections | – | 13.4 Gb/s | 13.6 Gb/s |
  | receiving, 1 TCP connection | 11.8 Gb/s | – | 12.1 Gb/s |
  | CPU time of the kernel while receiving, of one core | 141 % | – | 99 % |

  All measurements are in the [README](README.md#speed).
- `tbxfast=` has two more bits (4 and 8), its default is now 15.
- IORegistry counters `Bridge Fast RX Binds`, `Bridge Fast TX Mapper` and `Bridge Fast RX Mapper`.
- 20 more checks in `tests/`, now 191.

### Fixed (0.3.1)
- A computer reported at boot and unplugged before its lanes were reset left the reset pending, and it could hit whatever was
  plugged in next. It is now cancelled with the peer, and checked once more right before the lanes are switched off.
- If a lane could not be switched on again, the connection was still used. Now it is not, and the firmware is asked once more
  after 5 s.
- Taking down an old path has two steps. A new path could be approved in between and was then taken down by the second one.
- A late disconnect message from one connector could take down the same computer at the other connector.
- With `-tbxbridge`, end-to-end flow control was also switched off when the ICM was not in charge.
- A disconnect message too short to name anybody could remove every peer. It is now ignored.

### Tested
- On hardware with macOS 26.7.5, `-tbxbridge`, a notebook running Ubuntu, and a Samsung X5 (speed as before, checksum
  matches). The tests with Windows were not repeated. Not run on macOS 15 hardware; the functions behind the two new steps do
  not exist there, so they stay off. Details are in the [README](README.md#status).

## 0.3.0 — 2026-12-28

Thunderbolt networking with another computer, experimental and off by default. Without the new boot-arg `-tbxbridge`
the plugin is meant to behave as 0.2.4.

### Added
- `-tbxbridge`: macOS's own Thunderbolt Bridge works while the ICM is in charge. The plugin answers Apple's search for
  the peer from the ICM's event, translates between the two UUIDs this computer has, sends `APPROVE_XDOMAIN` with the
  path numbers Apple chose, and takes the path down through the ICM mailbox. Tested with one Windows 10 PC.
- When another computer was already connected at boot, its lanes are switched off and on once, so that both sides log in
  again; after a wake only if the firmware reports a connection of its own. `-tbxnoretrain` turns this off.
- Faster sending. One thread of Apple's sends everything, and on a machine without an IOMMU two of the things it does for
  every frame lead to nothing: rebuilding the frame's DMA object, and locking 16 queues of which one is used. Leaving
  them out raised what leaves the Mac from 12.3 to 15.3 Gb/s (`tbxfast=0` restores Apple's way).
- `tools/bridge-mtu.sh` (large packets at every start), `tools/peer.py`, `tools/speed.py`, and three analysis tools for
  Apple's trace points and kernel samples.
- 126 more checks in `tests/`, now 171.

### Changed
- End-to-end flow control is switched off for the transmit ring of the network (`-tbxtxe2e` keeps it). With it only about
  75 MB/s reached the PC. The price: a peer that cannot keep up loses packets.

### Tested
- On hardware with macOS 26.7.5, a Windows 10 PC and a Samsung X5, always with `-tbxbridge`. Not run on macOS 15 hardware.
  Details and measurements are in the [README](README.md#thunderbolt-networking).

## 0.2.4 — 2026-12-23

macOS 26 support, and fixes from a third audit against Apple's binary.

### Added
- macOS 26 Tahoe (Darwin 25), checked against 26.7.5 (25G450):
  - `IOThunderboltController::lateSleep()` became `lateSleep(bool)`. The hook uses whichever form exists.
  - The default timeout of a control command dropped from 100 ms to 50 ms per try. While the ICM is in
    charge, commands get the 100 ms back. Timeouts that Apple sets explicitly are left alone.
- `tests/`: 45 user-space checks of the translation and ICM code.
- `tools/check26.py`: checks the symbols the plugin needs against a kernel collection.
- IORegistry counters `RX CRC Errors` and `Command Timeouts Restored`; ICM state `unusable` (the ICM is in
  charge but cannot be driven at the moment, writes stay shadowed).

### Changed
- Root switch creation is retried by time instead of a fixed five times: at least 5 retries, until 2.4 s have
  passed, at most 16. On macOS 15 this still means five.

### Fixed
- **Apple's plug-event register writes reached the hardware.** The EEPROM window let 8 registers through,
  and `enablePlugEvents()` writes one of them (capability + 1). On the test machine this passed two writes per
  sleep / wake cycle; no fault was traced to it. Now only the EEPROM control register (capability + 4, one
  dword) passes.
- The EEPROM window stayed open after its device was unplugged and during sleep. It now closes on both, and
  when Apple's EEPROM object moves to another route.
- Read and error responses with a bad CRC were used, and the overlay could give them a valid CRC. They are
  now left to Apple, which rejects them and retries.
- Passing conditions were remembered for the rest of the boot: NHI reading all-ones, NVM authentication
  timing out, `ICM_EN` clear. They are now read again at the next scan, and once the ICM has been seen running,
  Apple's writes are never passed through again in that boot.
- A late response to an earlier ICM command could complete the current one. The command code is now compared
  before the response is accepted.
- Work queued before sleep or shutdown could still send ICM commands afterwards.
- Going to sleep while a handshake was in flight could hang. The wait is now limited to 0.6 s.

### Tested
- On hardware with macOS 26.7.5 only. 0.2.4 has not been run on macOS 15 hardware. Details are in the
  [README](README.md#status).

## 0.1.0 — 2026-12-17

First public release.

### Features
- Translation layer between Apple's IOThunderboltFamily (software connection manager) and the Intel
  ICM firmware on Alpine Ridge: reads go to the hardware, writes are kept in a shadow copy, Reset /
  CM-override / Prepare-to-sleep are completed locally, ICM device events trigger an Apple rescan.
- ICM handshake (`DRIVER_READY`) before Apple's first scan; automatic approval of devices in SL1.
- ICM unloaded before sleep and shutdown (`SAVE_DEVS` + `DRV_UNLOADS`); Apple's GO2SX is held until
  the ICM is unloaded.
- Host PCIe down adapters that have no PCI bridge are reported inactive.
- Root switch creation retried while the ICM is still enumerating a device attached at power-on.
- Stable, machine-derived Thunderbolt Domain UUID when firmware provides none.
- Status, counters and a lifecycle log published in the IORegistry; optional diagnostics (`-tbxdiag`).

### Changed since 0.1.0-pre.9
- Root switch retries use Apple's `IOThunderboltConnectionManager::getNHIPort()` / `getRootSwitch()`
  accessors and verify the object's class instead of reading fixed field offsets. Retries are disabled
  if any of the required symbols is missing.
- `IOThunderboltEEPROM::setCapabilityOffset` wrapper is `void`, matching Apple's function.
- The plugin no longer starts in Safe Mode, so holding Shift at boot disables it.
- Publishing interval is 5 s with diagnostics off (1 s with `-tbxdiag`).

### Fixed since 0.1.0-pre.9
- `probeIcm()` now takes the same lock as the ICM handshake.
- Diagnostic tunnel log reads the client scan counters from the right offset (`-tbxdiag` only).

### Security since 0.1.0-pre.9
- The Domain UUID is a SHA-1 name-based UUID (version 5 layout) of the system-id. The earlier XOR
  derivation could be reversed to the SMBIOS system UUID. Users of a pre-release see the Domain UUID
  change once.
- No kernel pointers in the published log; the kernel slide is published only with `-tbxdiag`.

## 0.1.0-pre.9 — 2026-12-16

### Changed
- Diagnostics off by default; `-tbxdiag` turns them on (`-tbxnodiag` is still accepted).
- Packet trace recorded and published only with `-tbxdiag` or `-tbxdbg`; per-write log lines only
  with diagnostics.

### Fixed
- A late ICM response could complete the carrier command a second time after Apple's synchronous
  submit had timed out. The response now claims the carrier atomically.
- Root switch retries only while the ICM is alive (`DRIVER_READY` answered), not while it is unloaded
  or silent.
- Reused or rewritten shadow entries reset their read timestamp, so auto-unpin counts correctly.
- No kick timer after sleep in observe-only mode (`tbxmode=0`).
- A missing NHI mapping at `poweredStart` is logged instead of ignored.

## 0.1.0-pre.8 — 2026-12-16

### Added
- `createRootSwitch()` retried up to 5 times (about 0.8 s apart) while the ICM is still enumerating a
  device that was attached at power-on.
- Stable Domain UUID derived from the machine when no `ThunderboltUUID` property exists
  (`-tbxnouuid` disables it).

## 0.1.0-pre.7 — 2026-12-15

### Added
- Host PCIe down adapters without a PCI bridge (adapter 7 on the single-port JHL6340) are reported as
  inactive, so Apple's PCIe up-adapter no longer waits for them forever (`tbxhide=` overrides).
- GO2SX is held until the ICM has been unloaded (`-tbxnodefer` restores Apple's order).

### Fixed
- Apple's `Generation` counter stuck at -1 while a device was attached; System Information now lists
  the device.
- Sleep entry: `lateSleep` 11.1 s → 0.16 s.

## 0.1.0-pre.6 — 2026-12-15

### Added
- Logging-only hooks around Apple's scan counters and the NHI / HAL sleep sequence.
- Raw `FW_STS` / `INMAIL` / `OUTMAIL` values recorded around the sleep mailbox commands.

### Changed
- Auto-unpin counts only reads that follow each other within 2 s.
- Lifecycle log extended to 256 lines.

## 0.1.0-pre.5 — 2026-12-15

### Fixed
- The EEPROM pass-through window is limited to switch config space.

### Changed
- Packet trace extended to 1024 entries; EEPROM bit-bang accesses are counted instead of traced.
- Every shadowed write is logged with hardware value, Apple's value and mask.

## 0.1.0-pre.4 — 2026-12-15

### Fixed
- Write responses were not recognised: the response carries the responder's upstream port, not the
  requested port. Address matching now ignores the port field and follows the single in-flight
  request.
- Read overlays use the port of the in-flight read request.

## 0.1.0-pre.3 — 2026-12-15

### Added
- Periodic republishing of the IORegistry status, a lifecycle `Log`, cached firmware status values.

## 0.1.0-pre.2 — 2026-12-15

### Fixed
- `OSBundleCompatibleVersion` was greater than `CFBundleVersion`, so the kernel refused the kext.
  `build.sh` now checks this rule.
- Code review fixes: one-shot initialisation, translation kept on when the ICM is not in CM mode,
  asynchronous error packets no longer drop pending writes, no MMIO while the ICM is unloaded,
  shadow-table tombstones reclaimed, handshake retried by ICM state after boot and after sleep.

## 0.1.0-pre.1 — 2026-12-15

### Added
- First implementation: TX / RX choke-point hooks, write shadowing with bit masks and auto-unpin,
  EEPROM pass-through window, ICM commands on an Apple carrier command, `DRIVER_READY` handshake,
  ICM events → rescan, ICM unload on sleep and shutdown, kick fallback.
