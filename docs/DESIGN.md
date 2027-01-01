# The Lands Between — TBICMBridge design

English | [简体中文](DESIGN.zh-CN.md)

Technical reference for version 0.2.4: what is hooked, how each kind of packet is translated, and how
boot, hot-plug, sleep and shutdown are sequenced. Why it ended up this way is explained in
[DEVELOPMENT.md](DEVELOPMENT.md).

## 1. Architecture

```
Apple IOThunderboltFamily (software CM)                     Intel ICM (firmware CM, in control)
        │ prepareForExecution(tx)                                  ▲
        ▼                                                          │
checkPacketUnderSizeLimit ──► TBICMBridge TX ──► NHI ring 0 ───────┘
        ▲                       │ Read            passed through
        │                       │ Write           rewritten into a read of the same address, pending recorded
        │                       │ Reset / Override / PrepSleep   rewritten into a 1-dword read of route 0
        │                       │ ICM carrier     rewritten into ICM_CMD (PDF 11)
rxCommandCallback ◄── TBICMBridge RX ◄── NHI ring 0 ◄─────────────┘
                                │ read response for a pending write: compute shadow mask → completeCommand(write, 0) → consume
                                │ other read response: apply shadow, recompute CRC → hand to Apple
                                │ ICM_RESP (12): complete the carrier
                                │ ICM_EVENT (10): queue → worker thread → startRescan()
```

Apple's request queue releases one request at a time. TBICMBridge tracks that single in-flight
request and matches every response against it.

## 2. Hooks

All functions are resolved by symbol name when Lilu reports the kext loaded. If a core hook cannot be
routed, the plugin stays inactive.

| Kext | Function | Kind | Purpose |
|---|---|---|---|
| IOThunderboltFamily | `IOThunderboltControlPath::checkPacketUnderSizeLimit` | core | transmit choke point: rewrite frames |
| IOThunderboltFamily | `IOThunderboltControlPath::rxCommandCallback` | core | receive choke point: overlay, complete, consume |
| IOThunderboltFamily | `IOThunderboltConnectionManager::scan / rescan / wakeScan / earlyWakeScan` | core | make sure the ICM handshake is done before Apple scans |
| IOThunderboltFamily | `IOThunderboltController::poweredStart` | core | map the NHI, probe the ICM |
| IOThunderboltFamily | `IOThunderboltController::lateSleep()`, on macOS 26 `lateSleep(bool)` | core | unload the ICM after Apple's controller sleep traffic |
| IOThunderboltFamily | `IOThunderboltController::systemWillShutdown` | optional | `DRV_UNLOADS` before shutdown / restart |
| IOThunderboltFamily | `IOThunderboltEEPROM::setRouteString / setCapabilityOffset` | optional | learn the DROM bit-bang window |
| IOThunderboltFamily | `IOThunderboltConnectionManager::createRootSwitch` | optional | retry while the ICM is still enumerating |
| IOThunderboltFamily | `IOThunderboltController::start` | optional | provide a stable Domain UUID |
| IOThunderboltFamily | `IOThunderboltConfigCommand::initWithController` | optional | keep the 100 ms command timeout on macOS 26 |
| AppleThunderboltNHI | `AppleThunderboltNHIType3::lateSleep / signalGo2Sx / waitForOk2Go2Sx` | all or none | hold GO2SX until the ICM is unloaded |
| IOThunderboltFamily | `IOThunderboltPath::activateSynchronous / deactivateSynchronous` | `-tbxbridge` only | learn the network paths, hand them to the ICM |
| IOThunderboltFamily | `IOThunderboltTransmitQueue::enableE2EFlowControl` | `-tbxbridge` only | no end-to-end flow control for sending |
| IOThunderboltFamily | `IOThunderboltTransmitCommand::bindToMapper`, `IOThunderboltReceiveCommand::bindToMapper`, `IOThunderboltTransmitQueue::copyMapper`, `IOThunderboltReceiveQueue::copyMapper` (all macOS 26), `IOThunderboltCommandQueue::dequeueCommand` | `-tbxbridge` only | leave out useless work per frame |
| AppleThunderboltNHI | `AppleThunderboltNHIType3::sleep / enablePower` | `-tbxrtpc` only | know when Apple has put the controller to sleep, unload the ICM first (§12) |
| AppleUSBXHCIPCI | `AppleUSBXHCIAR::callAcpiRtpcMethod` | `-tbxrtpc` only | know when the USB side of the chip is idle (§12) |
| both | scan counters, `Controller::sleep`, NHI / HAL sleep steps | `-tbxdiag` only | logging, behaviour unchanged |

Apple functions that are called but not hooked include `IOThunderboltControlPath::completeCommand`,
the transmit / receive command accessors, `IOThunderboltConfigReadCommand` construction and
`submitSynchronous()`, `IOThunderboltConfigCommand::getTimeout()` / `setTimeout()`,
`IOThunderboltConnectionManager::startRescan()`, `getNHIPort()`, `getRootSwitch()` and
`IOThunderboltPort::setBusyState()`.

## 3. Translation rules

### Reads
Sent to the hardware unchanged. When the response comes back, any shadowed dwords in its range are
overlaid and the CRC is recomputed. Switch-space shadows are keyed with port 0; port and hop-space
responses are overlaid only if they match the in-flight request (otherwise counted as
`Reads Unattributed`).

The CRC of read and error responses is checked first. A damaged frame is handed to Apple untouched
(`RX CRC Errors`): Apple rejects it and retries, and it can neither complete a write nor get a valid CRC from
the overlay. ICM frames are not checked, as in Linux.

### Writes
Rewritten into a read of the same route, space, port, offset and length (up to 60 dwords). When the
read response matches the pending write:

- `hw` is the current hardware value, `apple` the value Apple wanted to write;
- the shadow mask is `mask = hw ^ apple`, the bits Apple actually changed;
- later reads return `(hw & ~mask) | (apple & mask)`: Apple sees its own bits, all others follow the
  hardware;
- the write command is completed with `completeCommand(write, 0)`, exactly as if a matching write
  response had arrived, and the response frame is consumed.

`tbxshadow=1` pins whole dwords instead. Pending entries expire after 2 s, so a write Apple gave up on
cannot swallow a later read of the same address.

### Auto-unpin
If Apple reads the same pinned value 32 times (`tbxunpin`) with less than 2 s between reads, it is
polling a self-clearing command or status bit. The dword is handed back to the hardware.

### Exceptions
- **EEPROM window.** `IOThunderboltEEPROM` reads device DROMs by bit-banging one register, the EEPROM
  control register at capability + 4. Only single-dword switch-space writes to it are let through
  (`tbxwr=1`, default), as Linux does in ICM mode; otherwise System Information has no device names. The
  neighbouring plug-event mask (capability + 1) is shadowed like everything else: in ICM mode Linux does not
  touch it either. The window closes when the device is disconnected, before sleep, and when Apple's
  EEPROM object moves to another route; Apple sets route and capability again before every DROM read.
- **Hidden host adapters.** At start-up the plugin lists the PCI devices behind the controller's
  upstream bridge. Host PCIe down adapters whose hot-plug bridge does not exist (adapter 7 on the
  single-port JHL6340) are reported as unused when Apple reads their adapter type, so Apple's PCIe
  up-adapter does not wait for them. Override with `tbxhide=`.

### Commands without a hardware effect
Reset, CM override and prepare-to-sleep are rewritten into a 1-dword read of route 0 and completed as
successful when the read returns.

### Error packets
Only response-type errors drop the pending entry of the in-flight request. Asynchronous notifications
(error codes 0x0c–0x0e and ≥ 0x20, the ones Apple's switch listener treats as events) are passed on.

### Shadow table
4096 entries, open addressing, protected by a spin lock. No allocation and no sleeping inside the lock;
deleted entries leave tombstones, and the table is rebuilt in place into a pre-allocated spare when more
than a quarter are tombstones.

## 4. ICM channel and handshake

ICM commands do not get their own ring. One of Apple's `IOThunderboltConfigReadCommand` objects is
allocated once as a carrier and sent with `submitSynchronous()`. The TX hook replaces its frame with an
`ICM_CMD` (PDF 11); the RX hook completes the carrier when the `ICM_RESP` (PDF 12) arrives. The response must
carry the command code of the current request, and it claims the carrier atomically, so a late response is
counted as stray instead of completing the wrong command or completing twice.

Handshake (as Linux `icm_ar_*`, run before Apple's first scan and again after wake):

1. `FW_STS.ICM_EN` must be set;
2. wait for `NVM_AUTH_DONE`;
3. the opmode must be CM mode (3);
4. mailbox `ALLOW_ALL_DEVS` (`-tbxnoallowall` skips it);
5. `ICM_DRIVER_READY`; record ROM / RAM version and security level.

Linux also resets both physical ports at this point; TBICMBridge deliberately does not.

Only "not an Alpine Ridge NHI" is final. Everything else is read again at the next scan: an NHI that reads
all-ones, `ICM_EN` clear, NVM not authenticated after 3 s or an unexpected opmode (the last two set the state
`unusable`). If `ICM_EN` drops after the ICM has been seen running, the state is also `unusable` and Apple's writes
stay shadowed.

### Command timeout
macOS 15 gives a control command 100 ms per try, macOS 26 only 50 ms. With three retries a command waits 200 ms
instead of 400 ms, while everything here was measured with the longer time. While the ICM is in charge, a
command created with less than 100 ms is set back to 100 ms (`Command Timeouts Restored`). Timeouts that Apple sets
explicitly come later and are not affected. The connection manager's own read command is created before the
ICM has been detected and keeps its 50 ms; the retry rule in §7 makes up for that.

## 5. Events

- **Device connected.** In SL1, if the device is not yet approved and the ICM is ready, send
  `ICM_APPROVE_DEVICE` (`-tbxnoapprove` skips it). Then call `startRescan()` 250 ms later from a worker thread.
- **Device disconnected.** Close the EEPROM windows of the device and everything behind it as soon as the
  event arrives, drop the shadows of all non-root routes, then rescan.
- The event ring holds 8 events; when full the oldest is dropped.

## 6. Sleep, wake and shutdown

1. Apple's controller `lateSleep` runs its sleep traffic (shadowed and answered as usual).
2. `AppleThunderboltNHIType3::lateSleep` calls `signalGo2Sx()`. While the ICM is loaded TBICMBridge
   holds it (`GO2SX Deferred`).
3. After the controller's `lateSleep`, TBICMBridge sends mailbox `SAVE_DEVS` and `DRV_UNLOADS` and
   clears the shadow table, the EEPROM windows and any ICM events not handled yet. The ICM is now in its
   "no driver" state. Apple holds the controller gate here, and a handshake in flight needs that gate to finish,
   so TBICMBridge waits for it at most 0.6 s; the handshake is done again after wake.
4. The held GO2SX is sent right before Apple's `waitForOk2Go2Sx()`, or when `lateSleep` returns if Apple
   skips the wait.
5. On wake, `earlyWakeScan` / `wakeScan` find the ICM unloaded and redo the handshake first.
6. On shutdown / restart, `systemWillShutdown` sends `DRV_UNLOADS`. After that no handshake, ICM command or
   rescan is started any more.

`-tbxnodefer` restores Apple's original order (GO2SX first).

## 7. Boot

### Root switch retries
With a device attached at power-on, the ICM answers `DRIVER_READY` but is still enumerating the
device, and Apple's first `createRootSwitch()` read can go unanswered. If it fails while the ICM is
alive, TBICMBridge retries at least 5 times and until 2.4 s have passed since the first call, at most 16
times. One call takes about 400 ms on macOS 15 and 200 ms on macOS 26; the ICM needs about 0.8 s. Before each retry the NHI port (from `getNHIPort()`, checked
to be an `IOThunderboltPort`) is set busy again, as Apple's first call does; if the retry fails too, it
is set idle again. Retries stop as soon as `getRootSwitch()` returns a switch.

### Domain UUID
`IOThunderboltLocalNode` takes `ThunderboltUUID` from the controller or a parent; without it Apple
generates a random UUID every boot. If no `ThunderboltUUID` exists (for example from OpenCore
`DeviceProperties`), TBICMBridge sets one on the NHI before Apple looks:
`SHA-1(namespace || "TBICMBridge Thunderbolt Domain UUID" || system-id)`, first 16 bytes, version
and variant bits set as for a version 5 UUID. The input is `/efi/platform` `system-id`, or
`IOPlatformUUID` if that is missing. Stable per machine, and not reversible to the SMBIOS UUID.
`-tbxnouuid` disables it.

### Fallback kick
If no scan has passed through TBICMBridge 10 s after the hooks were installed (or 15 s after a wake)
and the ICM is not ready, the plugin does the handshake itself and calls `startRescan()`; it retries
every 10 s, at most 3 times.

## 8. Safety

- Everything is resolved by symbol name; the translation path uses no structure offsets. The one exception in 0.3.0 is
  the list head of a command queue (§11): it is used only if the machine code of the function that owns it matches. 0.4.0 adds,
  with `-tbxrtpc`, two flags of Apple's idle timer (§12), and 0.4.2 the length of that timer, under the same condition.
- Missing core symbols, failed allocations or failed routing: log one line, stay inactive.
- Non-Alpine-Ridge NHI, ICM not enabled or not in CM mode: no handshake. Translation stays on as long
  as `ICM_EN` is set, and for the rest of the boot once it has been seen set. Apart from the EEPROM control
  register (§3), Apple's writes do not reach an ICM-managed router.
- MMIO is not touched while the ICM is unloaded; an all-ones read means the controller is powered down
  and changes no state.
- Spin locks guard the shadow table, pending writes and the trace; mailbox access, `IOSleep` and
  `submitSynchronous()` happen only on thread calls or Apple's scan threads.
- No kernel pointers are published. The kernel slide is published only with `-tbxdiag`.
- `-tbxoff` and Safe Mode prevent the plugin from starting.

## 9. Boot-time injection chain

| Step | Where | What happens |
|---|---|---|
| 1 | OpenCore | appends Lilu and TBICMBridge (in `Kernel → Add` order) to the in-memory kernel collection; `MinKernel` / `MaxKernel` limit it to Darwin 23–25 |
| 2 | kext loading | `OSBundleRequired = Root`, depends on Lilu, matches `IOResources`: loaded in the first matching pass, after Lilu |
| 3 | `TBICMBridge_kern_start` | Lilu `requestAccess()`, `shouldLoad()` (checks `-tbxoff`, kernel version, Safe Mode), registers for IOThunderboltFamily and AppleThunderboltNHI; no patching yet |
| 4 | console start | Lilu closes registration; later plugins would get `TooLate` |
| 5 | Lilu activation | finds IOThunderboltFamily in the loaded kernel collection by bundle id and reads its symbols; installs its own kext-load listener |
| 6 | IOThunderboltFamily load | Lilu checks the binary UUID and calls TBICMBridge, which resolves symbols, routes the hooks and sets `hooksReady` before the kext starts running |
| 7 | fallback 1 | if the family loaded before Lilu activated, Lilu processes already-loaded kexts |
| 8 | fallback 2 | the kick described in §7 |
| 9 | resident | the plugin's own IOService stays loaded, so the hooked code is never unloaded |

Expected log order (`log show --last boot --predicate 'eventMessage CONTAINS "TBICMBridge"'`):
`TBICMBridge starting` → `IOThunderboltFamily loaded` → `hooks installed (Darwin 25, lateSleep(bool))` (macOS 15:
`Darwin 24, lateSleep()`) → `IOThunderboltController found` → `ICM firmware is running` → `[scan] ICM ready`.

## 10. IORegistry status

Published as the `TBICMBridge` dictionary on `IOThunderboltController`, every 5 s (1 s with
`-tbxdiag`) and immediately after a handshake, ICM event or rescan.

| Key | Meaning |
|---|---|
| `ICM State`, `FW Mode`, `Security Level`, `ICM ROM`, `ICM RAM` | ICM status from the handshake |
| `Translating`, `Mode`, `Write Policy`, `Shadow Mode`, `Diagnostics` | current configuration |
| `TX by PDF`, `RX by PDF` | packet counts by type |
| `Writes Shadowed`, `Writes Passed`, `Reads Overlaid`, `Reads Unattributed`, `Requests Swallowed`, `Shadow Auto-Unpinned`, `Shadow Full`, `EEPROM Ops`, `TX Unmapped`, `RX CRC Errors` | translation counters |
| `ICM Commands`, `ICM Command Failures`, `ICM Events`, `ICM Stray Responses`, `Approvals`, `Rescans`, `Kicks` | ICM channel counters |
| `Hidden Adapters`, `PCI Devices Behind Upstream`, `Adapter Reads Hidden` | adapter hiding |
| `GO2SX Deferred`, `Defer GO2SX` | sleep ordering |
| `Root Switch Retries` | boot retries |
| `Command Timeouts Restored` | commands set back to 100 ms: above 0 on macOS 26, 0 on macOS 15 |
| `Bridge`, `Bridge Peers`, `Bridge Path Up`, `Bridge Fast` | networking: switched on, computers the ICM reports, data path approved, `tbxfast` |
| `Bridge …` (others, only with `-tbxbridge`) | networking counters: events, answers, UUID swaps, approvals, disconnects, lane resets, skipped binds and mapper searches |
| `Auto Cut`, `Auto Cut Why`, `Auto Cuts`, `Chip Needs Cut` (only with `-tbxrtpc`) | chip reset: state, what it waits for, how many since the start, is one due |
| `Cut After Device`, `Cut Timer`, `Cut Off Time` (only with `-tbxrtpc`) | chip reset: also after a Thunderbolt device, and the two times in ms |
| `Lanes` (only with `-tbxbridge`) | what the two lanes of the connector did |
| `Log` | last 256 lifecycle lines |
| `Trace` | last 1024 packets (`-tbxdiag` / `-tbxdbg` only), decoded by `tools/tbxtrace.py` |

## 11. Thunderbolt networking

Only with `-tbxbridge`; the code is in `tbx_bridge.cpp`, and its header comment lists every point below in more detail.
Apple's own stack does the work: `IOThunderboltLocalNode` answers the peer, `IOThunderboltXDomainLink` reads its
properties, `AppleThunderboltIP` logs in and moves the packets, and its port is already a member of `bridge0`. What does
not work under the ICM, and what is done about it:

| Apple expects | Under the ICM | TBICMBridge |
|---|---|---|
| reading the router at the other end returns error 8 ("loop") if it belongs to another host | not certain that the ICM passes such a read on | answers for exactly the route the ICM reported |
| the peer answers a UUID request | the ICM event already has the UUID | builds the answer from the event |
| one UUID for this computer | the peer may know it by the ICM's UUID or by Apple's Domain UUID | translates, and follows the one the peer uses |
| hop entries written to config space make a data path | they stay in the shadow | sends `APPROVE_XDOMAIN` with Apple's path and ring numbers once both paths are active; mailbox `DISCONNECT_PA` / `DISCONNECT_PB` takes them down |
| the NHI port knows its number and its highest HopID | adapter 5 (the NHI) is marked disabled in the NUC8's DROM, so Apple never reads it | sets the limit from the NHI's own ring count and fills in the port number the router itself uses |
| both sides negotiate lane bonding | the firmware owns the lanes | refuses the requests of both sides |

**A connection from before.** If another computer is already connected at boot, the peer may still consider itself logged
in and never log in again. The lanes of that connector are switched off and on once, before Apple starts, and only if the
ICM reports a computer directly at the connector; an attached disk is never touched. After a power-off the firmware marks
such a connection (`link_info` 0x0301), after a restart it does not (0x0001), so at boot the mark is not required. After a
wake it is. Right before the lanes are switched off the plugin checks again that the same peer is there and that there was no
sleep in between; if a lane stays off afterwards, the connection is not used.

**Threads.** `AppleThunderboltIP` runs under the controller's command gate, which an ICM command needs as well. Paths are
therefore only noted in the hook and approved by a thread call 50 ms later; taking a path down needs only the mailbox and
is done at once.

**Sending and receiving.** Kernel samples showed one thread of Apple's sending at 100 %, 2.5 µs per frame, a quarter of it for
copying data, and another one receiving, busy 85 % of the time at 12.3 Gb/s. These steps are left out while a path is up
(in brackets the bit of `tbxfast`):

- `bindToMapper()` (1 for sending, 4 for receiving) binds a command to the IOMMU mapper once and recognises
  "not bound yet" by the mapper being null. Without
  an IOMMU it is always null, so every frame gets a new `IODMACommand`. A command that has one keeps it, as on a Mac.
- (2) A transmit queue consists of 16 queues by priority. Each is looked at under its own lock, all of them twice per frame. An
  empty one is recognised without the lock.
- (8) Before every bind the queue searches the registry for its mapper. If there is none, that is remembered for this queue
  until a path comes or goes. A mapper that exists is never remembered.

End-to-end flow control stays on for receiving, which keeps the peer from sending more than there are buffers for.

## 12. Chip reset

Only with `-tbxrtpc`; `tbx_rtpc.cpp` decides and leads the drivers, `tbx_power.cpp` knows the power switch of the NUC8i5BEK.

**Why.** After `APPROVE_XDOMAIN` for a Linux computer the chip trains the next device on its second lane only (the ICM reports `link 2`).
Neither waiting nor idle drivers alone change that; a loss of power does. The other way round, a Linux computer that comes after a
Thunderbolt device is not heard: both lanes are up, the path is approved and the hop entries look right, it receives our frames, but none
of its frames arrive. Linux sends on HopID 8, which the PCIe path of a device used before it; Windows sends on 15 and is not affected.
That this is the reason is likely, but not proven. A loss of power cures it as well.

**How a Mac does it.** With this chip both of Apple's drivers, for the NHI and for the chip's USB controller, call an ACPI method
`RTPC(0)` when they are idle. The platform then takes the power away, and `RTPC(1)` comes before they use the chip again. The NUC has
no such method, so the drivers never get that far. A round brings them there and does the platform's part:

1. Check everything (see below). Put the chip's USB ports to sleep, and start Apple's own idle timer for the NHI,
   shortened from 10 s to 2 s for this round. Its length is a field that Apple reads anew at every start of the timer; the old value is put
   back before the drivers are woken.
2. When Apple puts the NHI to sleep because of that timer, unload the ICM first, as in a system sleep.
3. Wait until all PCI devices of the chip are in state 0. macOS has then saved their configuration.
4. `\_SB.TBFP(0, 1)`: the board takes the power away. The link of the root port goes down after about 0.1 s, but never sooner than 10 s
   after the last partner was unplugged: until then something else keeps the chip powered. Wait 1 s.
5. `\_SB.TBFP(1, 1)`, wait for the link, 3 s for the firmware, and until the chip shows its ID again.
6. Only then wake the drivers. macOS restores the configuration, and the ICM handshake runs as after a wake.

**When by itself.** A path has been approved for a computer since the last reset (or, with `debug.tbxcutdevice=1`, a Thunderbolt device
was there), and the connector has been empty for 5 s. One reset
is enough. A sleep with an empty connector resets the chip as well; that is recognised by a register of the link controller, and no
reset follows.

**What stops it.** Every point is checked right before the power is cut:

- Anything on the connector: a Thunderbolt device, a USB device, a display output in use, or plug registers that do not read as
  an empty connector. With a plug in, the board powers the chip itself, so a cut would have no effect anyway.
- `TBFP` or `TINI` missing, firmware settings for another root port, a power pin that is not an output, or that does not read as "on".
- Code of Apple's idle timer that is not the known one.
- The ICM not unloaded for this very sleep, or its firmware not confirming that it was saved and unloaded. Without that the plugin would not shake hands with the restarted firmware.
- The system going to sleep, restarting or shutting down. During a round the plugin gets the power and the drivers back first; the
  system waits up to 20 s for it.

**If something goes wrong.** If the link controller's register shows afterwards that 1 s was too short, the reset is repeated with 3 s. If the chip does not answer after the power is back, nothing is woken: a sleeping driver does not read a dead
chip. A reset that failed, or three rounds in a row that did not get to the cut, switch the automatic off until the next start.
