//
//  tbx_icm.cpp
//  TBICMBridge
//
//  Talking to the Intel ICM the way Linux does in ICM mode (drivers/thunderbolt/icm.c, AR path):
//    * firmware status / mode / mailbox through NHI BAR0 (MMIO),
//    * ICM_DRIVER_READY before anything reads router config space,
//    * ICM events -> IOThunderboltConnectionManager::startRescan(),
//    * system sleep: SAVE_DEVS + DRV_UNLOADS, wake: DRIVER_READY again.
//
//  ICM commands do not get their own ring access: they ride on an Apple
//  IOThunderboltConfigReadCommand ("carrier") submitted with submitSynchronous(). The TX hook
//  rewrites the carrier's frame into an ICM_CMD frame and the RX hook completes the carrier when
//  the ICM_RESP arrives. Apple's control path therefore serialises our traffic with its own.
//
//  Deliberately NOT done (unlike Linux icm_firmware_init): resetting the physical ports.
//  Whatever ICM has set up at boot stays up.
//

#include "tbx.hpp"
#include <IOKit/pci/IOPCIDevice.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSArray.h>
#include <libkern/libkern.h>
#include <stdarg.h>
#include <kern/clock.h>

namespace tbx {

static IOLock *gCarrierLock = nullptr;
static IOLock *gMailboxLock = nullptr;         // leaf lock: nothing is taken and no gate is needed under it

// ---------------------------------------------------------------------------------------------
// NHI MMIO
// ---------------------------------------------------------------------------------------------

static inline uint32_t mmioRead(uint32_t off) {
	return *reinterpret_cast<volatile uint32_t *>(g.nhi + off);
}

static inline void mmioWrite(uint32_t off, uint32_t v) {
	*reinterpret_cast<volatile uint32_t *>(g.nhi + off) = v;
}

static IOService *controllerService() {
	return reinterpret_cast<IOService *>(g.ctrl);
}

// Which downstream bridges exist behind the Alpine Ridge upstream bridge. Service plane above the
// NHI: NHI -> IOPCI2PCIBridge -> downstream bridge 0 -> IOPCI2PCIBridge of the upstream bridge, whose
// children are the downstream bridges (0 NHI, 1 and 4 PCIe hot-plug, 2 xHCI).
static void detectHiddenAdapters(IOPCIDevice *nhiPci) {
	g.hidePortMask = 0;
	IORegistryEntry *e = nhiPci;
	for (int i = 0; i < 3 && e; i++)
		e = e->getParentEntry(gIOServicePlane);
	uint32_t present = 0;
	if (e) {
		if (OSIterator *it = e->getChildIterator(gIOServicePlane)) {
			while (OSObject *o = it->getNextObject())
				if (IOPCIDevice *d = OSDynamicCast(IOPCIDevice, o))
					present |= 1U << (d->getDeviceNumber() & 31);
			it->release();
		}
	}
	g.pciDevsBehindUp = present;
	if (g.hideOverride != ~0ULL) {
		g.hidePortMask = g.hideOverride;
		TBXLOG("PCI devices behind the upstream bridge 0x%x; host adapters reported inactive 0x%llx (tbxhide)",
		       present, (unsigned long long)g.hidePortMask);
		return;
	}
	// The NHI's own downstream bridge is device 0: without it we are not where we think we are.
	if (!(present & 1)) {
		TBXLOG("PCI topology above the NHI not recognised (devices 0x%x), hiding no adapter", present);
		return;
	}
	// Intel host routers: PCIe down adapter 6 sits behind downstream bridge 1, adapter 7 behind
	// bridge 4 (the "PCI Device" Apple publishes on those ports).
	static const struct { uint8_t port, dev; } kPcieDown[] {{6, 1}, {7, 4}};
	for (auto &m : kPcieDown)
		if (!(present & (1U << m.dev)))
			g.hidePortMask |= 1ULL << m.port;
	TBXLOG("PCI devices behind the upstream bridge 0x%x; host adapters reported inactive 0x%llx",
	       present, (unsigned long long)g.hidePortMask);
}

static bool mapNhi() {
	if (g.nhi)
		return true;
	IOService *s = controllerService();
	IOPCIDevice *pci = nullptr;
	for (int depth = 0; s && depth < 8; depth++) {
		pci = OSDynamicCast(IOPCIDevice, s);
		if (pci)
			break;
		s = s->getProvider();
	}
	if (!pci) {
		TBXLOG("cannot find the NHI IOPCIDevice above IOThunderboltController");
		return false;
	}

	uint16_t vendor = pci->configRead16(kIOPCIConfigVendorID);
	uint16_t device = pci->configRead16(kIOPCIConfigDeviceID);
	if (vendor == 0xffff || device == 0xffff) {
		// Not answering right now (powered off, link down): says nothing about what it is. The next
		// scan or kick looks again.
		TBXLOG("NHI config space reads all-ones, identified later");
		return false;
	}
	g.nhiDevice = device;
	if (!isAlpineRidgeNHI(vendor, device)) {
		TBXLOG("NHI %04x:%04x is not an Alpine Ridge NHI, staying in pass-through", vendor, device);
		g.icmState = IcmState::NotSupported;
		return false;
	}
	detectHiddenAdapters(pci);

	IOMemoryMap *map = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0, kIOMapInhibitCache);
	if (!map || map->getLength() < kNhiBar0MinSize) {
		TBXLOG("cannot map NHI BAR0 (%s)", map ? "too small" : "map failed");
		OSSafeReleaseNULL(map);
		return false;
	}
	g.nhiMap = map;
	g.nhi = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
	TBXLOG("NHI %04x:%04x BAR0 mapped, FW_STS 0x%08x OUTMAIL 0x%08x", vendor, device,
	       mmioRead(REG_FW_STS), mmioRead(REG_OUTMAIL_CMD));
	return true;
}

uint32_t nhiCaps() { return g.nhi ? mmioRead(REG_CAPS) : 0xffffffffU; }

// Linux nhi_mailbox_cmd(): 500 ms budget.
static IOReturn mailboxLocked(uint32_t cmd, uint32_t data) {
	mmioWrite(REG_INMAIL_DATA, data);
	uint32_t v = mmioRead(REG_INMAIL_CMD);
	if (v == 0xffffffffU)
		return kIOReturnNoDevice;
	v &= ~(REG_INMAIL_CMD_MASK | REG_INMAIL_ERROR);
	v |= REG_INMAIL_OP_REQUEST | cmd;
	mmioWrite(REG_INMAIL_CMD, v);
	for (int i = 0; i < 500; i++) {
		v = mmioRead(REG_INMAIL_CMD);
		if (v == 0xffffffffU)
			return kIOReturnNoDevice;
		if (!(v & REG_INMAIL_OP_REQUEST))
			break;
		IOSleep(1);
	}
	if (v & REG_INMAIL_OP_REQUEST)
		return kIOReturnTimeout;
	if (v & REG_INMAIL_ERROR)
		return kIOReturnIOError;
	return kIOReturnSuccess;
}

// Handshake and sleep use the mailbox under icmLock, taking down a network path does not (0.3.0).
static IOReturn mailbox(uint32_t cmd, uint32_t data) {
	if (!g.nhi || !gMailboxLock)
		return kIOReturnNotReady;
	IOLockLock(gMailboxLock);
	IOReturn r = mailboxLocked(cmd, data);
	IOLockUnlock(gMailboxLock);
	return r;
}

// ---------------------------------------------------------------------------------------------
// Carrier: ICM request/response through Apple's control path
// ---------------------------------------------------------------------------------------------

// macOS 15 gives every control command 100 ms per try (getTimeoutScaleFactor() x 100000 us), macOS 26 a
// fixed 50 ms. With 3 retries that cuts a command from 400 to 200 ms, and everything here was measured
// with the longer one. So while the ICM owns the fabric, commands keep the 100 ms. Commands that Apple
// gives an explicit timeout (55 ms / 500 ms child scans) get it after this and are not affected.
// The one command this does not reach is the connection manager's own read, created before poweredStart
// told us that the ICM is running: see rootRetryAllowed().
static constexpr uint64_t kCommandTimeoutUs = 100000;

void keepCommandTimeout(ConfigCommand *cmd) {
	if (!cmd || !g.translate || !g.mode || !g.fn.cmdGetTimeout || !g.fn.cmdSetTimeout)
		return;
	uint64_t t = g.fn.cmdGetTimeout(cmd);
	if (t == 0 || t >= kCommandTimeoutUs)
		return;
	if (g.fn.cmdSetTimeout(cmd, kCommandTimeoutUs) == kIOReturnSuccess)   // refused while in progress
		__atomic_fetch_add(&g.stats.timeoutsRestored, 1, __ATOMIC_RELAXED);
}

// With a device attached at power-on the ICM stays silent for about 780 ms after DRIVER_READY, and
// createRootSwitch() reads the root router with that early command: 400 ms per call on macOS 15, 200 ms
// on macOS 26. Five retries gave 2.4 s there but only 1.2 s here (26.7.5 cold boot with an X5 attached,
// 2026-12-23: the 4th of 5 succeeded, 805 ms after DRIVER_READY). Keep the 2.4 s, whatever a call takes.
static constexpr uint32_t kRootRetriesMin = 5, kRootRetriesMax = 16;
static constexpr uint64_t kRootRetryBudgetMs = 2400;

bool rootRetryAllowed(uint32_t done, uint64_t startAbs) {
	if (done < kRootRetriesMin)
		return true;
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time() - startAbs, &ns);
	return done < kRootRetriesMax && ns < kRootRetryBudgetMs * 1000000ULL;
}

static bool ensureCarrier() {
	if (g.carrier)
		return true;
	if (!g.ctrl)
		return false;
	ConfigCommand *c = g.fn.readWithController(g.ctrl);
	if (!c) {
		TBXLOG("IOThunderboltConfigReadCommand::withController failed");
		return false;
	}
	g.fn.cmdSetRoute(c, 0);
	g.fn.readSetSpace(c, CFG_SWITCH);
	g.fn.readSetLength(c, 1);
	g.fn.readSetOffset(c, 0);
	g.fn.readSetPort(c, 0);
	g.carrierBuf = IOBufferMemoryDescriptor::withCapacity(kMaxPacket, kIODirectionIn);
	if (g.carrierBuf)
		g.fn.readSetRespMD(c, g.carrierBuf);
	keepCommandTimeout(c);           // no-op when the initWithController hook already did it
	g.carrier = c;
	return true;
}

// Caller holds gCarrierLock and has filled in what the TX hook will send. Returns Apple's status.
// timeoutUs: per try, 0 = the carrier's normal timeout. The control path carries nothing else meanwhile.
static int submitCarrier(uint8_t pdf, uint64_t timeoutUs) {
	g.icmRespLen = 0;
	g.icmRespReady = false;
	g.carrierInFlight = false;
	g.carrierPdf = pdf;
	g.carrierArmed = true;

	uint64_t normalUs = 0;
	if (timeoutUs && g.fn.cmdGetTimeout && g.fn.cmdSetTimeout) {
		normalUs = g.fn.cmdGetTimeout(g.carrier);
		g.fn.cmdSetTimeout(g.carrier, timeoutUs);
	}

	int st = g.fn.cmdSubmitSync(g.carrier);

	if (normalUs)
		g.fn.cmdSetTimeout(g.carrier, normalUs);
	g.carrierArmed = false;
	__atomic_store_n(&g.carrierInFlight, false, __ATOMIC_RELEASE);   // a late answer is now stray
	g.carrierPdf = PDF_ICM_CMD;
	return st;
}

static IOReturn icmRequest(const void *req, uint32_t reqLen, void *resp, uint32_t respCap, uint32_t *respLen,
                           uint64_t timeoutUs = 0) {
	if (respLen)
		*respLen = 0;
	if (!gCarrierLock)
		return kIOReturnNotReady;

	IOLockLock(gCarrierLock);
	IOReturn ret = kIOReturnNotReady;
	do {
		if (g.goingDown || g.shutdown)
			break;                       // unloaded (or about to be): nothing may be sent any more
		if (!ensureCarrier())
			break;
		uint32_t n = (reqLen + 3) & ~3U;
		if (n == 0 || n > kMaxPacket - 4) {
			ret = kIOReturnBadArgument;
			break;
		}
		bzero(g.icmReq, sizeof(g.icmReq));
		memcpy(g.icmReq, req, reqLen);
		g.icmReqLen = n;
		int st = submitCarrier(PDF_ICM_CMD, timeoutUs);
		g.stats.icmCommands++;

		const IcmHdr *qh = static_cast<const IcmHdr *>(req);
		const IcmHdr *rh = reinterpret_cast<const IcmHdr *>(g.icmResp);
		if (!g.icmRespReady) {
			ret = st ? st : kIOReturnNotResponding;
		} else if (g.icmRespLen < sizeof(IcmHdr) || rh->code != qh->code) {
			ret = kIOReturnIOError;
		} else {
			uint32_t c = g.icmRespLen < respCap ? g.icmRespLen : respCap;
			memcpy(resp, g.icmResp, c);
			if (respLen)
				*respLen = c;
			ret = (rh->flags & ICM_FLAGS_ERROR) ? kIOReturnError : kIOReturnSuccess;
		}
		if (ret != kIOReturnSuccess) {
			g.stats.icmCommandFailures++;
			TBXLOG("ICM command 0x%02x failed: 0x%x (submit 0x%x, resp %d len %u)",
			       qh->code, ret, st, g.icmRespReady, g.icmRespLen);
		}
	} while (0);
	IOLockUnlock(gCarrierLock);
	return ret;
}

// ---------------------------------------------------------------------------------------------
// ICM state machine
// ---------------------------------------------------------------------------------------------

static const char *stateName(IcmState s) {
	switch (s) {
		case IcmState::Unknown:      return "unknown";
		case IcmState::NotIcm:       return "not-icm";
		case IcmState::NotSupported: return "not-supported";
		case IcmState::SafeMode:     return "safe-mode";
		case IcmState::NoResponse:   return "no-response";
		case IcmState::Ready:        return "ready";
		case IcmState::Unloaded:     return "unloaded";
		case IcmState::Unusable:     return "unusable";
	}
	return "?";
}

void noteController(Controller *ctrl) {
	if (ctrl && !g.ctrl) {
		g.ctrl = ctrl;
		TBXLOG("IOThunderboltController found");
	}
}

static void findController() {
	if (g.ctrl)
		return;
	OSDictionary *match = IOService::serviceMatching("IOThunderboltController");
	if (!match)
		return;
	IOService *svc = IOService::copyMatchingService(match);
	match->release();
	if (!svc)
		return;
	if (!g.fn.mcController || OSMetaClassBase::safeMetaCast(svc, g.fn.mcController))
		noteController(reinterpret_cast<Controller *>(svc));
	svc->release();   // IOThunderboltController outlives us; no extra reference kept
}

// All-ones means the NHI did not answer (powered off, link down). It is never a register value.
static inline bool readFwSts(uint32_t &fw) {
	fw = mmioRead(REG_FW_STS);
	return fw != 0xffffffffU;
}

// An Alpine Ridge NHI that cannot be read: shadow Apple's writes until we know better, unless this
// controller was already found to run without the ICM.
static void shadowWhileUnknown() {
	if (g.icmState != IcmState::NotIcm)
		g.translate = true;
}

// Cheap probe from IOThunderboltController::poweredStart(): decide early whether Apple's writes
// must be kept away from the hardware.
static void probeIcmLocked() {
	if (g.mode == 0 || !mapNhi())
		return;
	uint32_t fw;
	if (!readFwSts(fw)) {
		// Controller not powered (RTD3): we cannot tell yet whether the ICM owns the fabric.
		// ensureIcmReady() decides at Apple's first scan, before Apple sends anything.
		shadowWhileUnknown();
		TBXLOG("NHI reads all-ones at poweredStart: ICM state decided at the first scan");
		return;
	}
	g.fwStsSeen = fw;
	if (fw & REG_FW_STS_ICM_EN) {
		g.icmSeen = true;
		g.translate = true;
		TBXLOG("ICM firmware is running (FW_STS 0x%08x): Apple writes will be shadowed", fw);
	} else {
		// One early sample does not prove the ICM is absent; ensureIcmReady() confirms it.
		TBXLOG("ICM_EN not set at poweredStart (FW_STS 0x%08x): decided at the first scan", fw);
	}
}

// Same lock as ensureIcmReady(): mapNhi() and the ICM state are only changed under it.
static void probeIcm() {
	if (!g.icmLock)
		return;
	IOLockLock(g.icmLock);
	probeIcmLocked();
	IOLockUnlock(g.icmLock);
}

// Caller holds g.icmLock. Returns true when the state is new, so repeated scans log it once.
static bool setState(IcmState s) {
	bool changed = g.icmState != s;
	g.icmState = s;
	return changed;
}

bool ensureIcmReady(const char *why) {
	if (!g.hooksReady || g.mode == 0 || !g.icmLock || g.shutdown)
		return false;
	findController();

	// Sleep or shutdown may start while we wait for the lock, the firmware or an answer. Neither can
	// wait for us (lateSleep runs with the controller gate held), so we notice and step aside.
	const uint32_t epoch = g.powerEpoch;
	auto overtaken = [epoch]() { return g.goingDown || g.shutdown || g.powerEpoch != epoch; };

	bool ok = false;
	IOLockLock(g.icmLock);
	do {
		if (overtaken())
			break;
		if (g.icmState == IcmState::Ready) {
			ok = true;
			break;
		}
		// A different chip stays different. Every other state may be a passing one and is read again.
		if (g.icmState == IcmState::NotSupported)
			break;
		if (!g.ctrl || !mapNhi())
			break;

		uint32_t fw;
		bool answered = readFwSts(fw);
		// Give a firmware that is just starting half a second before calling it absent.
		for (int i = 0; answered && i < 10 && !(fw & REG_FW_STS_ICM_EN) &&
		     g.icmState != IcmState::NotIcm && !overtaken(); i++) {
			IOSleep(50);
			answered = readFwSts(fw);
		}
		if (overtaken())
			break;
		if (!answered) {
			shadowWhileUnknown();
			TBXLOG("[%s] NHI reads all-ones, controller powered off?", why);
			break;
		}
		g.fwStsSeen = fw;
		if (!(fw & REG_FW_STS_ICM_EN)) {
			if (g.icmSeen) {
				// It owned the fabric earlier in this boot. Letting Apple write now would be the one
				// mistake we cannot take back.
				if (setState(IcmState::Unusable))
					TBXLOG("[%s] ICM_EN dropped (FW_STS 0x%08x): writes stay shadowed", why, fw);
			} else if (setState(IcmState::NotIcm)) {
				g.translate = false;
				shadowClear(false);
				pendingClear();
				TBXLOG("[%s] ICM not running (FW_STS 0x%08x), pass-through", why, fw);
			}
			break;
		}
		g.icmSeen = true;
		g.translate = true;

		// icm_ar_get_mode(): wait for NVM authentication, 60 x 50 ms, and give up without it
		for (int i = 0; answered && i < 60 && !(fw & REG_FW_STS_NVM_AUTH_DONE) && !overtaken(); i++) {
			IOSleep(50);
			answered = readFwSts(fw);
		}
		if (overtaken())
			break;
		uint32_t out = answered ? mmioRead(REG_OUTMAIL_CMD) : 0xffffffffU;
		if (!answered || out == 0xffffffffU) {
			TBXLOG("[%s] NHI stopped answering during the handshake, tried again later", why);
			break;
		}
		g.fwStsSeen = fw;
		if (!(fw & REG_FW_STS_NVM_AUTH_DONE)) {
			if (setState(IcmState::Unusable))
				TBXLOG("[%s] ICM firmware not authenticated after 3 s (FW_STS 0x%08x), no handshake", why, fw);
			break;
		}
		g.outmailSeen = out;
		g.fwMode = (out & REG_OUTMAIL_CMD_OPMODE_MASK) >> REG_OUTMAIL_CMD_OPMODE_SHIFT;
		if (g.fwMode == NHI_FW_SAFE_MODE) {
			if (setState(IcmState::SafeMode))
				TBXLOG("[%s] ICM firmware in safe mode", why);
			break;
		}
		if (g.fwMode != NHI_FW_CM_MODE) {
			// Linux refuses to drive the firmware in this mode, so do we. ICM_EN is still set,
			// i.e. the firmware owns the fabric: keep shadowing Apple's writes (g.translate stays).
			if (setState(IcmState::Unusable))
				TBXLOG("[%s] ICM firmware in unexpected mode %u (Linux refuses this too), no handshake", why, g.fwMode);
			break;
		}
		if (g.allowAllDevs) {
			IOReturn mr = mailbox(NHI_MAILBOX_ALLOW_ALL_DEVS, 0);
			TBXDBG("[%s] mailbox ALLOW_ALL_DEVS -> 0x%x", why, mr);
		}

		IcmDriverReady rq {};
		rq.hdr.code = ICM_DRIVER_READY;
		IcmArDriverReadyResp rp {};
		uint32_t rl = 0;
		g.announcedAbs = mach_absolute_time();
		IOReturn r = icmRequest(&rq, sizeof(rq), &rp, sizeof(rp), &rl);
		if (overtaken()) {
			// Whatever came back belongs to the time before the transition: handshake again after wake.
			g.icmState = IcmState::Unloaded;
			TBXLOG("[%s] handshake overtaken by sleep or shutdown", why);
			break;
		}
		if (r != kIOReturnSuccess || rl < sizeof(rp)) {
			g.icmState = IcmState::NoResponse;
			TBXLOG("[%s] ICM_DRIVER_READY not answered (0x%x, %u bytes). Writes stay shadowed.", why, r, rl);
			break;
		}
		g.romver = rp.romver;
		g.ramver = rp.ramver;
		g.icmInfo = rp.info;
		g.securityLevel = rp.info & ICM_AR_INFO_SLEVEL_MASK;
		g.rtd3 = (rp.hdr.flags & ICM_AR_FLAGS_RTD3) != 0;
		g.icmState = IcmState::Ready;
		ok = true;
		TBXLOG("[%s] ICM ready: rom %u ram %u info 0x%04x security level %u rtd3 %d",
		       why, g.romver, g.ramver, g.icmInfo, g.securityLevel, g.rtd3);
	} while (0);
	IOLockUnlock(g.icmLock);

	schedulePublish();
	return ok;
}

bool icmSleepPending() {
	return g.nhi && (g.icmState == IcmState::Ready || g.icmState == IcmState::NoResponse);
}

// ICM events that nobody handled yet describe a fabric we are about to give up.
static void dropEvents() {
	if (!g.lock)
		return;
	IOSimpleLockLock(g.lock);
	g.evTail = g.evHead;
	IOSimpleLockUnlock(g.lock);
}

void icmBeforeSleep() {
	if (!g.icmLock)
		return;
	g.goingDown = true;
	__atomic_fetch_add(&g.powerEpoch, 1, __ATOMIC_ACQ_REL);
	// Apple calls lateSleep with the controller gate held, and a handshake in flight (kick thread)
	// holds icmLock while it needs that gate to finish: waiting without a limit would hang the sleep.
	// Everything else that holds the lock sees goingDown and leaves within a mailbox timeout.
	bool locked = false;
	for (int i = 0; i < 600 && !(locked = IOLockTryLock(g.icmLock)); i++)
		IOSleep(1);
	if (!locked)
		TBXLOG("sleep: a handshake is still in flight, ICM not unloaded");
	if (locked && g.nhi && (g.icmState == IcmState::Ready || g.icmState == IcmState::NoResponse)) {
		// Linux icm_suspend(): icm_fr_save_devices() + NHI_MAILBOX_DRV_UNLOADS
		uint32_t fw0 = mmioRead(REG_FW_STS), in0 = mmioRead(REG_INMAIL_CMD), out0 = mmioRead(REG_OUTMAIL_CMD);
		IOReturn r1 = mailbox(NHI_MAILBOX_SAVE_DEVS, 0);
		uint32_t in1 = mmioRead(REG_INMAIL_CMD);
		IOReturn r2 = mailbox(NHI_MAILBOX_DRV_UNLOADS, 0);
		uint32_t in2 = mmioRead(REG_INMAIL_CMD);
		g.icmState = IcmState::Unloaded;
		TBXLOG("sleep: SAVE_DEVS 0x%x DRV_UNLOADS 0x%x (before: FW_STS %08x INMAIL %08x OUTMAIL %08x; "
		       "INMAIL after %08x / %08x)", r1, r2, fw0, in0, out0, in1, in2);
	}
	if (locked)
		IOLockUnlock(g.icmLock);
	dropEvents();
	// Everything Apple wrote before sleep is meaningless after the controller loses power;
	// Apple re-configures during its wake scan and the shadow is rebuilt from that.
	shadowClear(false);
	pendingClear();
	eepromDisarmAll();
	g.announcedAbs = 0;
	bridgeReset();
	g.goingDown = false;
	if (g.mode)
		scheduleKick(15000);
}

void icmBeforeShutdown() {
	if (!g.icmLock)
		return;
	// Final: no handshake, ICM command or rescan from here on, whatever is still queued or timed.
	g.shutdown = true;
	__atomic_fetch_add(&g.powerEpoch, 1, __ATOMIC_ACQ_REL);
	dropEvents();
	IOLockLock(g.icmLock);
	if (g.nhi && (g.icmState == IcmState::Ready || g.icmState == IcmState::NoResponse)) {
		IOReturn r = mailbox(NHI_MAILBOX_DRV_UNLOADS, 0);
		g.icmState = IcmState::Unloaded;
		TBXLOG("shutdown: DRV_UNLOADS 0x%x", r);
	}
	IOLockUnlock(g.icmLock);
}

// ---------------------------------------------------------------------------------------------
// ICM events
// ---------------------------------------------------------------------------------------------

void queueIcmEvent(const uint8_t *wire, uint32_t len) {
	g.stats.icmEvents++;
	if (!g.lock || !g.evCall || len < 8)
		return;
	uint32_t n = (len - 4) & ~3U;                   // strip CRC
	if ((uint8_t)rdBE(wire) == ICM_EVENT_DEVICE_DISCONNECTED) {
		// Here and not in eventThread(): the DROM window has to be gone before a replacement on the
		// same route can be scanned. link_info is the upper half of the second dword.
		uint32_t li = n >= sizeof(IcmFrEventDeviceDisconnected) ? rdBE(wire + 4) >> 16 : 0;
		eepromDisarm(li & ICM_LINK_INFO_LINK_MASK, (li & ICM_LINK_INFO_DEPTH_MASK) >> ICM_LINK_INFO_DEPTH_SHIFT);
	}
	if (g.bridge)
		bridgeNoteEvent(wire, n);                   // same reason: known before Apple is told to rescan
	IOSimpleLockLock(g.lock);
	IcmEvent &ev = g.events[g.evHead % kEventSlots];
	for (uint32_t i = 0; i < n; i += 4)
		wrRaw(ev.data + i, rdBE(wire + i));
	ev.len = n;
	g.evHead++;
	if (g.evHead - g.evTail > kEventSlots)
		g.evTail = g.evHead - kEventSlots;          // drop the oldest
	IOSimpleLockUnlock(g.lock);
	thread_call_enter(g.evCall);
}

static bool popEvent(IcmEvent *out) {
	bool have = false;
	IOSimpleLockLock(g.lock);
	if (g.evTail != g.evHead) {
		*out = g.events[g.evTail % kEventSlots];
		g.evTail++;
		have = true;
	}
	IOSimpleLockUnlock(g.lock);
	return have;
}

static void approveDevice(const IcmFrEventDeviceConnected *e) {
	IcmFrApproveDevice rq {};
	rq.hdr.code = ICM_APPROVE_DEVICE;
	memcpy(rq.ep_uuid, e->ep_uuid, sizeof(rq.ep_uuid));
	rq.connection_key = e->connection_key;
	rq.connection_id = e->connection_id;
	IcmFrApproveDevice rp {};
	uint32_t rl = 0;
	IOReturn r = icmRequest(&rq, sizeof(rq), &rp, sizeof(rp), &rl);
	g.stats.approvals++;
	TBXLOG("approve device key %u id %u -> 0x%x", e->connection_key, e->connection_id, r);
}

// Linux icm_fr_approve_xdomain_paths(): the firmware connects the two NHI rings to the cable.
static constexpr uint64_t kXdApproveTimeoutUs = 1000000;

IOReturn icmApproveXDomain(const IcmFrApproveXDomain *rq) {
	if (g.icmState != IcmState::Ready)
		return kIOReturnNotReady;
	IcmFrApproveXDomain rp {};
	uint32_t rl = 0;
	return icmRequest(rq, sizeof(*rq), &rp, sizeof(rp), &rl, kXdApproveTimeoutUs);
}

// Linux icm_fr_disconnect_xdomain_paths(): both steps through the mailbox, no control packet.
IOReturn icmDisconnectXDomain(uint32_t connector) {
	if (g.icmState != IcmState::Ready || g.goingDown || g.shutdown)
		return kIOReturnNotReady;             // unloaded: the firmware has already dropped the path
	const uint32_t cmd = connector ? NHI_MAILBOX_DISCONNECT_PB : NHI_MAILBOX_DISCONNECT_PA;
	IOReturn r1 = mailbox(cmd, 1);
	IOSleep(1);
	IOReturn r2 = mailbox(cmd, 2);
	return r1 ? r1 : r2;
}

// One dword of a host adapter's config space, straight to the hardware.
static IOReturn hostPort(bool write, uint32_t port, uint32_t offset, uint32_t *value) {
	if (!gCarrierLock)
		return kIOReturnNotReady;
	IOLockLock(gCarrierLock);
	IOReturn ret = kIOReturnNotReady;
	if (!g.goingDown && !g.shutdown && ensureCarrier()) {
		g.carrierAddr = Addr {offset, 1, port, CFG_PORT, 0}.encode();
		g.carrierValue = write ? *value : 0;
		int st = submitCarrier(write ? PDF_WRITE : PDF_READ, 0);
		ret = g.icmRespReady ? kIOReturnSuccess : st ? st : kIOReturnNotResponding;
		if (ret == kIOReturnSuccess && !write)
			*value = g.carrierValue;
	}
	IOLockUnlock(gCarrierLock);
	return ret;
}

// Linux icm_reset_phy_port(): both lanes off and on again, as if the cable had been pulled for a moment.
// Only when both are up. Linux gives up at the first error; here lanes that may be off are switched on again
// in any case, because a connector left off would stay dead until the next power cycle.
// kIOReturnAborted: nothing was changed, the peer left or the computer slept. kIOReturnOffline: a lane stayed off.
IOReturn icmRetrainConnector(uint32_t connector, uint32_t epoch) {
	const uint32_t port[2] {2 * connector + 1, 2 * connector + 2};
	uint32_t was[2] {};
	for (int i = 0; i < 2; i++) {
		IOReturn r = kIOReturnNotReady;
		for (int t = 0; t < 5 && r != kIOReturnSuccess && !g.shutdown; t++) {
			if (t)
				IOSleep(100);                 // the firmware may still be busy with the boot devices
			r = hostPort(false, port[i], kLaneCs1, &was[i]);
		}
		if (r != kIOReturnSuccess)
			return r;
	}
	if (laneState(was[0]) != kLaneUp || laneState(was[1]) != kLaneUp) {
		TBXLOG("connector %u: lanes 0x%08x 0x%08x not both up, left alone", connector, was[0], was[1]);
		return kIOReturnNotReady;
	}

	// Reading may have taken seconds, and by now a disk may be there instead. Not asked again for the second lane:
	// the firmware reports the peer as gone as soon as the first one is off.
	if (!bridgeHolds(connector, epoch))
		return kIOReturnAborted;

	IOReturn ret = kIOReturnSuccess;
	for (int i = 0; i < 2 && ret == kIOReturnSuccess; i++) {
		uint32_t v = was[i] | kLaneCs1Disable;
		ret = hostPort(true, port[i], kLaneCs1, &v);
	}
	IOSleep(1);
	for (int i = 0; i < 2; i++) {
		IOReturn on = kIOReturnNotReady;
		for (int t = 0; t < 20 && on != kIOReturnSuccess && !g.shutdown; t++) {
			if (t)
				IOSleep(100);
			uint32_t v = was[i];
			if (hostPort(false, port[i], kLaneCs1, &v) != kIOReturnSuccess)
				v = was[i];
			v &= ~kLaneCs1Disable;
			on = hostPort(true, port[i], kLaneCs1, &v);
		}
		if (on != kIOReturnSuccess) {
			TBXLOG("connector %u: lane %u could not be switched on again: 0x%x", connector, port[i], on);
			ret = kIOReturnOffline;
		}
	}
	return ret;
}

// The firmware reports everything that is connected after each DRIVER_READY.
IOReturn icmAnnounceAgain() {
	if (g.icmState != IcmState::Ready)
		return kIOReturnNotReady;
	IcmDriverReady rq {};
	rq.hdr.code = ICM_DRIVER_READY;
	IcmArDriverReadyResp rp {};
	uint32_t rl = 0;
	return icmRequest(&rq, sizeof(rq), &rp, sizeof(rp), &rl);
}

// ICM state as an event should see it. Taking the handshake lock makes an event that arrives right
// behind the DRIVER_READY answer wait until the state and the security level are valid.
static IcmState settledState(uint32_t *securityLevel) {
	IOLockLock(g.icmLock);
	IcmState st = g.icmState;
	*securityLevel = g.securityLevel;
	IOLockUnlock(g.icmLock);
	return (g.goingDown || g.shutdown) ? IcmState::Unloaded : st;
}

static void eventThread(thread_call_param_t, thread_call_param_t) {
	IcmEvent ev;             // ~260 bytes on the stack; a thread call may run on several threads
	bool rescan = false;
	while (popEvent(&ev)) {
		if (ev.len < sizeof(IcmHdr))
			continue;
		uint32_t sl = 0xff;
		const IcmState st = settledState(&sl);
		const IcmHdr *h = reinterpret_cast<const IcmHdr *>(ev.data);
		switch (h->code) {
			case ICM_EVENT_DEVICE_CONNECTED: {
				if (ev.len < offsetof(IcmFrEventDeviceConnected, ep_name))
					break;
				auto e = reinterpret_cast<const IcmFrEventDeviceConnected *>(ev.data);
				uint16_t li = e->link_info;
				TBXLOG("ICM: device connected link %u depth %u approved %d rejected %d boot %d key %u id %u",
				       li & ICM_LINK_INFO_LINK_MASK, (li & ICM_LINK_INFO_DEPTH_MASK) >> ICM_LINK_INFO_DEPTH_SHIFT,
				       !!(li & ICM_LINK_INFO_APPROVED), !!(li & ICM_LINK_INFO_REJECTED), !!(li & ICM_LINK_INFO_BOOT),
				       e->connection_key, e->connection_id);
				// Before DRIVER_READY the ICM approved devices by itself. In SL1 it now waits for us;
				// keep the old behaviour so hot-plug works exactly as before.
				if (!(li & (ICM_LINK_INFO_APPROVED | ICM_LINK_INFO_REJECTED)) && g.autoApprove &&
				    st == IcmState::Ready && sl == SL_USER)
					approveDevice(e);
				rescan = true;
				break;
			}
			case ICM_EVENT_DEVICE_DISCONNECTED: {
				uint16_t li = ev.len >= sizeof(IcmFrEventDeviceDisconnected)
					? reinterpret_cast<const IcmFrEventDeviceDisconnected *>(ev.data)->link_info : 0;
				TBXLOG("ICM: device disconnected link %u depth %u", li & ICM_LINK_INFO_LINK_MASK,
				       (li & ICM_LINK_INFO_DEPTH_MASK) >> ICM_LINK_INFO_DEPTH_SHIFT);
				shadowClear(true);
				rescan = true;
				break;
			}
			case ICM_EVENT_XDOMAIN_CONNECTED: {
				rescan = true;
				if (ev.len < sizeof(IcmFrEventXDomainConnected)) {
					TBXLOG("ICM: XDomain connected (%u bytes)", ev.len);
					break;
				}
				// First four bytes of each UUID, printed as in its text form: enough to compare "we" with
				// the Domain UUID in System Information.
				auto e = reinterpret_cast<const IcmFrEventXDomainConnected *>(ev.data);
				TBXLOG("ICM: XDomain connected link_info 0x%04x route 0x%x:%x peer %08x- (its route 0x%x:%x), we are %08x- to it",
				       e->link_info, e->local_route_hi, e->local_route_lo, rdBE(e->remote_uuid),
				       e->remote_route_hi, e->remote_route_lo, rdBE(e->local_uuid));
				break;
			}
			case ICM_EVENT_XDOMAIN_DISCONNECTED:
				if (ev.len >= sizeof(IcmFrEventXDomainDisconnected)) {
					auto e = reinterpret_cast<const IcmFrEventXDomainDisconnected *>(ev.data);
					TBXLOG("ICM: XDomain disconnected link_info 0x%04x peer %08x-", e->link_info, rdBE(e->remote_uuid));
				} else {
					TBXLOG("ICM: XDomain disconnected (%u bytes)", ev.len);
				}
				rescan = true;
				break;
			case ICM_EVENT_RTD3_VETO:
				TBXLOG("ICM: RTD3 veto");
				break;
			default:
				TBXLOG("ICM: event 0x%02x (%u bytes)", h->code, ev.len);
				break;
		}
	}
	if (rescan)
		scheduleRescan(250);
	schedulePublish();
}

static void rescanThread(thread_call_param_t, thread_call_param_t) {
	if (!g.rescanOnEvent || g.shutdown)      // during sleep Apple's startRescan() ignores the call itself
		return;
	if (!g.cm && g.ctrl && g.fn.ctrlGetConnMgr)
		g.cm = g.fn.ctrlGetConnMgr(g.ctrl);
	if (g.cm && g.fn.cmStartRescan) {
		g.stats.rescans++;
		TBXDBG("startRescan");
		g.fn.cmStartRescan(g.cm);   // takes the controller gate itself; we hold nothing
	}
}

void scheduleRescan(uint32_t delayMs) {
	if (!g.rescanCall)
		return;
	uint64_t deadline;
	clock_interval_to_deadline(delayMs, kMillisecondScale, &deadline);
	thread_call_enter_delayed(g.rescanCall, deadline);
}

// ---------------------------------------------------------------------------------------------
// IORegistry: IOThunderboltController -> "TBICMBridge" { ... }
// ---------------------------------------------------------------------------------------------

static void setNum(OSDictionary *d, const char *k, uint64_t v) {
	if (OSNumber *n = OSNumber::withNumber(v, 64)) {
		d->setObject(k, n);
		n->release();
	}
}

static void setStr(OSDictionary *d, const char *k, const char *v) {
	if (OSString *s = OSString::withCString(v)) {
		d->setObject(k, s);
		s->release();
	}
}

// ---------------------------------------------------------------------------------------------
// Log ring (see TBXLOG in tbx.hpp)
// ---------------------------------------------------------------------------------------------

static constexpr uint32_t kLogLines = 256;
static constexpr uint32_t kLogLineLen = 160;
static char gLog[kLogLines][kLogLineLen];
static uint32_t gLogNext = 0;
static IOSimpleLock *gLogLock = nullptr;

void initLog() {
	if (!gLogLock)
		gLogLock = IOSimpleLockAlloc();
}

void logLine(const char *fmt, ...) {
	if (!gLogLock)
		return;
	char line[kLogLineLen];
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	int n = snprintf(line, sizeof(line), "%6llu.%03llu ", ns / 1000000000ULL, (ns / 1000000ULL) % 1000ULL);
	if (n < 0 || n >= (int)sizeof(line))
		n = 0;
	va_list va;
	va_start(va, fmt);
	vsnprintf(line + n, sizeof(line) - (size_t)n, fmt, va);
	va_end(va);
	IOSimpleLockLock(gLogLock);
	memcpy(gLog[gLogNext % kLogLines], line, sizeof(line));
	gLogNext++;
	IOSimpleLockUnlock(gLogLock);
	__atomic_fetch_add(&g.gen, 1, __ATOMIC_RELAXED);
}

static OSArray *logSnapshot() {
	if (!gLogLock)
		return nullptr;
	OSArray *a = OSArray::withCapacity(kLogLines);
	if (!a)
		return nullptr;
	IOSimpleLockLock(gLogLock);
	uint32_t end = gLogNext;
	IOSimpleLockUnlock(gLogLock);
	uint32_t start = end > kLogLines ? end - kLogLines : 0;
	for (uint32_t i = start; i < end; i++) {
		char line[kLogLineLen];
		IOSimpleLockLock(gLogLock);
		memcpy(line, gLog[i % kLogLines], sizeof(line));
		IOSimpleLockUnlock(gLogLock);
		line[kLogLineLen - 1] = '\0';
		if (OSString *s = OSString::withCString(line)) {
			a->setObject(s);
			s->release();
		}
	}
	return a;
}

// The dictionary used to be rebuilt only on handshakes, ICM events and rescans, so everything
// Apple did after the handshake was invisible (first real boot: HAL counted 14 TX / 14 RX while
// ioreg still showed the 1.7 s snapshot). Now the thread re-arms itself every second and rebuilds
// whenever a trace or log entry was added since the last run; schedulePublish() forces a rebuild.
// 1 s while diagnosing, 5 s otherwise (fewer idle wake-ups); schedulePublish() is immediate anyway.
static constexpr uint32_t kPublishPeriodMs = 5000;
static constexpr uint32_t kPublishPeriodDiagMs = 1000;
static inline uint32_t publishPeriod() { return (g.diag || g.verbose) ? kPublishPeriodDiagMs : kPublishPeriodMs; }
static volatile bool gPublishForce = false;
static uint32_t gPublishedGen = 0;

static void armPublish(uint32_t delayMs) {
	if (!g.publishCall)
		return;
	uint64_t deadline;
	clock_interval_to_deadline(delayMs, kMillisecondScale, &deadline);
	thread_call_enter_delayed(g.publishCall, deadline);
}

static void publishThread(thread_call_param_t, thread_call_param_t) {
	uint32_t gen = __atomic_load_n(&g.gen, __ATOMIC_RELAXED);
	bool force = __atomic_exchange_n(&gPublishForce, false, __ATOMIC_RELAXED);
	IOService *svc = controllerService();
	if (!svc || (!force && gen == gPublishedGen)) {
		armPublish(publishPeriod());
		return;
	}
	OSDictionary *d = OSDictionary::withCapacity(64);
	if (!d) {
		armPublish(publishPeriod());
		return;
	}
	gPublishedGen = gen;
	uint64_t nowNs = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
	setNum(d, "Published At ms", nowNs / 1000000ULL);
	setNum(d, "Publish Gen", gen);   // not "Generation": that name is Apple's topology counter
	static const char *pdfNames[16] = {"0", "Read", "Write", "Error", "NotifyAck", "Event", "XDReq", "XDResp",
	                                   "Override", "Reset", "ICMEvent", "ICMCmd", "ICMResp", "PrepSleep", "14", "15"};
	setStr(d, "ICM State", stateName(g.icmState));
	setNum(d, "Mode", g.mode);
	setNum(d, "Write Policy", g.writePolicy);
	setNum(d, "Shadow Mode", g.shadowMode);
	setNum(d, "Translating", g.translate);
	setNum(d, "NHI Device", g.nhiDevice);
	setNum(d, "FW Mode", g.fwMode);
	setNum(d, "Security Level", g.securityLevel);
	setNum(d, "ICM ROM", g.romver);
	setNum(d, "ICM RAM", g.ramver);
	setNum(d, "ICM Info", g.icmInfo);
	setNum(d, "RTD3", g.rtd3);
	// last values read while the NHI was known to be awake (handshake / probe); no MMIO here
	setNum(d, "FW_STS", g.fwStsSeen);
	setNum(d, "OUTMAIL_CMD", g.outmailSeen);
	setNum(d, "Writes Shadowed", g.stats.writesShadowed);
	setNum(d, "Writes Passed", g.stats.writesPassed);
	setNum(d, "Requests Swallowed", g.stats.requestsSwallowed);
	setNum(d, "Reads Overlaid", g.stats.readsOverlaid);
	setNum(d, "Shadow Auto-Unpinned", g.stats.shadowAutoUnpinned);
	setNum(d, "Shadow Full", g.stats.shadowFull);
	setNum(d, "ICM Commands", g.stats.icmCommands);
	setNum(d, "ICM Command Failures", g.stats.icmCommandFailures);
	setNum(d, "ICM Events", g.stats.icmEvents);
	setNum(d, "ICM Stray Responses", g.stats.icmStrayResponses);
	setNum(d, "Rescans", g.stats.rescans);
	setNum(d, "Approvals", g.stats.approvals);
	setNum(d, "Kicks", g.stats.kicks);
	setNum(d, "TX Unmapped", g.stats.txUnmapped);
	setNum(d, "Reads Unattributed", g.stats.readsUnattributed);
	setNum(d, "EEPROM Ops", g.stats.eepromOps);
	setNum(d, "Apple Scan Count", (uint64_t)(int64_t)g.scanNet);
	setNum(d, "Apple Client Scan Count", (uint64_t)(int64_t)g.clientScanNet);
	if (g.diag)                       // kernel slide only while diagnosing (ioreg is world-readable)
		setNum(d, "KC Slide", g.kcSlide);
	setNum(d, "PCI Devices Behind Upstream", g.pciDevsBehindUp);
	setNum(d, "Hidden Adapters", g.hidePortMask);
	setNum(d, "Adapter Reads Hidden", g.stats.adaptersHidden);
	setNum(d, "GO2SX Deferred", g.stats.go2sxDeferred);
	setNum(d, "Root Switch Retries", g.stats.rootRetries);
	setNum(d, "RX CRC Errors", g.stats.rxCrcErrors);
	setNum(d, "Command Timeouts Restored", g.stats.timeoutsRestored);
	setNum(d, "Defer GO2SX", g.deferGo2Sx);
	setNum(d, "Bridge", g.bridge);
	if (g.bridge) {
		bool approved = false;
		setNum(d, "Bridge Peers", bridgeSummary(&approved));
		setNum(d, "Bridge Path Up", approved);
		setNum(d, "Bridge Peer Events", g.stats.xdPeers);
		setNum(d, "Bridge Reads Answered", g.stats.xdReadsAnswered);
		setNum(d, "Bridge UUIDs Answered", g.stats.xdUuidsAnswered);
		setNum(d, "Bridge UUID Swaps", g.stats.xdUuidSwaps);
		setNum(d, "Bridge Bonding Refused", g.stats.xdBondingRefused);
		setNum(d, "Bridge Paths Approved", g.stats.xdApproved);
		setNum(d, "Bridge Approve Failures", g.stats.xdApproveFailures);
		setNum(d, "Bridge Disconnects", g.stats.xdDisconnects);
		setNum(d, "Bridge Fast Binds", g.stats.xdFastBinds);
		setNum(d, "Bridge Fast RX Binds", g.stats.xdFastRxBinds);
		setNum(d, "Bridge Fast TX Mapper", g.stats.xdFastMapper[0]);
		setNum(d, "Bridge Fast RX Mapper", g.stats.xdFastMapper[1]);
		setNum(d, "Bridge Fast", g.bridgeFast);
		setNum(d, "Bridge Retrains", g.stats.xdRetrains);
		setNum(d, "Bridge NHI Port Fixes", g.stats.xdPortFixes);
	}
	setNum(d, "Diagnostics", g.diag);

	OSDictionary *tx = OSDictionary::withCapacity(16), *rx = OSDictionary::withCapacity(16);
	for (int i = 0; i < 16 && tx && rx; i++) {
		if (g.stats.tx[i]) setNum(tx, pdfNames[i], g.stats.tx[i]);
		if (g.stats.rx[i]) setNum(rx, pdfNames[i], g.stats.rx[i]);
	}
	if (tx) { d->setObject("TX by PDF", tx); tx->release(); }
	if (rx) { d->setObject("RX by PDF", rx); rx->release(); }

	// Raw trace ring (TraceEntry[kTraceSize]) for offline decoding with tools/tbxtrace.py. Only
	// recorded with -tbxdiag / -tbxdbg (0.1.0-pre.9), so only published then (24 KB per rebuild).
	if (g.diag || g.verbose) {
		if (OSData *t = OSData::withBytes(g.trace, sizeof(g.trace))) {
			d->setObject("Trace", t);
			t->release();
		}
		setNum(d, "Trace Next", g.traceNext);
	}
	if (OSArray *log = logSnapshot()) {
		d->setObject("Log", log);
		log->release();
	}

	svc->setProperty("TBICMBridge", d);
	d->release();
	armPublish(publishPeriod());
}

// Safety net. Apple only retries the root-switch read when something makes it scan again, and
// without DRIVER_READY nothing will (no ICM events). The kick runs 10 s after the hooks are
// installed and 15 s after every lateSleep (mach_absolute_time does not advance in S3, so that
// is 15 s of awake time). If no scan has completed the handshake by then - hooks routed after
// Apple's first scan, DRIVER_READY unanswered, or a wake path without wakeScan - it retries the
// handshake and asks Apple to rescan. At most kMaxKicks attempts per arming.
static constexpr uint32_t kMaxKicks = 3;
static uint32_t gKickAttempts = 0;

static void armKick(uint32_t delayMs) {
	if (!g.kickCall)
		return;
	uint64_t deadline;
	clock_interval_to_deadline(delayMs, kMillisecondScale, &deadline);
	thread_call_enter_delayed(g.kickCall, deadline);
}

static void kickThread(thread_call_param_t, thread_call_param_t) {
	if (g.shutdown)
		return;
	findController();
	if (!g.ctrl)
		return;
	if (!g.cm && g.fn.ctrlGetConnMgr)
		g.cm = g.fn.ctrlGetConnMgr(g.ctrl);

	IcmState st = g.icmState;
	if (st == IcmState::Ready || st == IcmState::NotIcm || st == IcmState::NotSupported ||
	    st == IcmState::SafeMode)
		return;                                   // handshake done, or nothing to do

	g.stats.kicks++;
	TBXLOG("kick %u/%u: ICM state %s, connection manager %s", gKickAttempts + 1, kMaxKicks, stateName(st),
	       g.cm ? "known" : "not yet seen");
	if (ensureIcmReady("kick")) {
		if (g.cm && g.fn.cmStartRescan) {
			g.stats.rescans++;
			g.fn.cmStartRescan(g.cm);             // Apple re-reads the root switch now that ICM answers
		}
	} else if (++gKickAttempts < kMaxKicks) {
		armKick(10000);
	}
}

void scheduleKick(uint32_t delayMs) {
	gKickAttempts = 0;
	armKick(delayMs);
}

void schedulePublish() {
	gPublishForce = true;
	if (g.publishCall && g.ctrl)
		thread_call_enter(g.publishCall);   // moves a pending periodic run forward
}

bool initIcm() {
	if (!g.icmLock) g.icmLock = IOLockAlloc();
	if (!gCarrierLock) gCarrierLock = IOLockAlloc();
	if (!gMailboxLock) gMailboxLock = IOLockAlloc();
	if (!g.evCall) g.evCall = thread_call_allocate(eventThread, nullptr);
	if (!g.rescanCall) g.rescanCall = thread_call_allocate(rescanThread, nullptr);
	if (!g.publishCall) g.publishCall = thread_call_allocate(publishThread, nullptr);
	if (!g.kickCall) g.kickCall = thread_call_allocate(kickThread, nullptr);
	return g.icmLock && gCarrierLock && gMailboxLock && g.evCall && g.rescanCall && g.publishCall && g.kickCall;
}

// Called from IOThunderboltController::poweredStart() hook.
void controllerStarting(Controller *ctrl) {
	noteController(ctrl);
	probeIcm();
}

} // namespace tbx
