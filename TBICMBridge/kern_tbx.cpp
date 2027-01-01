//
//  kern_tbx.cpp
//  TBICMBridge
//
//  Lilu plugin entry: resolve Apple's IOThunderboltFamily API and route the hook points.
//
//  macOS 26 (checked against 26.7.5 25G450): all names below still exist except
//  IOThunderboltController::lateSleep(), which became lateSleep(bool). AppleThunderboltNHI::
//  lateSleepInternal() calls it at the same place (always with false), so the hook moves with it.
//
//  Hook table (IOThunderboltFamily 9.3.3, macOS 15.8.3 24H241; addresses are the unslid
//  BootKernelExtensions.kc addresses found with REA/Ghidra, for reference only - everything is
//  resolved by symbol at run time):
//
//   0xffffff8002a4c0f2  IOThunderboltControlPath::checkPacketUnderSizeLimit(cmd, tx)   TX choke point
//   0xffffff8002a4a000  IOThunderboltControlPath::rxCommandCallback(ctx, status, rx)  RX choke point
//   0xffffff8002a456fe  IOThunderboltConnectionManager::scan(void*)                    first root read
//   0xffffff8002a45d96  IOThunderboltConnectionManager::rescan(void*)
//   0xffffff8002a453ba  IOThunderboltConnectionManager::wakeScan(void*)
//   0xffffff8002a44d4c  IOThunderboltConnectionManager::earlyWakeScan(void*)
//   0xffffff8002a294e6  IOThunderboltController::poweredStart()
//   0xffffff8002a2ca5c  IOThunderboltController::lateSleep()
//   0xffffff8002a2e3c8  IOThunderboltController::systemWillShutdown(unsigned)          optional
//   0xffffff8002af796c  IOThunderboltEEPROM::setRouteString(unsigned long long)        optional
//   0xffffff8002af781e  IOThunderboltEEPROM::setCapabilityOffset(unsigned)             optional
//   0xffffff8002a94972  IOThunderboltPath::activateSynchronous()                       -tbxbridge
//                       IOThunderboltPath::deactivateSynchronous()                     -tbxbridge
//

#include <Headers/plugin_start.hpp>
#include <Headers/kern_api.hpp>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <sys/sysctl.h>

#include "tbx.hpp"

namespace tbx {
State g;
}

using namespace tbx;

static const char *pathIOTBF[] {
	"/System/Library/Extensions/IOThunderboltFamily.kext/Contents/MacOS/IOThunderboltFamily",
};
static const char *pathNHI[] {
	"/System/Library/Extensions/AppleThunderboltNHI.kext/Contents/MacOS/AppleThunderboltNHI",
};

// [0] IOThunderboltFamily: translation hooks. [1] AppleThunderboltNHI: GO2SX ordering on sleep
// (0.1.0-pre.7, -tbxnodefer disables it) and logging-only hooks on Apple's sleep sequence (-tbxdiag).
static KernelPatcher::KextInfo kexts[] {
	{"com.apple.iokit.IOThunderboltFamily", pathIOTBF, arrsize(pathIOTBF), {true}, {}, KernelPatcher::KextInfo::Unloaded},
	{"com.apple.driver.AppleThunderboltNHI", pathNHI, arrsize(pathNHI), {true}, {}, KernelPatcher::KextInfo::Unloaded},
};
static KernelPatcher::KextInfo &kextIOTBF = kexts[0];
static KernelPatcher::KextInfo &kextNHI = kexts[1];

// -tbxrtpc only: asked for separately, so without it Lilu never looks at the USB drivers for us.
static const char *pathUsbHost[] {
	"/System/Library/Extensions/IOUSBHostFamily.kext/Contents/MacOS/IOUSBHostFamily",
};
static const char *pathUsbXhci[] {
	"/System/Library/Extensions/IOUSBHostFamily.kext/Contents/PlugIns/AppleUSBXHCIPCI.kext/Contents/MacOS/AppleUSBXHCIPCI",
};
static KernelPatcher::KextInfo kextsUsb[] {
	{"com.apple.iokit.IOUSBHostFamily", pathUsbHost, arrsize(pathUsbHost), {true}, {}, KernelPatcher::KextInfo::Unloaded},
	{"com.apple.driver.usb.AppleUSBXHCIPCI", pathUsbXhci, arrsize(pathUsbXhci), {true}, {}, KernelPatcher::KextInfo::Unloaded},
};

static const char *pathAcpi[] {
	"/System/Library/Extensions/AppleACPIPlatform.kext/Contents/MacOS/AppleACPIPlatform",
};
static KernelPatcher::KextInfo kextAcpi[] {             // nothing of it is changed, two functions are called
	{"com.apple.driver.AppleACPIPlatform", pathAcpi, arrsize(pathAcpi), {true}, {}, KernelPatcher::KextInfo::Unloaded},
};

// Unslid BootKC address of IOThunderboltControlPath::completeCommand, used only with -tbxdiag to turn
// return addresses in the Log into addresses that match the extracted binaries. Exact for these two
// builds; on any other build the logged caller addresses are off by a constant.
static constexpr mach_vm_address_t kUnslidCompleteCommand24H241 = 0xffffff8002a4a3b6ULL;
static constexpr mach_vm_address_t kUnslidCompleteCommand25G450 = 0xffffff8002bd92a6ULL;

// ---------------------------------------------------------------------------------------------
// Wrappers. They must stay pass-through whenever hooksReady is false.
// ---------------------------------------------------------------------------------------------

static bool wrapCheckPacket(ControlPath *cp, ConfigCommand *cmd, TxCommand *tx) {
	if (g.hooksReady && cmd && tx)
		onTransmit(cp, cmd, tx);
	return FunctionCast(wrapCheckPacket, g.org.checkPacket)(cp, cmd, tx);
}

static void wrapRxCallback(ControlPath *cp, void *ctx, int status, RxCommand *rx) {
	if (g.hooksReady && status == kIOReturnSuccess && rx && onReceive(cp, rx)) {
		// kIOReturnAborted: Apple skips listeners/matching, recycles the rx frame and kicks
		// the transmitter (the path used when the ring is torn down).
		FunctionCast(wrapRxCallback, g.org.rxCallback)(cp, ctx, kIOReturnAborted, rx);
		return;
	}
	FunctionCast(wrapRxCallback, g.org.rxCallback)(cp, ctx, status, rx);
}

static void noteConnManager(ConnManager *cm) {
	if (cm && g.cm != cm)
		g.cm = cm;
}

static int wrapScan(ConnManager *cm, void *arg) {
	noteConnManager(cm);
	if (g.hooksReady)
		ensureIcmReady("scan");
	return FunctionCast(wrapScan, g.org.scan)(cm, arg);
}

static int wrapRescan(ConnManager *cm, void *arg) {
	noteConnManager(cm);
	if (g.hooksReady)
		ensureIcmReady("rescan");
	int r = FunctionCast(wrapRescan, g.org.rescan)(cm, arg);
	schedulePublish();
	return r;
}

static int wrapWakeScan(ConnManager *cm, void *arg) {
	noteConnManager(cm);
	rtpcNhiAwake();
	if (g.hooksReady)
		ensureIcmReady("wakeScan");
	return FunctionCast(wrapWakeScan, g.org.wakeScan)(cm, arg);
}

static int wrapEarlyWakeScan(ConnManager *cm, void *arg) {
	noteConnManager(cm);
	rtpcNhiAwake();
	if (g.hooksReady)
		ensureIcmReady("earlyWakeScan");
	return FunctionCast(wrapEarlyWakeScan, g.org.earlyWakeScan)(cm, arg);
}

static IOReturn wrapPoweredStart(Controller *ctrl) {
	if (g.hooksReady)
		controllerStarting(ctrl);
	return FunctionCast(wrapPoweredStart, g.org.poweredStart)(ctrl);
}

static IOReturn wrapLateSleep(Controller *ctrl) {
	IOReturn r = FunctionCast(wrapLateSleep, g.org.lateSleep)(ctrl);
	if (g.hooksReady)
		icmBeforeSleep();
	return r;
}

// macOS 26: same point in the sleep sequence. The flag only reaches the tunnel interface manager.
static IOReturn wrapLateSleepFlag(Controller *ctrl, bool flag) {
	IOReturn r = FunctionCast(wrapLateSleepFlag, g.org.lateSleep)(ctrl, flag);
	if (g.hooksReady)
		icmBeforeSleep();
	return r;
}

// Every control command passes here once, before anybody can submit it (see keepCommandTimeout).
static bool wrapCmdInit(ConfigCommand *cmd, Controller *ctrl) {
	bool ok = FunctionCast(wrapCmdInit, g.org.cmdInit)(cmd, ctrl);
	if (ok && g.hooksReady)
		keepCommandTimeout(cmd);
	return ok;
}

// Root switch at boot (0.1.0-pre.8). With a device attached at power-on the ICM is still enumerating it
// when it answers DRIVER_READY: on 2026-12-16 Apple's createRootSwitch() read (8 x 100 ms) got no
// answer, Apple gave up 75 ms before the ICM reported the boot device, and no root switch was ever
// created. Linux waits up to 5 s for the same read. Give Apple's call more tries: at least five, and
// 2.4 s in all (0.2.4, see rootRetryAllowed()).
// createRootSwitch() only creates the NHI port on its first call; on failure it leaves the port in
// place with setBusyState(false), so before a retry we put it back to busy as Apple's first call does,
// and clear it again if the retry fails too. The port and root switch are read through Apple's own
// accessors (getNHIPort / getRootSwitch: plain loads of +0x48 / +0x40 in 9.3.3), and the port is
// checked to really be an IOThunderboltPort, so no field offset is hard-coded here (0.1.0).
static void *rootRetryPort(ConnManager *cm) {
	void *port = g.fn.cmGetNHIPort(cm);
	if (!port || g.fn.cmGetRootSwitch(cm))
		return nullptr;
	return OSMetaClassBase::safeMetaCast(static_cast<const OSMetaClassBase *>(port), g.fn.mcPort) ? port : nullptr;
}

static IOReturn wrapCreateRootSwitch(ConnManager *cm) {
	const uint64_t start = mach_absolute_time();
	IOReturn r = FunctionCast(wrapCreateRootSwitch, g.org.createRootSwitch)(cm);
	// Only worth retrying when the ICM is alive (DRIVER_READY answered) but still busy; after a
	// failed handshake or before the post-wake handshake each retry would just burn 800 ms.
	if (r == kIOReturnSuccess || !cm || !g.hooksReady || !g.mode || !g.translate || !g.fn.portSetBusy ||
	    g.icmState != IcmState::Ready)
		return r;
	uint32_t tries = 0;
	while (r != kIOReturnSuccess && !g.goingDown && !g.shutdown && rootRetryAllowed(tries, start)) {
		void *nhiPort = rootRetryPort(cm);
		if (!nhiPort)
			break;
		g.stats.rootRetries++;
		tries++;
		logLine("createRootSwitch -> 0x%x, ICM not answering yet, retry %u", r, tries);
		g.fn.portSetBusy(nhiPort, true);
		r = FunctionCast(wrapCreateRootSwitch, g.org.createRootSwitch)(cm);
		if (r != kIOReturnSuccess)
			g.fn.portSetBusy(nhiPort, false);
	}
	if (tries)
		logLine("createRootSwitch -> 0x%x after %u retries", r, tries);
	else
		logLine("createRootSwitch -> 0x%x, not retried (NHI port %s, root switch %s)", r,
		        g.fn.cmGetNHIPort(cm) ? "present" : "missing", g.fn.cmGetRootSwitch(cm) ? "present" : "missing");
	return r;
}

// Domain UUID (0.1.0-pre.8). IOThunderboltLocalNode::initWithController(), called from
// IOThunderboltController::start(), takes "ThunderboltUUID" (16-byte OSData) from the controller or any
// parent; a real Mac's EFI provides it. Without it Apple generates a random one on every boot. If
// nobody provides it, derive a stable one from this machine's system-id and put it on the NHI
// IOPCIDevice before Apple looks for it. A value from OpenCore DeviceProperties is left alone.
// 0.1.0: the UUID is a SHA-1 name-based (version 5 layout) UUID of the system-id, so the Domain UUID
// that System Information shows no longer reveals the SMBIOS system UUID (0.1.0-pre.8 used a reversible XOR).

// Minimal SHA-1 (FIPS 180-4), self-contained so the kext needs no extra KPI symbol.
namespace {
struct Sha1 {
	uint32_t h[5] {0x67452301U, 0xEFCDAB89U, 0x98BADCFEU, 0x10325476U, 0xC3D2E1F0U};
	uint8_t  buf[64] {};
	uint64_t total {0};
	uint32_t used {0};

	static uint32_t rol(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }
	void block(const uint8_t *p) {
		uint32_t w[80];
		for (int i = 0; i < 16; i++)
			w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
		for (int i = 16; i < 80; i++)
			w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
		uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
		for (int i = 0; i < 80; i++) {
			uint32_t f, k;
			if (i < 20)      { f = (b & c) | (~b & d);           k = 0x5A827999U; }
			else if (i < 40) { f = b ^ c ^ d;                    k = 0x6ED9EBA1U; }
			else if (i < 60) { f = (b & c) | (b & d) | (c & d);  k = 0x8F1BBCDCU; }
			else             { f = b ^ c ^ d;                    k = 0xCA62C1D6U; }
			uint32_t t = rol(a, 5) + f + e + k + w[i];
			e = d; d = c; c = rol(b, 30); b = a; a = t;
		}
		h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
	}
	void update(const void *data, size_t len) {
		auto p = static_cast<const uint8_t *>(data);
		total += len;
		while (len) {
			uint32_t n = 64 - used < len ? 64 - used : (uint32_t)len;
			memcpy(buf + used, p, n);
			used += n; p += n; len -= n;
			if (used == 64) { block(buf); used = 0; }
		}
	}
	void final(uint8_t out[20]) {
		uint64_t bits = total * 8;
		uint8_t pad = 0x80;
		update(&pad, 1);
		pad = 0;
		while (used != 56)
			update(&pad, 1);
		uint8_t len[8];
		for (int i = 0; i < 8; i++)
			len[i] = (uint8_t)(bits >> (56 - 8 * i));
		update(len, 8);
		for (int i = 0; i < 5; i++) {
			out[4 * i] = (uint8_t)(h[i] >> 24); out[4 * i + 1] = (uint8_t)(h[i] >> 16);
			out[4 * i + 2] = (uint8_t)(h[i] >> 8); out[4 * i + 3] = (uint8_t)h[i];
		}
	}
};
} // namespace
static bool machineId(uint8_t out[16]) {
	bool ok = false;
	if (IORegistryEntry *e = IORegistryEntry::fromPath("/efi/platform", gIODTPlane)) {
		if (OSData *d = OSDynamicCast(OSData, e->getProperty("system-id")); d && d->getLength() == 16) {
			memcpy(out, d->getBytesNoCopy(), 16);
			ok = true;
		}
		e->release();
	}
	if (ok)
		return true;
	if (IORegistryEntry *e = IORegistryEntry::fromPath("/", gIOServicePlane)) {
		if (OSString *s = OSDynamicCast(OSString, e->getProperty("IOPlatformUUID"))) {
			const char *p = s->getCStringNoCopy();
			uint32_t n = 0;
			for (; *p && n < 32; p++) {
				int v = (*p >= '0' && *p <= '9') ? *p - '0' : (*p >= 'a' && *p <= 'f') ? *p - 'a' + 10 :
				        (*p >= 'A' && *p <= 'F') ? *p - 'A' + 10 : -1;
				if (v < 0)
					continue;
				out[n / 2] = (uint8_t)((n & 1) ? (out[n / 2] | v) : (v << 4));
				n++;
			}
			ok = n == 32;
		}
		e->release();
	}
	return ok;
}

static void ensureDomainUuid(IOService *provider) {
	if (!g.fixDomainUuid || !provider)
		return;
	if (OSObject *o = provider->copyProperty("ThunderboltUUID", gIOServicePlane)) {
		o->release();
		logLine("ThunderboltUUID already provided: Domain UUID left as is");
		return;
	}
	IOPCIDevice *pci = nullptr;
	IOService *s = provider;
	for (int depth = 0; s && !pci && depth < 8; depth++, s = s->getProvider())
		pci = OSDynamicCast(IOPCIDevice, s);
	uint8_t u[16];
	if (!pci || !machineId(u)) {
		logLine("ThunderboltUUID not set (%s): Apple keeps a random one", pci ? "no system-id/IOPlatformUUID" : "NHI PCI device not found");
		return;
	}
	// Fixed namespace (any constant works; it only has to stay the same) + name = system-id.
	static const uint8_t ns[16] {0x6b, 0x2f, 0x1d, 0x5e, 0x93, 0x0c, 0x4a, 0x71, 0xb8, 0x25, 0xe4, 0x3d, 0x0a, 0x96, 0xc7, 0x52};
	static const char tag[] = "TBICMBridge Thunderbolt Domain UUID";
	uint8_t digest[20];
	Sha1 sha;
	sha.update(ns, sizeof(ns));
	sha.update(tag, sizeof(tag) - 1);
	sha.update(u, sizeof(u));
	sha.final(digest);
	memcpy(u, digest, 16);
	u[6] = (uint8_t)((u[6] & 0x0f) | 0x50);    // version 5 (name-based, SHA-1)
	u[8] = (uint8_t)((u[8] & 0x3f) | 0x80);    // RFC 4122 variant
	if (OSData *d = OSData::withBytes(u, 16)) {
		pci->setProperty("ThunderboltUUID", d);
		d->release();
		logLine("ThunderboltUUID set on NHI: %02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
		        u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
	}
}

static bool wrapCtrlStart(Controller *ctrl, IOService *provider) {
	if (g.hooksReady)
		ensureDomainUuid(provider);
	return FunctionCast(wrapCtrlStart, g.org.ctrlStart)(ctrl, provider);
}

static void wrapWillShutdown(Controller *ctrl, uint32_t spec) {
	if (g.hooksReady)
		icmBeforeShutdown();
	FunctionCast(wrapWillShutdown, g.org.willShutdown)(ctrl, spec);
}

static IOReturn wrapEepromSetRoute(Eeprom *e, uint64_t route) {
	if (g.hooksReady)
		eepromNoteRoute(e, route);
	return FunctionCast(wrapEepromSetRoute, g.org.eepromSetRoute)(e, route);
}

static void wrapEepromSetCap(Eeprom *e, uint32_t cap) {    // void in IOThunderboltFamily 9.3.3
	if (g.hooksReady)
		eepromNoteCap(e, cap);
	FunctionCast(wrapEepromSetCap, g.org.eepromSetCap)(e, cap);
}

// Thunderbolt networking (0.3.0, -tbxbridge): AppleThunderboltIP brings its two paths up and down with
// these. Apple's own hop entry writes still run and stay in the shadow; see tbx_bridge.cpp.
static IOReturn wrapPathActivateSync(Path *path) {
	IOReturn r = FunctionCast(wrapPathActivateSync, g.org.pathActivateSync)(path);
	if (r == kIOReturnSuccess && g.hooksReady && g.bridge)
		bridgePathActivated(path);
	return r;
}

static IOReturn wrapPathDeactivateSync(Path *path) {
	if (g.hooksReady && g.bridge)
		bridgePathDeactivating(path);
	return FunctionCast(wrapPathDeactivateSync, g.org.pathDeactivateSync)(path);
}

// Called while the queue is set up, before its ring exists. The receive queue has a function of its own.
static IOReturn wrapTxQueueE2E(void *queue, bool enable) {
	const bool requested = enable;
	if (g.hooksReady && g.bridge)
		enable = bridgeTxFlowControl(enable);
	IOReturn r = FunctionCast(wrapTxQueueE2E, g.org.txQueueE2E)(queue, enable);
	if (g.hooksReady && g.bridge)
		logLine("trial: TX E2E requested %u passed %u -> 0x%x", (unsigned)requested, (unsigned)enable, r);
	return r;
}

// Several times per frame, on the thread that sends. A smart pointer to a mapper is passed like a plain one.
static IOReturn wrapTxBindToMapper(TxCommand *cmd, void *mapper) {
	return bridgeBound(cmd, mapper) ? kIOReturnSuccess : FunctionCast(wrapTxBindToMapper, g.org.txBindToMapper)(cmd, mapper);
}

static void *wrapQueueDequeue(void *queue) {
	return bridgeQueueEmpty(queue) ? nullptr : FunctionCast(wrapQueueDequeue, g.org.queueDequeue)(queue);
}

// Once per received frame, when its buffer goes back to the ring.
static IOReturn wrapRxBindToMapper(RxCommand *cmd, void *mapper) {
	return bridgeBound(cmd, mapper) ? kIOReturnSuccess : FunctionCast(wrapRxBindToMapper, g.org.rxBindToMapper)(cmd, mapper);
}

// Once per frame before binding. The result carries a reference, so only "none" can be given again.
static void *wrapTxQueueMapper(const void *queue) {
	if (bridgeNoMapper(queue, false))
		return nullptr;
	void *mapper = FunctionCast(wrapTxQueueMapper, g.org.txQueueMapper)(queue);
	bridgeMapperSeen(queue, false, mapper);
	return mapper;
}

static void *wrapRxQueueMapper(const void *queue) {
	if (bridgeNoMapper(queue, true))
		return nullptr;
	void *mapper = FunctionCast(wrapRxQueueMapper, g.org.rxQueueMapper)(queue);
	bridgeMapperSeen(queue, true, mapper);
	return mapper;
}

// For experiments (0.4.0). debug.tbxtrial=<bits>: TrialBits. debug.tbxsnap=<tag>: take a snapshot, reads as the result of
// the last one. debug.tbxsnapdata: all of them, raw.
static int trialSysctl SYSCTL_HANDLER_ARGS {
	int v = (int)g.trial;
	const int e = sysctl_handle_int(oidp, &v, 0, req);
	if (e || !req->newptr)
		return e;
	const IOReturn r = icmSetTrial((uint32_t)v);
	schedulePublish();
	return r == kIOReturnSuccess ? 0 : r == kIOReturnBusy ? EBUSY : r == kIOReturnBadArgument ? EINVAL : ENXIO;
}
static int snapSysctl SYSCTL_HANDLER_ARGS {
	static int result = 0;
	int v = result;
	const int e = sysctl_handle_int(oidp, &v, 0, req);
	if (e || !req->newptr)
		return e;
	result = icmSnap((uint32_t)v);
	schedulePublish();
	return 0;
}
static int snapDataSysctl SYSCTL_HANDLER_ARGS {
	if (req->newptr)
		return EPERM;
	if (!beginSnapRead())
		return EBUSY;
	uint32_t words = 0;
	int error = 0;
	for (uint32_t i = 0; const uint32_t *w = snapSlot(i, &words); i++) {
		error = SYSCTL_OUT(req, w, words * sizeof(uint32_t));
		if (error)
			break;
	}
	endSnapRead();
	return error;
}
static int rtpcSysctl SYSCTL_HANDLER_ARGS {
	int v = g.rtpc.result;
	const int e = sysctl_handle_int(oidp, &v, 0, req);
	if (e || !req->newptr)
		return e;
	const IOReturn r = rtpcTrial((uint32_t)v);
	schedulePublish();
	return r == kIOReturnSuccess ? 0 : r == kIOReturnBadArgument ? EINVAL : r == kIOReturnBusy ? EBUSY :
	       r == kIOReturnUnsupported ? ENOTSUP : r == kIOReturnNotFound ? ENXIO : EAGAIN;
}
SYSCTL_PROC(_debug, OID_AUTO, tbxrtpc, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, rtpcSysctl, "I",
            "TBICMBridge: let Apple's drivers go idle once (1 USB-C, 2 Thunderbolt, 3 both, 7 both and cut the power, 8 only look); reads 1 running, 2 fine, 3 trouble, 4 refused, 5 chip lost");
static int autoSysctl SYSCTL_HANDLER_ARGS {
	int v = g.rtpc.automatic;
	const int e = sysctl_handle_int(oidp, &v, 0, req);
	if (e || !req->newptr)
		return e;
	if (v != 0 && v != 1)
		return EINVAL;
	rtpcSetAutomatic(v);
	schedulePublish();
	return 0;
}
SYSCTL_PROC(_debug, OID_AUTO, tbxautocut, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, autoSysctl, "I",
            "TBICMBridge: cut the chip's power by itself once the connector is empty after a computer (1 on, 0 off)");
// An X5 -> a Linux computer needs a cut in between, an X5 alone does not: so only if asked for.
static int deviceSysctl SYSCTL_HANDLER_ARGS {
	int v = g.rtpc.devices;
	const int e = sysctl_handle_int(oidp, &v, 0, req);
	if (e || !req->newptr)
		return e;
	const IOReturn r = v == 0 || v == 1 ? rtpcSetDevices(v) : kIOReturnBadArgument;
	schedulePublish();
	return r == kIOReturnSuccess ? 0 : r == kIOReturnBadArgument ? EINVAL : ENOTSUP;
}
SYSCTL_PROC(_debug, OID_AUTO, tbxcutdevice, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, deviceSysctl, "I",
            "TBICMBridge: the automatic cut after a Thunderbolt device as well, before a Linux computer (1 on, 0 off)");
// How long the two long waits of a round are, in ms. Refused while one runs.
static int timeSysctl SYSCTL_HANDLER_ARGS {
	int v = (int)(arg2 ? g.rtpc.offMs : g.rtpc.timerMs);
	const int e = sysctl_handle_int(oidp, &v, 0, req);
	if (e || !req->newptr)
		return e;
	const IOReturn r = v < 0 ? kIOReturnBadArgument : arg2 ? rtpcSetOff((uint32_t)v) : rtpcSetTimer((uint32_t)v);
	schedulePublish();
	return r == kIOReturnSuccess ? 0 : r == kIOReturnBadArgument ? EINVAL : r == kIOReturnBusy ? EBUSY : ENOTSUP;
}
SYSCTL_PROC(_debug, OID_AUTO, tbxcuttimer, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, timeSysctl, "I",
            "TBICMBridge: Apple's idle timer in a round, ms (500-10000)");
SYSCTL_PROC(_debug, OID_AUTO, tbxcutoff, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 1, timeSysctl, "I",
            "TBICMBridge: how long the chip is without power, ms (500-5000)");
SYSCTL_PROC(_debug, OID_AUTO, tbxtrial, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, trialSysctl, "I",
            "TBICMBridge: what is done differently for the next computer");
SYSCTL_PROC(_debug, OID_AUTO, tbxsnap, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, snapSysctl, "I",
            "TBICMBridge: read the host router's registers now");
SYSCTL_PROC(_debug, OID_AUTO, tbxsnapdata, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, snapDataSysctl, "S,tbxsnap",
            "TBICMBridge: the snapshots");

// ---------------------------------------------------------------------------------------------
// Diagnostics (logging only; every wrapper calls the original unchanged)
// ---------------------------------------------------------------------------------------------

static inline unsigned long long unslid(void *ra) {
	return (unsigned long long)((uint64_t)ra - g.kcSlide);
}

static const char *className(void *obj) {
	auto o = static_cast<OSMetaClassBase *>(obj);
	const OSMetaClass *mc = o ? o->getMetaClass() : nullptr;
	return mc ? mc->getClassName() : "?";
}

// IOThunderboltController scan count. Apple publishes "Generation" = -1 while it is non-zero
// (didIncrementScanCount -> incrementGeneration(true)); System Information waits 15 s for it.
// Transitions to/from zero are logged, plus every change while a device is attached would be
// too noisy, so only the edges and the caller of each increment that leaves it non-zero.
static void scanEdge(volatile int32_t &net, int delta, const char *what, void *ra) {
	int32_t now = __atomic_add_fetch(&net, delta, __ATOMIC_RELAXED);
	if ((delta > 0 && now == 1) || (delta < 0 && now == 0))
		logLine("%s %s -> %d (caller 0x%llx)", what, delta > 0 ? "inc" : "dec", now, unslid(ra));
}

static void wrapCtrlIncScan(Controller *c) {
	if (g.diag) scanEdge(g.scanNet, +1, "scan", __builtin_return_address(0));
	FunctionCast(wrapCtrlIncScan, g.org.ctrlIncScan)(c);
}
static void wrapCtrlDecScan(Controller *c) {
	FunctionCast(wrapCtrlDecScan, g.org.ctrlDecScan)(c);
	if (g.diag) scanEdge(g.scanNet, -1, "scan", __builtin_return_address(0));
}
static void wrapCtrlIncClientScan(Controller *c) {
	if (g.diag) scanEdge(g.clientScanNet, +1, "clientScan", __builtin_return_address(0));
	FunctionCast(wrapCtrlIncClientScan, g.org.ctrlIncClientScan)(c);
}
static void wrapCtrlDecClientScan(Controller *c) {
	FunctionCast(wrapCtrlDecClientScan, g.org.ctrlDecClientScan)(c);
	if (g.diag) scanEdge(g.clientScanNet, -1, "clientScan", __builtin_return_address(0));
}

// IOThunderboltTunnelDriver keeps one byte counter per id (0..10): scan counts at +0xae+id, client
// scan counts at +0xb8+id, and identifies itself as (+0x98:+0xa0:+0x99)<+0xa8> in its own log lines
// (IOThunderboltFamily 9.3.3, decrementScanCount / incrementClientScanCount).
static void tunnelLog(void *td, const char *op, uint32_t id, uint32_t why, void *ra) {
	auto p = static_cast<uint8_t *>(td);
	uint64_t route = 0;
	uint32_t type = 0;
	memcpy(&route, p + 0xa0, sizeof(route));
	memcpy(&type, p + 0xa8, sizeof(type));
	bool client = op[0] == 'c';
	uint8_t cnt = id < 11 ? p[(client ? 0xb8 : 0xae) + id] : 0xff;
	logLine("tunnel %s(%x:%llx:%x)<%08x> %s id %u why %u -> %u (caller 0x%llx)", className(td), p[0x98],
	        (unsigned long long)route, p[0x99], type, op, id, why, cnt, unslid(ra));
}

static void wrapTunIncScan(void *td, uint32_t id) {
	FunctionCast(wrapTunIncScan, g.org.tunIncScan)(td, id);
	if (g.diag) tunnelLog(td, "scan+", id, 0, __builtin_return_address(0));
}
static void wrapTunDecScan(void *td, uint32_t id, uint32_t why) {
	FunctionCast(wrapTunDecScan, g.org.tunDecScan)(td, id, why);
	if (g.diag) tunnelLog(td, "scan-", id, why, __builtin_return_address(0));
}
static void wrapTunIncClientScan(void *td, uint32_t id) {
	FunctionCast(wrapTunIncClientScan, g.org.tunIncClientScan)(td, id);
	if (g.diag) tunnelLog(td, "client+", id, 0, __builtin_return_address(0));
}
static void wrapTunDecClientScan(void *td, uint32_t id, uint32_t why) {
	FunctionCast(wrapTunDecClientScan, g.org.tunDecClientScan)(td, id, why);
	if (g.diag) tunnelLog(td, "client-", id, why, __builtin_return_address(0));
}

// Sleep sequence markers. The 0.1.0-pre.5 sleep test lost every control response from the first
// write of Apple's sleep traffic on; these show where Apple's NHI does GO2SX / power / L1.
static IOReturn wrapCtrlSleep(Controller *c) {
	logLine("sleep: IOThunderboltController::sleep enter");
	IOReturn r = FunctionCast(wrapCtrlSleep, g.org.ctrlSleep)(c);
	logLine("sleep: IOThunderboltController::sleep exit 0x%x", r);
	return r;
}
static void wrapHalEarlySleep(void *hal) {
	logLine("sleep: HAL::earlySleep");
	FunctionCast(wrapHalEarlySleep, g.org.halEarlySleep)(hal);
}
static void wrapHalLateSleep(void *hal) {
	logLine("sleep: HAL::lateSleep enter");
	FunctionCast(wrapHalLateSleep, g.org.halLateSleep)(hal);
	logLine("sleep: HAL::lateSleep exit");
}
static void wrapNhiT3EarlySleep(void *nhi) {
	logLine("sleep: NHIType3::earlySleep");
	FunctionCast(wrapNhiT3EarlySleep, g.org.nhiT3EarlySleep)(nhi);
}
static void wrapNhiT3Sleep(void *nhi) {
	rtpcNhiSleeping(nhi);
	logLine("sleep: NHIType3::sleep enter");
	FunctionCast(wrapNhiT3Sleep, g.org.nhiT3Sleep)(nhi);
	logLine("sleep: NHIType3::sleep exit");
}
static void wrapNhiBaseSleep(void *nhi) {
	logLine("sleep: AppleThunderboltNHI::sleep");
	FunctionCast(wrapNhiBaseSleep, g.org.nhiBaseSleep)(nhi);
}

// GO2SX ordering (0.1.0-pre.7). AppleThunderboltNHIType3::lateSleep() signals GO2SX to the PCIE2TBT
// mailbox first and only then runs IntelPCI::lateSleep(), inside which IOThunderboltFamily does
// its own lateSleep traffic and we unload the ICM (SAVE_DEVS + DRV_UNLOADS). Once GO2SX is
// signalled the ICM firmware stops answering: on 0.1.0-pre.6 every control packet after it and both
// mailbox commands timed out, and lateSleep took 11.1 s. Linux does it the other way round
// (icm_suspend() before icl_nhi_suspend_noirq() sends GO2SX). So while the ICM is loaded we hold
// Apple's GO2SX and send it right before Apple waits for OK2GO2SX, after the ICM was unloaded.
static IOReturn wrapNhiSignalGo2Sx(void *nhi) {
	if (g.inNhiLateSleep && !g.go2sxPending) {
		g.go2sxPending = true;
		g.stats.go2sxDeferred++;
		logLine("sleep: signalGo2Sx held until the ICM is unloaded");
		return kIOReturnSuccess;
	}
	logLine("sleep: signalGo2Sx (PCIE2TBT <- GO2SX)");
	return FunctionCast(wrapNhiSignalGo2Sx, g.org.nhiSignalGo2Sx)(nhi);
}

static void sendHeldGo2Sx(void *nhi, const char *where) {
	g.go2sxPending = false;
	if (icmSleepPending())
		icmBeforeSleep();            // normally already done from IOThunderboltController::lateSleep
	logLine("sleep: GO2SX sent (held) at %s", where);
	FunctionCast(wrapNhiSignalGo2Sx, g.org.nhiSignalGo2Sx)(nhi);
}

static void wrapNhiT3LateSleep(void *nhi) {
	bool hold = g.hooksReady && g.deferGo2Sx && g.mode && g.translate && icmSleepPending();
	logLine("sleep: NHIType3::lateSleep enter%s", hold ? " (GO2SX held)" : "");
	g.go2sxPending = false;
	g.inNhiLateSleep = hold;
	FunctionCast(wrapNhiT3LateSleep, g.org.nhiT3LateSleep)(nhi);
	// Apple only waits for OK2GO2SX when its SXFP conditions hold; send it anyway, as Apple would have.
	if (g.go2sxPending)
		sendHeldGo2Sx(nhi, "lateSleep exit");
	g.inNhiLateSleep = false;
	logLine("sleep: NHIType3::lateSleep exit");
}

static IOReturn wrapNhiWaitOk2Go2Sx(void *nhi) {
	if (g.go2sxPending)
		sendHeldGo2Sx(nhi, "waitForOk2Go2Sx");
	uint64_t t0 = mach_absolute_time();
	IOReturn r = FunctionCast(wrapNhiWaitOk2Go2Sx, g.org.nhiWaitOk2Go2Sx)(nhi);
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	logLine("sleep: waitForOk2Go2Sx -> 0x%x after %llu us", r, (unsigned long long)(ns / 1000));
	return r;
}
static IOReturn wrapNhiEnablePower(void *nhi, bool on) {
	rtpcNhiPower(on);
	logLine("sleep: NHIType3::enablePower(%d)", on);
	return FunctionCast(wrapNhiEnablePower, g.org.nhiEnablePower)(nhi, on);
}
static void wrapNhiSetL1Enable(void *nhi, bool on) {
	logLine("sleep: NHIType3::setL1Enable(%d)", on);
	FunctionCast(wrapNhiSetL1Enable, g.org.nhiSetL1Enable)(nhi, on);
}

static IOReturn wrapXhcRtpc(void *xhc, uint32_t on) {
	rtpcXhcPower(on);
	return FunctionCast(wrapXhcRtpc, g.org.xhcRtpc)(xhc, on);   // finds no RTPC in this machine's ACPI: nothing happens
}

static size_t routeEach(KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size,
                        KernelPatcher::RouteRequest *reqs, size_t n) {
	size_t ok = 0;
	for (size_t i = 0; i < n; i++) {
		if (!patcher.routeMultiple(index, &reqs[i], 1, address, size)) {
			logLine("hook %s not routed (err %d)", reqs[i].symbol, static_cast<int>(patcher.getError()));
			patcher.clearError();
		} else {
			ok++;
		}
	}
	return ok;
}

// ---------------------------------------------------------------------------------------------
// Symbol resolution
// ---------------------------------------------------------------------------------------------

template <typename T>
static bool solve(KernelPatcher &patcher, size_t index, const char *name, T &out) {
	mach_vm_address_t a = patcher.solveSymbol(index, name);
	if (!a) {
		TBXLOG("missing symbol %s (err %d)", name, static_cast<int>(patcher.getError()));
		patcher.clearError();
		return false;
	}
	out = reinterpret_cast<T>(a);
	return true;
}

static bool solveApple(KernelPatcher &patcher, size_t index) {
	AppleFns &f = g.fn;
	bool ok = true;
	ok &= solve(patcher, index, "__ZN28IOThunderboltTransmitCommand19getMemoryDescriptorEv", f.txGetMD);
	ok &= solve(patcher, index, "__ZN28IOThunderboltTransmitCommand9getLengthEv", f.txGetLength);
	ok &= solve(patcher, index, "__ZN28IOThunderboltTransmitCommand9setLengthEy", f.txSetLength);
	ok &= solve(patcher, index, "__ZN28IOThunderboltTransmitCommand6getEOFEv", f.txGetEOF);
	ok &= solve(patcher, index, "__ZN28IOThunderboltTransmitCommand6setEOFEh", f.txSetEOF);
	ok &= solve(patcher, index, "__ZN28IOThunderboltTransmitCommand6setSOFEh", f.txSetSOF);
	ok &= solve(patcher, index, "__ZN27IOThunderboltReceiveCommand19getMemoryDescriptorEv", f.rxGetMD);
	ok &= solve(patcher, index, "__ZN27IOThunderboltReceiveCommand17getReceivedLengthEv", f.rxGetRecvLength);
	ok &= solve(patcher, index, "__ZN27IOThunderboltReceiveCommand6getEOFEv", f.rxGetEOF);
	ok &= solve(patcher, index, "__ZN24IOThunderboltControlPath15completeCommandEP26IOThunderboltConfigCommandi", f.cpCompleteCommand);
	ok &= solve(patcher, index, "__ZN26IOThunderboltConfigCommand14getRouteStringEv", f.cmdGetRoute);
	ok &= solve(patcher, index, "__ZN26IOThunderboltConfigCommand14setRouteStringEy", f.cmdSetRoute);
	ok &= solve(patcher, index, "__ZN26IOThunderboltConfigCommand17submitSynchronousEv", f.cmdSubmitSync);
	ok &= solve(patcher, index, "__ZN30IOThunderboltConfigReadCommand14withControllerEP23IOThunderboltController", f.readWithController);
	ok &= solve(patcher, index, "__ZN30IOThunderboltConfigReadCommand14setConfigSpaceEj", f.readSetSpace);
	ok &= solve(patcher, index, "__ZN30IOThunderboltConfigReadCommand9setLengthEj", f.readSetLength);
	ok &= solve(patcher, index, "__ZN30IOThunderboltConfigReadCommand9setOffsetEj", f.readSetOffset);
	ok &= solve(patcher, index, "__ZN30IOThunderboltConfigReadCommand7setPortEj", f.readSetPort);
	ok &= solve(patcher, index, "__ZN30IOThunderboltConfigReadCommand25setResponseDataDescriptorEP18IOMemoryDescriptor", f.readSetRespMD);
	ok &= solve(patcher, index, "__ZN23IOThunderboltController20getConnectionManagerEv", f.ctrlGetConnMgr);
	ok &= solve(patcher, index, "__ZN23IOThunderboltController14getControlPathEv", f.ctrlGetControlPath);
	ok &= solve(patcher, index, "__ZN30IOThunderboltConnectionManager11startRescanEv", f.cmStartRescan);
	ok &= solve(patcher, index, "_IOThunderboltCRC32", f.crc32);
	ok &= solve(patcher, index, "__ZN23IOThunderboltController10gMetaClassE", f.mcController);
	// optional: without both, commands keep the timeout this macOS gives them
	f.cmdGetTimeout = reinterpret_cast<decltype(f.cmdGetTimeout)>(patcher.solveSymbol(index, "__ZN26IOThunderboltConfigCommand10getTimeoutEv"));
	f.cmdSetTimeout = reinterpret_cast<decltype(f.cmdSetTimeout)>(patcher.solveSymbol(index, "__ZN26IOThunderboltConfigCommand10setTimeoutEy"));
	patcher.clearError();
	if (!f.cmdGetTimeout || !f.cmdSetTimeout) {
		f.cmdGetTimeout = nullptr;
		f.cmdSetTimeout = nullptr;
		TBXLOG("command timeout API missing in this IOThunderboltFamily: timeouts left as they are");
	}
	// optional: root switch retries need all four, otherwise they stay off
	f.portSetBusy = reinterpret_cast<decltype(f.portSetBusy)>(patcher.solveSymbol(index, "__ZN17IOThunderboltPort12setBusyStateEb"));
	f.cmGetNHIPort = reinterpret_cast<decltype(f.cmGetNHIPort)>(patcher.solveSymbol(index, "__ZN30IOThunderboltConnectionManager10getNHIPortEv"));
	f.cmGetRootSwitch = reinterpret_cast<decltype(f.cmGetRootSwitch)>(patcher.solveSymbol(index, "__ZN30IOThunderboltConnectionManager13getRootSwitchEv"));
	f.mcPort = reinterpret_cast<const OSMetaClass *>(patcher.solveSymbol(index, "__ZN17IOThunderboltPort10gMetaClassE"));
	patcher.clearError();
	if (!f.portSetBusy || !f.cmGetNHIPort || !f.cmGetRootSwitch || !f.mcPort) {
		f.portSetBusy = nullptr;
		TBXLOG("root switch retry API incomplete in this IOThunderboltFamily: retries disabled");
	}
	return ok;
}

// Everything or nothing: half a bridge would leave Apple with paths that carry no data.
static bool solveBridge(KernelPatcher &patcher, size_t index) {
	AppleFns &f = g.fn;
	bool ok = true;
	ok &= solve(patcher, index, "__ZN27IOThunderboltReceiveCommand6setEOFEh", f.rxSetEOF);
	ok &= solve(patcher, index, "__ZN27IOThunderboltReceiveCommand17setReceivedLengthEy", f.rxSetRecvLength);
	ok &= solve(patcher, index, "__ZN23IOThunderboltController12getLocalNodeEv", f.ctrlGetLocalNode);
	ok &= solve(patcher, index, "__ZN22IOThunderboltLocalNode13getDomainUUIDEPh", f.nodeGetDomainUUID);
	ok &= solve(patcher, index, "__ZN23IOThunderboltController10getNHIPortEv", f.ctrlGetNHIPort);
	ok &= solve(patcher, index, "__ZN17IOThunderboltPath13getSourcePortEv", f.pathGetSrcPort);
	ok &= solve(patcher, index, "__ZN17IOThunderboltPath18getDestinationPortEv", f.pathGetDstPort);
	ok &= solve(patcher, index, "__ZN17IOThunderboltPath23getAllocatedSourceHopIDEv", f.pathGetSrcHop);
	ok &= solve(patcher, index, "__ZN17IOThunderboltPath28getAllocatedDestinationHopIDEv", f.pathGetDstHop);
	ok &= solve(patcher, index, "__ZN17IOThunderboltPort14getRouteStringEv", f.portGetRoute);
	ok &= solve(patcher, index, "__ZN17IOThunderboltPort13getPortNumberEv", f.portGetNumber);
	ok &= solve(patcher, index, "__ZN17IOThunderboltPort13getMaxInHopIDEv", f.portGetMaxInHop);
	ok &= solve(patcher, index, "__ZN17IOThunderboltPort13setMaxInHopIDEt", f.portSetMaxInHop);
	return ok;
}

// ---------------------------------------------------------------------------------------------
// Kext load callback
// ---------------------------------------------------------------------------------------------

static void onNHILoaded(KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size) {
	static bool once = false;
	if (once)
		return;
	once = true;
	// GO2SX ordering: all three or none (holding GO2SX without the wait hook would let Apple poll
	// for an OK2GO2SX that cannot come yet).
	KernelPatcher::RouteRequest go2sx[] {
		{"__ZN24AppleThunderboltNHIType39lateSleepEv", wrapNhiT3LateSleep, g.org.nhiT3LateSleep},
		{"__ZN24AppleThunderboltNHIType311signalGo2SxEv", wrapNhiSignalGo2Sx, g.org.nhiSignalGo2Sx},
		{"__ZN24AppleThunderboltNHIType315waitForOk2Go2SxEv", wrapNhiWaitOk2Go2Sx, g.org.nhiWaitOk2Go2Sx},
	};
	if (g.deferGo2Sx) {
		if (!patcher.routeMultiple(index, go2sx, arrsize(go2sx), address, size)) {
			TBXLOG("GO2SX hooks not routed (err %d), Apple's sleep order unchanged", static_cast<int>(patcher.getError()));
			patcher.clearError();
			g.deferGo2Sx = false;
		}
	}
	if (g.diag) {
		KernelPatcher::RouteRequest reqs[] {
			{"__ZN24AppleThunderboltNHIType310earlySleepEv", wrapNhiT3EarlySleep, g.org.nhiT3EarlySleep},
			{"__ZN24AppleThunderboltNHIType35sleepEv", wrapNhiT3Sleep, g.org.nhiT3Sleep},
			{"__ZN24AppleThunderboltNHIType311enablePowerEb", wrapNhiEnablePower, g.org.nhiEnablePower},
			{"__ZN24AppleThunderboltNHIType311setL1EnableEb", wrapNhiSetL1Enable, g.org.nhiSetL1Enable},
			{"__ZN19AppleThunderboltNHI5sleepEv", wrapNhiBaseSleep, g.org.nhiBaseSleep},
			{"__ZN26AppleThunderboltGenericHAL10earlySleepEv", wrapHalEarlySleep, g.org.halEarlySleep},
			{"__ZN26AppleThunderboltGenericHAL9lateSleepEv", wrapHalLateSleep, g.org.halLateSleep},
		};
		routeEach(patcher, index, address, size, reqs, arrsize(reqs));
	} else if (g.rtpc.on) {
		KernelPatcher::RouteRequest reqs[] {
			{"__ZN24AppleThunderboltNHIType35sleepEv", wrapNhiT3Sleep, g.org.nhiT3Sleep},
			{"__ZN24AppleThunderboltNHIType311enablePowerEb", wrapNhiEnablePower, g.org.nhiEnablePower},
		};
		routeEach(patcher, index, address, size, reqs, arrsize(reqs));
	}
	if (g.rtpc.on) {
		g.rtpc.nhiHook = g.org.nhiT3Sleep && g.org.nhiEnablePower;
		if (!solve(patcher, index, "__ZN27AppleThunderboltNHIIntelPCI22startPowerSavingsTimerEv", g.fn.nhiStartPowerSavingsTimer) ||
		    !solve(patcher, index, "__ZN27AppleThunderboltNHIIntelPCI16exitPowerSavingsEb", g.fn.nhiExitPowerSavings) ||
		    !rtpcTimerKnown(reinterpret_cast<const uint8_t *>(g.fn.nhiStartPowerSavingsTimer)) ||
		    !rtpcWayBackKnown(reinterpret_cast<const uint8_t *>(g.fn.nhiExitPowerSavings))) {
			g.fn.nhiStartPowerSavingsTimer = nullptr;
			g.fn.nhiExitPowerSavings = nullptr;
		}
		g.rtpc.lengthKnown = rtpcLengthKnown(reinterpret_cast<const uint8_t *>(g.fn.nhiStartPowerSavingsTimer));
		if (!g.rtpc.lengthKnown)
			g.rtpc.timerMs = 10000;            // Apple's own then
		TBXLOG("rtpc: Thunderbolt side %s", g.rtpc.nhiHook && g.fn.nhiStartPowerSavingsTimer ? "ready" : "NOT available (unknown driver)");
	}
	TBXLOG("AppleThunderboltNHI loaded (index %lu): GO2SX %s, sleep diagnostics %s", index,
	       g.deferGo2Sx ? "held until the ICM is unloaded" : "unchanged", g.diag ? "on" : "off");
}

static void onUsbLoaded(void *, KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size) {
	if (index == kextsUsb[0].loadIndex) {
		solve(patcher, index, "__ZN16AppleUSBHostPort10forcePowerENS_11tPowerStateEj", g.fn.usbPortForcePower);
	} else if (index == kextsUsb[1].loadIndex) {
		KernelPatcher::RouteRequest rtpc {"__ZN14AppleUSBXHCIAR18callAcpiRtpcMethodEj", wrapXhcRtpc, g.org.xhcRtpc};
		g.rtpc.xhcHook = routeEach(patcher, index, address, size, &rtpc, 1) == 1;
		TBXLOG("rtpc: USB-C side %s", g.rtpc.xhcHook && g.fn.usbPortForcePower ? "ready" : "NOT available (unknown driver)");
	}
}

static void onAcpiLoaded(void *, KernelPatcher &patcher, size_t index, mach_vm_address_t, size_t) {
	if (index != kextAcpi[0].loadIndex)
		return;
	const bool ok = solve(patcher, index, "_AcpiEvaluateObject", g.fn.acpiEvaluate) && solve(patcher, index, "_AcpiGetHandle", g.fn.acpiGetHandle);
	TBXLOG("rtpc: firmware methods %s", ok ? "ready" : "NOT available (unknown ACPI driver)");
}

static void onIOTBFLoaded(void *, KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size) {
	if (index == kextNHI.loadIndex) {
		onNHILoaded(patcher, index, address, size);
		return;
	}
	if (index != kextIOTBF.loadIndex)
		return;
	static bool once = false;              // KextInfo is not Reloadable; guard anyway
	if (once)
		return;
	once = true;

	TBXLOG("IOThunderboltFamily loaded (index %lu), mode %u write policy %u shadow %u",
	       index, g.mode, g.writePolicy, g.shadowMode);

	if (!initTranslation() || !initIcm()) {
		TBXLOG("allocation failed, staying inactive");
		return;
	}
	if (!solveApple(patcher, index)) {
		TBXLOG("IOThunderboltFamily API mismatch, staying inactive");
		return;
	}

	// lateSleep() (macOS 15 and older) or lateSleep(bool) (macOS 26). Neither: the core hooks fail below
	// and the plugin stays inactive, because the ICM could not be unloaded before sleep.
	const bool plainLateSleep = patcher.solveSymbol(index, "__ZN23IOThunderboltController9lateSleepEv") != 0;
	patcher.clearError();
	KernelPatcher::RouteRequest lateSleepPlain {"__ZN23IOThunderboltController9lateSleepEv", wrapLateSleep, g.org.lateSleep};
	KernelPatcher::RouteRequest lateSleepFlag {"__ZN23IOThunderboltController9lateSleepEb", wrapLateSleepFlag, g.org.lateSleep};

	KernelPatcher::RouteRequest core[] {
		{"__ZN24IOThunderboltControlPath25checkPacketUnderSizeLimitEP26IOThunderboltConfigCommandP28IOThunderboltTransmitCommand",
			wrapCheckPacket, g.org.checkPacket},
		{"__ZN24IOThunderboltControlPath17rxCommandCallbackEPviP27IOThunderboltReceiveCommand",
			wrapRxCallback, g.org.rxCallback},
		{"__ZN30IOThunderboltConnectionManager4scanEPv", wrapScan, g.org.scan},
		{"__ZN30IOThunderboltConnectionManager6rescanEPv", wrapRescan, g.org.rescan},
		{"__ZN30IOThunderboltConnectionManager8wakeScanEPv", wrapWakeScan, g.org.wakeScan},
		{"__ZN30IOThunderboltConnectionManager13earlyWakeScanEPv", wrapEarlyWakeScan, g.org.earlyWakeScan},
		{"__ZN23IOThunderboltController12poweredStartEv", wrapPoweredStart, g.org.poweredStart},
		plainLateSleep ? lateSleepPlain : lateSleepFlag,
	};
	if (!patcher.routeMultiple(index, core, arrsize(core), address, size)) {
		TBXLOG("failed to route core hooks (err %d), staying inactive", static_cast<int>(patcher.getError()));
		patcher.clearError();
		return;
	}

	KernelPatcher::RouteRequest optional[] {
		{"__ZN23IOThunderboltController18systemWillShutdownEj", wrapWillShutdown, g.org.willShutdown},
		{"__ZN19IOThunderboltEEPROM14setRouteStringEy", wrapEepromSetRoute, g.org.eepromSetRoute},
		{"__ZN19IOThunderboltEEPROM19setCapabilityOffsetEj", wrapEepromSetCap, g.org.eepromSetCap},
		{"__ZN30IOThunderboltConnectionManager16createRootSwitchEv", wrapCreateRootSwitch, g.org.createRootSwitch},
		{"__ZN23IOThunderboltController5startEP9IOService", wrapCtrlStart, g.org.ctrlStart},
		{"__ZN26IOThunderboltConfigCommand18initWithControllerEP23IOThunderboltController", wrapCmdInit, g.org.cmdInit},
	};
	for (auto &req : optional) {
		if (!patcher.routeMultiple(index, &req, 1, address, size)) {
			TBXLOG("optional hook %s not routed (err %d)", req.symbol, static_cast<int>(patcher.getError()));
			patcher.clearError();
		}
	}
	if (g.bridge) {
		KernelPatcher::RouteRequest path[] {
			{"__ZN17IOThunderboltPath19activateSynchronousEv", wrapPathActivateSync, g.org.pathActivateSync},
			{"__ZN17IOThunderboltPath21deactivateSynchronousEv", wrapPathDeactivateSync, g.org.pathDeactivateSync},
		};
		bool ok = g.mode != 0 && initBridge() && solveBridge(patcher, index);
		if (ok && !patcher.routeMultiple(index, path, arrsize(path), address, size)) {
			TBXLOG("path hooks not routed (err %d)", static_cast<int>(patcher.getError()));
			patcher.clearError();
			ok = false;
		}
		g.bridge = ok;                 // wrappers that did get routed pass through without it
		KernelPatcher::RouteRequest e2e {"__ZN26IOThunderboltTransmitQueue20enableE2EFlowControlEb", wrapTxQueueE2E, g.org.txQueueE2E};
		if (ok && !g.bridgeTxE2E && !patcher.routeMultiple(index, &e2e, 1, address, size)) {
			TBXLOG("flow control hook not routed (err %d): sending will be slow", static_cast<int>(patcher.getError()));
			patcher.clearError();
		}
		if (ok) {
			// None of these is needed for the network to work.
			g.fn.txGetDMACommand = reinterpret_cast<decltype(g.fn.txGetDMACommand)>(patcher.solveSymbol(index, "__ZN28IOThunderboltTransmitCommand13getDMACommandEv"));
			patcher.clearError();
			KernelPatcher::RouteRequest bind {"__ZN28IOThunderboltTransmitCommand12bindToMapperE11OSSharedPtrI8IOMapperE", wrapTxBindToMapper, g.org.txBindToMapper};
			if (g.fn.txGetDMACommand)
				routeEach(patcher, index, address, size, &bind, 1);
			auto code = reinterpret_cast<const uint8_t *>(patcher.solveSymbol(index, "__ZN25IOThunderboltCommandQueue14dequeueCommandEv"));
			patcher.clearError();
			KernelPatcher::RouteRequest queue {"__ZN25IOThunderboltCommandQueue14dequeueCommandEv", wrapQueueDequeue, g.org.queueDequeue};
			if (bridgeQueueLayoutKnown(code))
				routeEach(patcher, index, address, size, &queue, 1);
			else
				logLine("hook %s left out: unknown code", queue.symbol);
			g.fn.rxGetDMACommand = reinterpret_cast<decltype(g.fn.rxGetDMACommand)>(patcher.solveSymbol(index, "__ZN27IOThunderboltReceiveCommand13getDMACommandEv"));
			patcher.clearError();
			KernelPatcher::RouteRequest more[] {
				{"__ZNK26IOThunderboltTransmitQueue10copyMapperEv", wrapTxQueueMapper, g.org.txQueueMapper},
				{"__ZNK25IOThunderboltReceiveQueue10copyMapperEv", wrapRxQueueMapper, g.org.rxQueueMapper},
				{"__ZN27IOThunderboltReceiveCommand12bindToMapperE11OSSharedPtrI8IOMapperE", wrapRxBindToMapper, g.org.rxBindToMapper},
			};
			routeEach(patcher, index, address, size, more, g.fn.rxGetDMACommand ? arrsize(more) : arrsize(more) - 1);
			sysctl_register_oid(&sysctl__debug_tbxtrial);
			sysctl_register_oid(&sysctl__debug_tbxsnap);
			sysctl_register_oid(&sysctl__debug_tbxsnapdata);
		}
		TBXLOG("Thunderbolt networking (-tbxbridge): %s", ok ? "on" : "not available, off");
	}
	if (g.diag) {
		g.kcSlide = (uint64_t)g.fn.cpCompleteCommand -
		            (getKernelVersion() >= KernelVersion::Tahoe ? kUnslidCompleteCommand25G450 : kUnslidCompleteCommand24H241);
		logLine("diag: KC slide 0x%llx (caller addresses below are unslid)", (unsigned long long)g.kcSlide);
		KernelPatcher::RouteRequest diag[] {
			{"__ZN23IOThunderboltController18incrementScanCountEv", wrapCtrlIncScan, g.org.ctrlIncScan},
			{"__ZN23IOThunderboltController18decrementScanCountEv", wrapCtrlDecScan, g.org.ctrlDecScan},
			{"__ZN23IOThunderboltController24incrementClientScanCountEv", wrapCtrlIncClientScan, g.org.ctrlIncClientScan},
			{"__ZN23IOThunderboltController24decrementClientScanCountEv", wrapCtrlDecClientScan, g.org.ctrlDecClientScan},
			{"__ZN25IOThunderboltTunnelDriver18incrementScanCountEj", wrapTunIncScan, g.org.tunIncScan},
			{"__ZN25IOThunderboltTunnelDriver18decrementScanCountEjj", wrapTunDecScan, g.org.tunDecScan},
			{"__ZN25IOThunderboltTunnelDriver24incrementClientScanCountEj", wrapTunIncClientScan, g.org.tunIncClientScan},
			{"__ZN25IOThunderboltTunnelDriver24decrementClientScanCountEjj", wrapTunDecClientScan, g.org.tunDecClientScan},
			{"__ZN23IOThunderboltController5sleepEv", wrapCtrlSleep, g.org.ctrlSleep},
		};
		routeEach(patcher, index, address, size, diag, arrsize(diag));
	}

	if (!g.org.eepromSetRoute || !g.org.eepromSetCap) {
		if (g.writePolicy == WritePassEeprom) {
			TBXLOG("EEPROM hooks missing: device DROM reads will be shadowed too");
			g.writePolicy = WriteShadowAll;
		}
	}

	if (g.rtpc.on) {
		if (!rtpcListen()) {
			g.rtpc.stopped = "the system does not tell us when it goes to sleep";
			TBXLOG("rtpc: no automatic cuts: %s", g.rtpc.stopped);
		}
		sysctl_register_oid(&sysctl__debug_tbxrtpc);
		sysctl_register_oid(&sysctl__debug_tbxautocut);
		sysctl_register_oid(&sysctl__debug_tbxcutdevice);
		sysctl_register_oid(&sysctl__debug_tbxcuttimer);
		sysctl_register_oid(&sysctl__debug_tbxcutoff);
		TBXLOG("rtpc: power cut by itself after a computer: %s", g.rtpc.automatic ? "on" : "off");
	}
	g.hooksReady = true;
	TBXLOG("hooks installed (Darwin %d, lateSleep%s)", static_cast<int>(getKernelVersion()), plainLateSleep ? "()" : "(bool)");
	if (g.mode != 0)
		scheduleKick(10000);
}

// ---------------------------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------------------------

void tbx::readConfiguration() {
	uint32_t v = 0;
	if (PE_parse_boot_argn("tbxmode", &v, sizeof(v)))
		g.mode = v;
	if (PE_parse_boot_argn("tbxwr", &v, sizeof(v)) && v <= WritePassAll)
		g.writePolicy = v;
	if (PE_parse_boot_argn("tbxshadow", &v, sizeof(v)) && v <= ShadowPure)
		g.shadowMode = v;
	if (PE_parse_boot_argn("tbxunpin", &v, sizeof(v)))
		g.unpinReads = v;
	g.verbose = checkKernelArgument("-tbxdbg");
	g.rescanOnEvent = !checkKernelArgument("-tbxnorescan");
	g.autoApprove = !checkKernelArgument("-tbxnoapprove");
	g.allowAllDevs = !checkKernelArgument("-tbxnoallowall");
	g.diag = checkKernelArgument("-tbxdiag") && !checkKernelArgument("-tbxnodiag");
	g.deferGo2Sx = !checkKernelArgument("-tbxnodefer");
	g.fixDomainUuid = !checkKernelArgument("-tbxnouuid");
	g.bridge = checkKernelArgument("-tbxbridge");
	g.rtpc.on = checkKernelArgument("-tbxrtpc");
	g.rtpc.automatic = g.rtpc.on && !checkKernelArgument("-tbxnoautocut");
	g.bridgeRetrain = !checkKernelArgument("-tbxnoretrain");
	g.bridgeTxE2E = checkKernelArgument("-tbxtxe2e");
	if (PE_parse_boot_argn("tbxfast", &v, sizeof(v)))
		g.bridgeFast = v & FastAll;
	uint64_t m = 0;
	if (PE_parse_boot_argn("tbxhide", &m, sizeof(m)))
		g.hideOverride = m;
}

static void pluginStart() {
	initLog();
	readConfiguration();
	TBXLOG("TBICMBridge starting");
	lilu.onKextLoadForce(kexts, arrsize(kexts), onIOTBFLoaded, nullptr);
	if (g.rtpc.on) {
		lilu.onKextLoadForce(kextsUsb, arrsize(kextsUsb), onUsbLoaded, nullptr);
		lilu.onKextLoadForce(kextAcpi, arrsize(kextAcpi), onAcpiLoaded, nullptr);
	}
}

static const char *bootargOff[] {
	"-tbxoff",
};

static const char *bootargDebug[] {
	"-tbxdbg",
};

static const char *bootargBeta[] {
	"-tbxbeta",
};

PluginConfiguration ADDPR(config) {
	xStringify(PRODUCT_NAME),
	parseModuleVersion(xStringify(MODULE_VERSION)),
	LiluAPI::AllowNormal,    // 0.1.0: not in safe mode, so Shift-boot is a way out without editing boot-args
	bootargOff,
	arrsize(bootargOff),
	bootargDebug,
	arrsize(bootargDebug),
	bootargBeta,
	arrsize(bootargBeta),
	KernelVersion::Sonoma,
	KernelVersion::Tahoe,
	pluginStart
};
