# Changelog — The Lands Between

English | [简体中文](CHANGELOG.zh-CN.md)

All notable changes to this project are documented here. Version numbers are those of the TBICMBridge kext. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and the project uses
[Semantic Versioning](https://semver.org/).

`0.1.0` is the first public release. Everything before it is listed as `0.1.0-pre.N`: these were
internal test builds made while the driver was being developed on the test machine and were never
published as downloads. The reasoning behind each step is in [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md).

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
