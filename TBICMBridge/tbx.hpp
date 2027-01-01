//
//  tbx.hpp
//  TBICMBridge
//
//  Translation layer between Apple's IOThunderboltFamily (software connection manager)
//  and an Intel Alpine Ridge controller running its firmware connection manager (ICM).
//
//  Apple keeps believing it is the connection manager; the ICM keeps the real control:
//    * reads          -> passed to the hardware (allowed in ICM mode, Linux does the same)
//    * writes         -> never reach the hardware; recorded in a shadow copy and returned
//                        to Apple on read-back. Single exception: the EEPROM control register
//                        (plug-events capability + 4) that Apple bit-bangs to read a DROM
//    * reset / CM override / prepare-to-sleep requests -> swallowed
//    * ICM events     -> turned into an IOThunderboltConnectionManager rescan
//    * ICM commands   -> carried through Apple's own control-path queue (one channel, no races)
//    * another host   -> optional (-tbxbridge, 0.3.0): Apple's own Thunderbolt networking runs, the ICM
//                        builds the data path. See tbx_bridge.cpp
//

#ifndef tbx_hpp
#define tbx_hpp

#include <Headers/kern_api.hpp>
#include <Headers/kern_util.hpp>
#include <Headers/kern_patcher.hpp>

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <kern/thread_call.h>

#include "tbx_protocol.hpp"

#define TBX_MODULE "tbx"
// IOLog from a kext that OpenCore injected never reaches `log show` on this machine (observed on
// 15.8.3: not even Lilu's own lines appear). Every message is therefore also kept in a small ring
// that is published as "Log" in the TBICMBridge dictionary on IOThunderboltController.
#define TBXLOG(fmt, ...)  do { tbx::logLine(fmt, ##__VA_ARGS__); SYSLOG(TBX_MODULE, fmt, ##__VA_ARGS__); } while (0)
#define TBXDBG(fmt, ...)  do { if (tbx::g.verbose) TBXLOG(fmt, ##__VA_ARGS__); } while (0)

class IOPCIDevice;

namespace tbx {

void initLog();
void logLine(const char *fmt, ...) __attribute__((format(printf, 1, 2)));   // ring only: safe under spinlocks

// Opaque Apple objects. We never touch their fields; we only hand them back to Apple's own
// exported functions (resolved by symbol through Lilu).
struct ControlPath;
struct ConfigCommand;
struct TxCommand;
struct RxCommand;
struct Controller;
struct ConnManager;
struct Eeprom;
struct Path;                  // IOThunderboltPath
struct Port;                  // IOThunderboltPort

// ACPICA's public types as AppleACPIPlatform uses them (its acpi_object has 0x18 bytes).
struct AcpiObject { enum : uint32_t { Integer = 1 }; uint32_t type, pad; uint64_t value, more; };
struct AcpiList { uint32_t count, pad; AcpiObject *at; };
struct AcpiBuffer { uint64_t length; void *at; };
static_assert(sizeof(AcpiObject) == 0x18 && sizeof(AcpiList) == 0x10 && sizeof(AcpiBuffer) == 0x10, "ACPICA layout");

// Function pointer table resolved from IOThunderboltFamily (all names verified in the 9.3.3 of macOS
// 15.8.3 24H241 and in the 9.3.3 of macOS 26.7.5 25G450: same version number, different binaries).
struct AppleFns {
	// -tbxrtpc only
	IOReturn (*usbPortForcePower)(void *port, uint32_t state, uint32_t ms);   // AppleUSBHostPort::forcePower
	void (*nhiStartPowerSavingsTimer)(void *nhi);
	IOReturn (*nhiExitPowerSavings)(void *nhi, bool force);
	// IOThunderboltTransmitCommand
	IOMemoryDescriptor *(*txGetMD)(TxCommand *);
	uint64_t (*txGetLength)(TxCommand *);
	void (*txSetLength)(TxCommand *, uint64_t);
	uint8_t (*txGetEOF)(TxCommand *);
	void (*txSetEOF)(TxCommand *, uint8_t);
	void (*txSetSOF)(TxCommand *, uint8_t);
	void *(*txGetDMACommand)(TxCommand *);             // optional
	void *(*rxGetDMACommand)(RxCommand *);             // optional

	// IOThunderboltReceiveCommand
	IOMemoryDescriptor *(*rxGetMD)(RxCommand *);
	uint64_t (*rxGetRecvLength)(RxCommand *);
	uint8_t (*rxGetEOF)(RxCommand *);

	// IOThunderboltControlPath
	void (*cpCompleteCommand)(ControlPath *, ConfigCommand *, int);

	// IOThunderboltConfigCommand
	uint64_t (*cmdGetRoute)(ConfigCommand *);
	int (*cmdSetRoute)(ConfigCommand *, uint64_t);
	int (*cmdSubmitSync)(ConfigCommand *);
	uint64_t (*cmdGetTimeout)(ConfigCommand *);        // microseconds per try; optional, both or none
	int (*cmdSetTimeout)(ConfigCommand *, uint64_t);

	// IOThunderboltConfigReadCommand (used as the carrier for ICM commands)
	ConfigCommand *(*readWithController)(Controller *);
	int (*readSetSpace)(ConfigCommand *, uint32_t);
	int (*readSetLength)(ConfigCommand *, uint32_t);
	int (*readSetOffset)(ConfigCommand *, uint32_t);
	int (*readSetPort)(ConfigCommand *, uint32_t);
	int (*readSetRespMD)(ConfigCommand *, IOMemoryDescriptor *);

	// IOThunderboltController / IOThunderboltConnectionManager
	ConnManager *(*ctrlGetConnMgr)(Controller *);
	ControlPath *(*ctrlGetControlPath)(Controller *);
	void (*cmStartRescan)(ConnManager *);

	// misc
	uint32_t (*crc32)(const void *, uint32_t);
	const OSMetaClass *mcController;
	// root switch retries (optional, all or none)
	void (*portSetBusy)(void *port, bool busy);   // IOThunderboltPort::setBusyState
	void *(*cmGetNHIPort)(ConnManager *);         // IOThunderboltConnectionManager::getNHIPort
	void *(*cmGetRootSwitch)(ConnManager *);      // IOThunderboltConnectionManager::getRootSwitch
	const OSMetaClass *mcPort;                    // IOThunderboltPort::gMetaClass
	// Thunderbolt networking (only with -tbxbridge, all or none)
	void (*rxSetEOF)(RxCommand *, uint8_t);
	void (*rxSetRecvLength)(RxCommand *, uint64_t);
	void *(*ctrlGetLocalNode)(Controller *);
	void (*nodeGetDomainUUID)(void *localNode, uint8_t *uuid);
	Port *(*ctrlGetNHIPort)(Controller *);
	Port *(*pathGetSrcPort)(Path *);
	Port *(*pathGetDstPort)(Path *);
	uint32_t (*pathGetSrcHop)(Path *);            // allocated HopIDs; on the NHI port that is the ring
	uint32_t (*pathGetDstHop)(Path *);
	uint64_t (*portGetRoute)(Port *);
	uint32_t (*portGetNumber)(Port *);
	uint16_t (*portGetMaxInHop)(Port *);
	void (*portSetMaxInHop)(Port *, uint16_t);
	// ACPICA in AppleACPIPlatform (only with -tbxrtpc): handle nullptr and a path from the root, status 0 = fine
	int (*acpiEvaluate)(void *handle, const char *path, AcpiList *args, AcpiBuffer *result);   // AcpiEvaluateObject
	int (*acpiGetHandle)(void *handle, const char *path, void **out);                          // AcpiGetHandle
};

// Original function pointers of routed functions.
struct Originals {
	// diagnostics (0.1.0-pre.6): scan-count bookkeeping and Apple's sleep sequence, logging only
	mach_vm_address_t ctrlIncScan {0};
	mach_vm_address_t ctrlDecScan {0};
	mach_vm_address_t ctrlIncClientScan {0};
	mach_vm_address_t ctrlDecClientScan {0};
	mach_vm_address_t tunIncScan {0};
	mach_vm_address_t tunDecScan {0};
	mach_vm_address_t tunIncClientScan {0};
	mach_vm_address_t tunDecClientScan {0};
	mach_vm_address_t ctrlSleep {0};
	mach_vm_address_t nhiT3EarlySleep {0};
	mach_vm_address_t nhiT3Sleep {0};
	mach_vm_address_t nhiT3LateSleep {0};
	mach_vm_address_t nhiSignalGo2Sx {0};
	mach_vm_address_t nhiWaitOk2Go2Sx {0};
	mach_vm_address_t nhiEnablePower {0};
	mach_vm_address_t xhcRtpc {0};
	mach_vm_address_t nhiSetL1Enable {0};
	mach_vm_address_t nhiBaseSleep {0};
	mach_vm_address_t halEarlySleep {0};
	mach_vm_address_t halLateSleep {0};

	mach_vm_address_t checkPacket {0};
	mach_vm_address_t rxCallback {0};
	mach_vm_address_t scan {0};
	mach_vm_address_t rescan {0};
	mach_vm_address_t wakeScan {0};
	mach_vm_address_t earlyWakeScan {0};
	mach_vm_address_t poweredStart {0};
	mach_vm_address_t lateSleep {0};       // lateSleep() up to macOS 15, lateSleep(bool) on macOS 26
	mach_vm_address_t cmdInit {0};
	mach_vm_address_t willShutdown {0};
	mach_vm_address_t createRootSwitch {0};
	mach_vm_address_t ctrlStart {0};
	mach_vm_address_t eepromSetRoute {0};
	mach_vm_address_t eepromSetCap {0};
	mach_vm_address_t pathActivateSync {0};
	mach_vm_address_t pathDeactivateSync {0};
	mach_vm_address_t txQueueE2E {0};
	mach_vm_address_t txBindToMapper {0};
	mach_vm_address_t queueDequeue {0};
	mach_vm_address_t rxBindToMapper {0};
	mach_vm_address_t txQueueMapper {0};
	mach_vm_address_t rxQueueMapper {0};
};

enum class IcmState : uint32_t {
	Unknown = 0,       // not probed yet
	NotIcm,            // FW_STS.ICM_EN == 0 and never seen set: not in ICM mode -> pass-through
	NotSupported,      // not an Alpine Ridge NHI (the only state that is never looked at again)
	SafeMode,          // ICM firmware in safe mode
	NoResponse,        // ICM running but DRIVER_READY got no answer (keep protecting ICM)
	Ready,             // DRIVER_READY acknowledged
	Unloaded,          // DRV_UNLOADS sent (system sleep / shutdown)
	Unusable,          // ICM owns the fabric but cannot be driven now (NVM not authenticated, unexpected
	                   // mode, ICM_EN dropped): writes stay shadowed, looked at again at every scan
};

enum WritePolicy : uint32_t {
	WriteShadowAll   = 0,  // every write is shadowed
	WritePassEeprom  = 1,  // EEPROM bit-bang register writes reach the router (DROM reads); rest shadowed
	WritePassAll     = 2,  // diagnostic: nothing is shadowed (Apple writes hit the hardware!)
};

enum ShadowMode : uint32_t {
	ShadowMasked = 0,      // pin only the bits Apple changed (relative to hw at write time)
	ShadowPure   = 1,      // pin the whole dword (literal "return what it wrote")
};

struct Stats {
	uint64_t tx[16];
	uint64_t rx[16];
	uint64_t writesShadowed;
	uint64_t writesPassed;
	uint64_t requestsSwallowed;
	uint64_t readsOverlaid;
	uint64_t shadowAutoUnpinned;
	uint64_t shadowFull;
	uint64_t icmCommands;
	uint64_t icmCommandFailures;
	uint64_t icmEvents;
	uint64_t icmStrayResponses;
	uint64_t rescans;
	uint64_t approvals;
	uint64_t txUnmapped;
	uint64_t kicks;
	uint64_t readsUnattributed;   // port/hop-space read response that matched no in-flight request
	uint64_t eepromOps;           // EEPROM bit-bang frames (counted, not traced: thousands per DROM)
	uint64_t adaptersHidden;      // route-0 adapter-type reads reported inactive (no PCI bridge)
	uint64_t go2sxDeferred;       // Apple GO2SX requests held until the ICM was unloaded
	uint64_t rootRetries;         // createRootSwitch retried while the ICM was still busy
	uint64_t rxCrcErrors;         // read/error responses with a bad CRC, left to Apple untouched
	uint64_t timeoutsRestored;    // commands created with macOS 26's 50 ms default, set back to 100 ms
	// Thunderbolt networking
	uint64_t xdPeers;             // XDOMAIN_CONNECTED events taken
	uint64_t xdReadsAnswered;     // reads of the peer's router ended with "loop"
	uint64_t xdUuidsAnswered;     // UUID requests answered from the ICM event
	uint64_t xdUuidSwaps;         // frames in which a UUID was exchanged
	uint64_t xdBondingRefused;
	uint64_t xdApproved, xdApproveFailures;
	uint64_t xdDisconnects;
	uint64_t xdFastBinds, xdFastRxBinds;
	uint64_t xdFastMapper[2];     // by direction: each has a thread of its own
	uint64_t xdRetrains;
	uint64_t xdPortFixes;         // hop entries of the NHI that Apple addressed to port 0
};

struct TraceEntry {
	uint64_t time;
	uint64_t route;
	uint32_t addr;     // CPU-order address dword (or ICM dword0)
	uint16_t length;   // bytes on the wire
	uint8_t  pdf;
	uint8_t  flags;    // TraceFlags
};

enum TraceFlags : uint8_t {
	TrTx        = 1 << 0,
	TrRx        = 1 << 1,
	TrShadowed  = 1 << 2,  // write converted into a read
	TrSwallowed = 1 << 3,  // non-write request suppressed
	TrOverlay   = 1 << 4,  // read response patched from shadow
	TrIcm       = 1 << 5,  // ICM command / response / event
	TrConsumed  = 1 << 6,  // never shown to Apple
};

static constexpr size_t kTraceSize = 1024;
static constexpr size_t kMaxPending = 8;
static constexpr size_t kMaxEeprom = 16;
static constexpr size_t kEventSlots = 8;

enum PendingKind : uint8_t {
	PkWrite      = 1,        // shadowed write
	PkSwallow    = 2,        // swallowed request, ends with success
	PkLoop       = 3,        // read of another host's router, ends with kStatusLoop
	PkUuid       = 4,        // XDomain UUID request, turned into the peer's answer
	PkRefuse     = 5,        // XDomain link change request, turned into an error answer
};

// What IOThunderboltConfigReadCommand::complete() makes of error code 8 ("loop") in 15.8.3 and 26.7.5:
// the router at the other end belongs to another host. The only status that lets
// IOThunderboltSwitch::discoverXDomainLinksForPort() go on to processXDomainChild().
static constexpr int kStatusLoop = (int)0xe0074108;

struct Pending {
	ConfigCommand *cmd;
	uint64_t route;
	uint32_t sentAddr;       // address dword actually transmitted (CPU order)
	uint32_t space, port, offset, length;
	uint8_t  kind;           // PendingKind
	uint64_t stamp;
	uint32_t data[64];       // Apple's write payload, wire order
};

// One per IOThunderboltEEPROM. Apple calls setRouteString() and then setCapabilityOffset() before
// every DROM read (IOThunderboltSwitch::readEEPROM / checkUIDMatch), so a window may be disarmed
// (haveCap = false) at any time: the next read arms it again.
struct EepromWindow {
	Eeprom  *obj;
	uint64_t route;
	uint64_t stamp;          // last setter call, for eviction
	uint32_t cap;
	bool     haveRoute, haveCap;
};

struct IcmEvent {
	uint32_t len;
	uint8_t  data[kMaxPacket];
};

// What Apple does for every frame of the network and what this plugin leaves out: item 9 in tbx_bridge.cpp.
enum FastBits : uint32_t { FastBind = 1, FastQueues = 2, FastRxBind = 4, FastMapper = 8, FastAll = 15 };

// For experiments (sysctl debug.tbxtrial): after a Linux computer whose path was approved an X5 comes up on the second
// lane only; without a path it does not (one run each way on 2026-12-29). What about the path does it? Every bit
// changes one thing, 0 is the normal way.
enum TrialBits : uint32_t {
	TrialNoApprove    = 1,                 // APPROVE_XDOMAIN is not sent; the other computer still does its part
	TrialNoDisconnect = 2,                 // DISCONNECT_PA / PB is never sent
	TrialShortGap     = 4,                 // its two steps follow each other as closely as in Linux (10-50 us, not 1 ms+)
	TrialLateDrop     = 8,                 // after a pull it is sent when Apple lets go of a path, not at once
	TrialTxE2E        = 16,                // flow control on the transmit ring as Apple wants it
	TrialSnap         = 32,                // take a snapshot right before the path is approved
	TrialClean        = 64,                // empty port after disconnect: restore NHI +0x5, switch +0x2b and hops
	TrialCleanReload  = 128,               // after TrialClean: cycle both lanes off/on and reload ICM handshake
	TrialAll          = 255,
};
#define TBX_HAS_CLEAN 1

#define TBX_HAS_RTPC 1

// 0.4.0, only with -tbxrtpc: the chip's power is cut by itself after a computer, and after a
// Thunderbolt device too if debug.tbxcutdevice says so (-tbxnoautocut or debug.tbxautocut=0
// switches that off), or on request (debug.tbxrtpc). See tbx_rtpc.cpp, and tbx_power.cpp for the power itself.
enum RtpcWhat : uint32_t { RtpcUsb = 1, RtpcTbt = 2, RtpcAll = 3, RtpcCut = 4, RtpcLook = 8 };
enum RtpcPhase : uint32_t { RtpcIdle = 0, RtpcChecking, RtpcUsbDown, RtpcTbtDown, RtpcBothDown, RtpcPowerOff, RtpcComingBack };
enum RtpcResult : int { RtpcNever = 0, RtpcRunning = 1, RtpcOk = 2, RtpcTrouble = 3, RtpcRefused = 4, RtpcLost = 5 };
enum RtpcTbtSeen : uint32_t { TbtNone = 0, TbtThere, TbtGone, TbtOther };   // Other: USB or DP is on the connector since
struct Rtpc {
	bool     on {false};                   // boot-arg -tbxrtpc: the hooks are there
	bool     nhiHook {false}, xhcHook {false};
	volatile uint32_t tbt {TbtNone};       // what the connector carried last, see rtpcTbtEvent()
	uint32_t what {0};
	volatile uint32_t phase {RtpcIdle};
	volatile int      result {RtpcNever};
	volatile bool     entering {false};    // the timer runs: an NHIType3::sleep() with its byte set is ours, the ICM goes first
	volatile bool     moving {false};      // right now, in that sleep: powerEpoch moves because of us
	volatile bool     hold {false};        // the NHI sleeps: no handshake, no MMIO
	volatile bool     unloaded {false};    // and the firmware confirmed in this round that it was unloaded before
	bool              lengthKnown {false}; // see rtpcLengthKnown()
	volatile uint32_t timerMs {2000};      // Apple's idle timer in our rounds; Apple's own value: 10 s
	volatile uint32_t offMs {1000};        // the chip without power; if that is too short it goes up to 3 s by itself
	volatile uint32_t epoch {0};           // powerEpoch as we left it
	volatile uint32_t nhiOff {0}, nhiOn {0}, xhcOff {0}, xhcOn {0};
	// the automatic cut
	volatile bool     automatic {false};   // as soon as the hooks are there, unless -tbxnoautocut or the sysctl says no
	volatile bool     dirty {false};       // a computer's path was approved since the chip last started
	volatile bool     device {false};      // a Thunderbolt device was there since then
	volatile bool     devices {false};     // debug.tbxcutdevice: a device is a reason for a cut as well; off as it comes
	volatile bool     own {false};         // the round that runs was started by itself
	volatile bool     leaving {false};     // the system is about to sleep, restart or switch off
	volatile uint32_t events {0};          // Thunderbolt partners that came or went, ever
	volatile uint64_t goneAt {0};          // ms, when the last Thunderbolt partner left
	volatile uint32_t cuts {0};            // automatic cuts that worked
	uint32_t          misses {0};          // automatic rounds in a row that did not get as far as the cut
	const char *volatile stopped {nullptr};// one failed: none until the next start of the Mac, and why
	const char *volatile waits {nullptr};  // why it has not started yet
};

struct State {
	// configuration (boot-args)
	uint32_t mode        {1};          // tbxmode: 0 = monitor only, 1 = translate
	uint32_t writePolicy {WritePassEeprom};
	uint32_t shadowMode  {ShadowMasked};
	uint32_t unpinReads  {32};         // tbxunpin: auto-unpin a pinned dword after N reads (0 = never)
	bool     verbose     {false};
	bool     rescanOnEvent {true};
	bool     autoApprove {true};
	bool     allowAllDevs {true};
	bool     deferGo2Sx  {true};       // -tbxnodefer: let Apple send GO2SX before the ICM is unloaded
	uint64_t hideOverride {~0ULL};     // tbxhide=<port mask>: route-0 PCIe adapters to report inactive
	bool     fixDomainUuid {true};     // -tbxnouuid: keep Apple's random per-boot Domain UUID
	bool     bridge      {false};      // -tbxbridge: Thunderbolt networking (off: nothing below changes)
	bool     bridgeRetrain {true};     // -tbxnoretrain: leave a connection the firmware made alone as it is
	bool     bridgeTxE2E {false};      // -tbxtxe2e: flow control on the transmit ring as Apple wants it (slow)
	uint32_t bridgeFast {FastAll};     // tbxfast=<bits>: work per frame that is left out
	volatile uint32_t trial {0};       // TrialBits, set at run time only

	// resolved Apple API / originals
	AppleFns   fn {};
	Originals  org {};
	bool       hooksReady {false};

	// live objects
	Controller  *ctrl {nullptr};
	ControlPath *cp {nullptr};
	ConnManager *cm {nullptr};

	// NHI
	::IOPCIDevice *nhiPci {nullptr};
	IOMemoryMap *nhiMap {nullptr};
	volatile uint8_t *nhi {nullptr};
	uint16_t     nhiDevice {0};
	uint32_t     pciDevsBehindUp {0};  // device numbers present behind the Alpine Ridge upstream bridge
	uint64_t     hidePortMask {0};     // route-0 adapters whose type is reported inactive
	volatile bool inNhiLateSleep {false};
	volatile bool go2sxPending {false};

	// ICM
	IOLock      *icmLock {nullptr};
	IcmState     icmState {IcmState::Unknown};
	volatile bool translate {false};    // true while ICM owns the fabric
	bool         icmSeen {false};       // ICM_EN was read as 1 since boot: never fall back to pass-through
	// Power transitions. goingDown: the ICM is being unloaded for sleep. shutdown: final, never cleared.
	// powerEpoch moves at every transition, so a handshake that was overtaken by one knows it.
	volatile bool goingDown {false};
	volatile bool shutdown {false};
	volatile uint32_t powerEpoch {0};
	// When DRIVER_READY went out in this power cycle: right after it the firmware reports what is already
	// connected. 0 = not yet, or unloaded for sleep: nothing that arrives now is worth keeping.
	uint64_t     announcedAbs {0};
	uint32_t     fwMode {0xff};
	uint32_t     fwStsSeen {0};         // last FW_STS / OUTMAIL_CMD read while the NHI was known awake;
	uint32_t     outmailSeen {0};       // publishing never touches MMIO itself
	uint32_t     securityLevel {0xff};
	uint8_t      romver {0}, ramver {0};
	uint16_t     icmInfo {0};
	bool         rtd3 {false};

	// carrier (Apple read command that transports our ICM commands)
	ConfigCommand *carrier {nullptr};
	IOBufferMemoryDescriptor *carrierBuf {nullptr};
	volatile bool carrierArmed {false};
	volatile bool carrierInFlight {false};
	volatile bool icmRespReady {false};
	uint8_t       icmReq[kMaxPacket];
	uint32_t      icmReqLen {0};
	uint8_t       icmResp[kMaxPacket];
	uint32_t      icmRespLen {0};
	// The carrier can also be one real config access to the host router (carrierPdf READ / WRITE). It goes
	// around the shadow, so it is only used for what the ICM is known to need. icmRespReady = answered.
	uint8_t       carrierPdf {PDF_ICM_CMD};
	uint32_t      carrierAddr {0}, carrierValue {0};

	// translation state (touched on Apple's control-path work loop)
	IOSimpleLock *lock {nullptr};
	Pending      pending[kMaxPending] {};
	// The one request Apple has on the wire (ControlPath keeps a single outstanding request).
	ConfigCommand *inflight {nullptr};
	uint64_t     inflightRoute {0};
	uint32_t     inflightAddr {0};      // Apple's address dword, with the port it asked for
	bool         inflightIsRead {false};
	bool         inflightWasPort0 {false};  // sent to hostAdapter instead: the answer has to say port 0 again
	uint32_t     hostAdapter {0};       // the NHI's adapter number, as the host router names it in its answers
	uint32_t     errorsToLog {0};       // refused config requests still worth a line since the last peer came

	// diagnostics
	bool         diag {false};              // -tbxdiag: logging-only hooks and per-write log lines (0.1.0-pre.9: off by default)
	uint64_t     kcSlide {0};               // actual - unslid, for return addresses in the Log
	volatile int32_t scanNet {0};           // IOThunderboltController scan count as seen by us
	volatile int32_t clientScanNet {0};
	EepromWindow eeprom[kMaxEeprom] {};

	// ICM events -> thread
	IcmEvent      events[kEventSlots] {};
	uint32_t      evHead {0}, evTail {0};
	thread_call_t evCall {nullptr};
	thread_call_t rescanCall {nullptr};
	thread_call_t publishCall {nullptr};
	thread_call_t kickCall {nullptr};
	thread_call_t laneCall {nullptr};      // the record of the two lanes

	Rtpc         rtpc {};

	// diagnostics
	Stats        stats {};
	TraceEntry   trace[kTraceSize] {};
	uint32_t     traceNext {0};
	uint32_t     gen {0};              // bumped on every trace/log entry: publish only when it moved
};

extern State g;

// kern_tbx.cpp
void readConfiguration();

// tbx_xlate.cpp
bool initTranslation();
bool onTransmit(ControlPath *cp, ConfigCommand *cmd, TxCommand *tx);   // inside checkPacketUnderSizeLimit
bool onReceive(ControlPath *cp, RxCommand *rx);                        // true = consumed
void shadowClear(bool keepRoot);
void pendingClear();
void traceAdd(uint8_t flags, uint8_t pdf, uint64_t route, uint32_t addr, uint32_t len);
void eepromNoteRoute(Eeprom *e, uint64_t route);
void eepromNoteCap(Eeprom *e, uint32_t cap);
void eepromDisarm(uint32_t link, uint32_t depth);   // devices at or below this ICM link/depth are gone
void eepromDisarmAll();
uint8_t *packetBytes(IOMemoryDescriptor *md);
void swallowRequest(ConfigCommand *cmd, TxCommand *tx, uint8_t *buf, uint32_t len, uint64_t route, uint8_t pdf, PendingKind kind);
void sealPacket(uint8_t *buf, uint32_t bodyBytes);
bool rxCrcOk(const uint8_t *buf, uint32_t len);

// tbx_icm.cpp
bool initIcm();
uint32_t nhiCaps();                                 // REG_CAPS, all ones without a mapping; NHI must be awake
void noteController(Controller *ctrl);
void controllerStarting(Controller *ctrl);
bool ensureIcmReady(const char *why);
bool icmBeforeSleep();                                       // true: the firmware confirmed both, save and unload
bool icmSleepPending();
void icmBeforeShutdown();
void queueIcmEvent(const uint8_t *wire, uint32_t len);
void scheduleRescan(uint32_t delayMs);
void scheduleKick(uint32_t delayMs);
void schedulePublish();
void keepCommandTimeout(ConfigCommand *cmd);        // right after a command was initialized, still idle
bool rootRetryAllowed(uint32_t done, uint64_t startAbs);   // createRootSwitch retries: count and time budget
IOReturn icmApproveXDomain(const IcmFrApproveXDomain *rq);  // thread context, never with the controller gate held
IOReturn icmDisconnectXDomain(uint32_t connector);          // mailbox only: allowed with the gate held
IOReturn icmRetrainConnector(uint32_t connector, uint32_t epoch);   // thread context; success = both lanes went off and on
IOReturn icmSweepHop(uint32_t port, uint32_t hop, uint32_t *was);   // NotFound = nothing of ours left there
IOReturn icmCleanAfterXDomain(uint32_t connector, uint32_t rxPort, uint32_t rxHop, uint32_t txRing, bool reload,
                              uint32_t epoch);
IOReturn icmSetTrial(uint32_t bits);                        // TrialBits; refused while a computer is there
IOReturn icmSnap(uint32_t tag);                             // thread context: reads the host router's registers
bool beginSnapRead();
void endSnapRead();
const uint32_t *snapSlot(uint32_t i, uint32_t *words);      // i-th snapshot kept, oldest first, or nullptr
const char *laneLine(uint32_t i);                            // the record of the two lanes: line i or nullptr
IOReturn icmAnnounceAgain();                                // thread context; the ICM reports what is connected

IOReturn icmReadLanes(uint32_t cs1[2]);                      // both lanes of the connector, straight from the hardware
bool lanesEmpty(const uint32_t cs1[2]);
IOReturn icmReadLc(uint32_t *v);                             // switch +0x1a0: 01003300 after a reset of the chip
IOReturn icmReadPlug(uint32_t v[2]);                        // is there a plug at all, of any protocol
bool plugAbsent(const uint32_t v[2]);

// tbx_rtpc.cpp
bool rtpcTimerKnown(const uint8_t *code);
bool rtpcLengthKnown(const uint8_t *code);                  // the timer's length is where we take it to be
IOReturn rtpcSetTimer(uint32_t ms);                         // for the next rounds: how long Apple's idle timer runs
IOReturn rtpcSetOff(uint32_t ms);                           // and how long the power stays away
bool rtpcWayBackKnown(const uint8_t *code);
bool rtpcListen();                                          // to what the system says about sleep and shutdown
void rtpcTbtEvent(bool there);                               // the firmware reported a Thunderbolt partner or its end
void rtpcPortTick();                                        // now and then: did USB or DP use the connector since?
void rtpcNhiSleeping(void *nhi);                                   // NHIType3::sleep() begins
void rtpcNhiPower(bool on);                                 // NHIType3::enablePower(): RTPC
void rtpcNhiAwake();                                        // a wake scan begins: its registers answer again
void rtpcXhcPower(uint32_t on);                             // AppleUSBXHCIAR::callAcpiRtpcMethod()
IOReturn rtpcTrial(uint32_t what);                          // RtpcWhat; starts a round and returns
void rtpcPathApproved();                                    // the firmware set up a computer's path: the chip needs a cut later
void rtpcDeviceSeen();                                      // a Thunderbolt device is there: a reason too, if asked for
IOReturn rtpcSetDevices(bool on);                           // debug.tbxcutdevice; also for a device that is there or gone already
bool rtpcNeedsCut();
void rtpcChipSeen(uint32_t lc);                             // the link controller's register was read anyway
void rtpcSetAutomatic(bool on);
const char *rtpcAutoState();                                // for ioreg

// tbx_power.cpp
const char *powerSwitchUnknown(IOPCIDevice *root);          // nullptr: the firmware's switch can be used
int powerLink(IOPCIDevice *root);                           // 1 up, 0 down, -1 unknown
int powerForce(bool on);                                    // 0 or why not (ACPICA status)
uint32_t powerBuses(IOPCIDevice *root);
bool powerChipAnswers(IOPCIDevice *root, IOPCIDevice *chip, uint32_t id, uint32_t buses);
void powerLogPort(IOPCIDevice *root, IOPCIDevice *chip, const char *when);
void powerLook(IOPCIDevice *root, IOPCIDevice *chip);

// tbx_bridge.cpp
bool initBridge();
void bridgeNoteEvent(const uint8_t *wire, uint32_t len);    // RX path, before the event is queued
uint32_t bridgeNhiAddress(uint8_t *buf, uint32_t len, uint32_t addr);   // route 0 config request; returns its address
bool bridgeTransmit(ConfigCommand *cmd, TxCommand *tx, uint8_t *buf, uint32_t len, uint8_t pdf, uint64_t route);
void bridgeReceive(uint8_t *buf, uint32_t len, uint8_t pdf, uint64_t route);
bool bridgeAnswer(RxCommand *rx, uint8_t *buf, const Pending &p);
void bridgePathActivated(Path *path);
void bridgePathDeactivating(Path *path);
bool bridgeHolds(uint32_t connector, uint32_t epoch);       // peer still waiting for its lanes, no sleep since epoch
bool bridgeTxFlowControl(bool wanted);                      // what a transmit queue gets when Apple wants this
bool bridgeBound(TxCommand *cmd, const void *mapper);       // true = nothing to do
bool bridgeBound(RxCommand *cmd, const void *mapper);
bool bridgeNoMapper(const void *queue, bool receive);       // true = no need to look for one
void bridgeMapperSeen(const void *queue, bool receive, const void *mapper);
bool bridgeQueueLayoutKnown(const uint8_t *code);           // of dequeueCommand(), before it is hooked
bool bridgeQueueEmpty(const void *queue);
void bridgeReset();                                         // the ICM was unloaded
bool bridgeSetTrialIfIdle(uint32_t bits);
bool bridgeIsIdle();                                        // true when no peer, path or deferred bridge work exists
uint32_t bridgeSummary(bool *approved);                     // peers present, any path approved

} // namespace tbx

#endif /* tbx_hpp */
