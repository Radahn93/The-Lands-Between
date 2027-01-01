//
//  tbx_rtpc.cpp - Apple's drivers let go of the empty Thunderbolt chip, its power is cut for three seconds, and all comes
//  back: without a sleep or a restart. By itself after a computer was connected, or on request (both with -tbxrtpc).
//
//  Why: after a Linux computer with an approved network path the chip brings the next device up on its second lane only,
//  and it may drop out. Waiting does not help, neither do idle drivers alone. A cut does: every time on 2026-12-31 that
//  the fault was shown first. A Windows computer does not leave the fault behind; it gets its cut all the same.
//
//  On a Mac with this chip both drivers call an ACPI method, RTPC(0), when they are done with it; the platform then
//  takes its power away, and RTPC(1) comes before they use it again. This machine has no such method. A round
//  brings both drivers to the point where they would call it, notes how far the PCIe bridges above them go down, and
//  brings everything back. Only 7 also cuts the power in between (powerCycle() here, the switch is in tbx_power.cpp).
//
//  Facts it rests on (disassembly of 26.7.5, 25G450):
//  - AppleUSBHostPort::forcePower(0) on every port leaves AppleUSBXHCIAR nothing to stay up for. On its way down
//    lowerOnePowerStateTo(1) calls callAcpiRtpcMethod(0), on its way up raiseOnePowerStateTo(2) calls it with 1.
//    A Type-C port of a Mac does the same when its cable is pulled (cableChangeOccurred: forcePower(0, 1000)).
//  - AppleThunderboltNHIIntelPCI::startPowerSavingsTimer() arms a timer if the byte at +0xf8 is set. Its length is the
//    field at +0xf4, in us: 10 s, or boot-arg tbrtpctime in ms. Nothing else reads that field, and it is read anew
//    each time. So a round can have a shorter one and put Apple's back afterwards.
//    Without RTPC in ACPI setupPowerSavings() clears the byte, so the timer never runs here. It switches
//    the HAL and the hot-plug bridges off; NHIType3::sleep() then ends with enablePower(0) = RTPC(0).
//  - exitPowerSavings(true) is the way back, called by Apple from a thread call without a lock (doorbellCallback).
//    The first thing it does is to cancel the timer. Apple does the same by itself when a device appears
//    (setDevicesConnectedState): so a round that is given up leaves no timer behind that fires under a device.
//  - lateSleep(), where the ICM is unloaded for a system sleep, is not part of this path. So it is unloaded when
//    NHIType3::sleep() begins: after IOThunderboltFamily's own traffic, as in a system sleep.
//

#include "tbx.hpp"
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <kern/clock.h>

namespace tbx {

enum : uint32_t { kPortOff = 0, kPortOn = 3, kHalOff = 0, kHalOn = 3, kXhcOff = 0, kXhcSuspended = 2 };
static constexpr uint32_t kMaxWatched = 16, kMaxPorts = 4;
static constexpr uint32_t kLcFresh = 0x01003300;           // switch +0x1a0 after a boot or a sleep, before any partner
static constexpr size_t kDoPowerSavings = 0xf8;           // bytes in AppleThunderboltNHIIntelPCI, see rtpcTimerKnown()
static constexpr size_t kTimerLength = 0xf4;              // uint32_t, us, see rtpcLengthKnown()
static constexpr size_t kInPowerSavings = 0xf9;           // set when the timer fires, before the NHI is sent to sleep

struct Watched {
	IOService *s;
	char     name[12];
	uint32_t first, last, lowest;
};

static Watched   gW[kMaxWatched];
static uint32_t  gWatched = 0;
static IOService *gPort[kMaxPorts];
static uint32_t  gPorts = 0;
static int32_t   gHal = -1, gXhc = -1;                    // index in gW
static bool      gTooMany = false;                       // more USB ports than this chip has: not ours to switch off
static thread_call_t gCall = nullptr, gAuto = nullptr;
static uint64_t  gStart = 0;
static bool      gDpCame = false, gTbtCame = false;       // something appeared on the connector during the round
static IOPCIDevice *gRoot = nullptr, *gChip = nullptr;    // root port and the chip's upstream port; retained in gW
static uint32_t  gEvents = 0;                              // g.rtpc.events when the connector was found empty
static uint32_t  gChipId = 0, gBuses = 0, gLcBefore = 0;
static uint32_t  gTimerMs = 0, gOffMs = 0;                // of the round that runs
static bool      gChanged = false;                       // the last look before the cut found the connector no longer empty

static uint64_t nowMs() {
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000ULL;
}

// The automatic cut: this long after the last Thunderbolt partner left; asked again soon at first, then now and then.
static constexpr uint32_t kEmptyFor = 5000, kAskSoon = 2000, kAskLater = 15000, kAskSoonTimes = 10;
// Rounds in a row that only did not get as far as the cut, everything back as before. Any other failure is the last one.
static constexpr uint32_t kMisses = 3;
static void autoArm(uint32_t ms);

// startPowerSavingsTimer() has to look at the byte we set: testb $1, 0xf8(%rbx), then the "going to sleep" byte 0x10a.
bool rtpcTimerKnown(const uint8_t *code) {
	static const uint8_t want[] {0xf6, 0x83, kDoPowerSavings, 0, 0, 0, 1, 0x74};
	static const uint8_t next[] {0xf6, 0x83, 0x0a, 1, 0, 0, 1, 0x75};
	if (!code)
		return false;
	for (uint32_t i = 0; i < 0x140; i++)
		if (!memcmp(code + i, want, sizeof(want)))
			return !memcmp(code + i + sizeof(want) + 1, next, sizeof(next));   // + the jump's distance
	return false;
}

// A little further on it loads the length for the timer: movl 0xf4(%rbx), %esi.
bool rtpcLengthKnown(const uint8_t *code) {
	static const uint8_t check[] {0xf6, 0x83, kDoPowerSavings, 0, 0, 0, 1, 0x74};
	static const uint8_t load[] {0x8b, 0xb3, kTimerLength, 0, 0, 0};
	if (!rtpcTimerKnown(code))
		return false;
	uint32_t at = 0;
	while (memcmp(code + at, check, sizeof(check)))
		at++;
	for (uint32_t i = at; i < at + 0x60; i++)
		if (!memcmp(code + i, load, sizeof(load)))
			return true;
	return false;
}

// ---------------------------------------------------------------------------------------------
// What Apple's drivers say (called from the hooks)
// ---------------------------------------------------------------------------------------------

// exitPowerSavings() asks the other byte, as NHIType3::sleep() does: testb $1, 0xf9(%rbx).
bool rtpcWayBackKnown(const uint8_t *code) {
	static const uint8_t want[] {0xf6, 0x83, kInPowerSavings, 0, 0, 0, 1, 0x75};
	for (uint32_t i = 0; code && i < 0x180; i++)
		if (!memcmp(code + i, want, sizeof(want)))
			return true;
	return false;
}

//
// After a computer that restarted with its cable in, something wakes the NHI at the moment the timer fires (3 of 3 on
// 2026-12-31): Apple takes the byte back, sleep() still runs once, and ten seconds later the timer comes again and it
// sleeps for good. So `entering` stays until the round goes back, and only a sleep with the byte set counts.
void rtpcNhiSleeping(void *nhi) {
	if (!g.rtpc.entering)
		return;
	if (!(static_cast<const uint8_t *>(nhi)[kInPowerSavings] & 1)) {
		TBXLOG("rtpc: this sleep is not the timer's, the ICM stays loaded");   // woken again, or the system's own
		return;
	}
	// Woken and asleep again without a handshake in between: it is still unloaded, there is nothing to confirm.
	const bool still = g.rtpc.unloaded && g.icmState == IcmState::Unloaded;
	g.rtpc.moving = true;                                  // until the new epoch is noted it is no surprise
	g.rtpc.hold = true;                                    // nobody talks to the NHI until it is told to come back
	g.rtpc.unloaded = icmBeforeSleep() || still;
	g.rtpc.epoch = g.powerEpoch;
	__atomic_store_n(&g.rtpc.moving, false, __ATOMIC_RELEASE);
	TBXLOG("rtpc: NHI goes to sleep, ICM %s before it", g.rtpc.unloaded ? "unloaded" : "did NOT confirm that it was unloaded");
}

void rtpcNhiPower(bool on) {
	if (g.rtpc.phase == RtpcIdle)
		return;
	(on ? g.rtpc.nhiOn : g.rtpc.nhiOff)++;
	TBXLOG("rtpc: +%llu ms Thunderbolt driver: RTPC(%d)", (unsigned long long)(nowMs() - gStart), on);
}

void rtpcNhiAwake() {
	g.rtpc.hold = false;
	if (g.rtpc.phase == RtpcIdle)
		g.rtpc.leaving = false;                            // should the message about it be missing
}

void rtpcXhcPower(uint32_t on) {
	if (g.rtpc.phase == RtpcIdle)
		return;
	(on ? g.rtpc.xhcOn : g.rtpc.xhcOff)++;
	TBXLOG("rtpc: +%llu ms USB-C driver: RTPC(%u)", (unsigned long long)(nowMs() - gStart), on);
}

// Only after Thunderbolt: the firmware reported a partner on the connector and then its end. While USB or DP is on it
// nothing ever starts (TbtOther). Once that is out again, it counts as empty only if the chip needs a cut: see
// rtpcPortTick(). A connector that is used for USB or DP alone never gets a round.
void rtpcTbtEvent(bool there) {
	__atomic_fetch_add(&g.rtpc.events, 1, __ATOMIC_ACQ_REL);
	if (there) {
		g.rtpc.tbt = TbtThere;
	} else if (g.rtpc.tbt == TbtThere || g.rtpc.tbt == TbtGone) {   // also a second one: first the end of a chain, then the rest
		g.rtpc.goneAt = nowMs();
		g.rtpc.tbt = TbtGone;
		autoArm(kEmptyFor);
	}
}

// ---------------------------------------------------------------------------------------------
// The devices of the chip
// ---------------------------------------------------------------------------------------------

static int32_t watch(IOService *s, const char *name) {
	if (gWatched >= kMaxWatched)
		return -1;
	Watched &w = gW[gWatched];
	s->retain();
	w.s = s;
	strlcpy(w.name, name ? name : "?", sizeof(w.name));
	w.first = w.last = w.lowest = s->getPowerState();
	return (int32_t)gWatched++;
}

static void collect(IORegistryEntry *e, int depth) {
	OSIterator *it = e && depth < 12 ? e->getChildIterator(gIOServicePlane) : nullptr;
	if (!it)
		return;
	while (OSObject *o = it->getNextObject()) {
		IOService *s = OSDynamicCast(IOService, o);
		if (!s)
			continue;
		if (s->metaCast("AppleUSBHostPort")) {
			if (gPorts < kMaxPorts) {
				s->retain();
				gPort[gPorts++] = s;
			} else {
				gTooMany = true;
			}
			continue;
		}
		if (s->metaCast("IOPCIDevice"))
			watch(s, s->getName());
		else if (s->metaCast("AppleThunderboltGenericHAL")) {
			gHal = watch(s, "HAL");
			continue;                                      // the network and the switches hang below it
		} else if (s->metaCast("AppleUSBXHCIAR"))
			gXhc = watch(s, "XHC");
		collect(s, depth + 1);
	}
	it->release();
}

static void allocate();

static void letGo() {
	for (uint32_t i = 0; i < gWatched; i++)
		gW[i].s->release();
	for (uint32_t i = 0; i < gPorts; i++)
		gPort[i]->release();
	gWatched = gPorts = 0;
	gHal = gXhc = -1;
	gRoot = gChip = nullptr;
	gTooMany = false;
}

// NHI -> bridge -> downstream port 0 -> bridge -> upstream port -> bridge -> root port
static IOPCIDevice *above(int levels) {
	IORegistryEntry *e = g.nhiPci;
	for (int i = 0; i < levels && e; i++)
		e = e->getParentEntry(gIOServicePlane);
	return OSDynamicCast(IOPCIDevice, e);
}
static IOPCIDevice *rootPort() { return above(6); }
static IOPCIDevice *chipPort() { return above(4); }

static IOService *nhiDriver() {
	IOService *s = g.ctrl ? reinterpret_cast<IOService *>(g.ctrl)->getProvider() : nullptr;
	return s && s->metaCast("AppleThunderboltNHIType3") ? s : nullptr;
}

// A display on the USB-C connector uses the chip without a Thunderbolt link: its lanes read empty. The graphics side
// knows it. HDMI and the internal panel are other outputs; DP is the USB-C connector on this machine.
enum class Dp { None, Display, Unknown };
static Dp dpOnUsbC() {
	OSDictionary *match = IOService::serviceMatching("AppleIntelFramebuffer");
	OSIterator *it = match ? IOService::getMatchingServices(match) : nullptr;
	OSSafeReleaseNULL(match);
	Dp found = Dp::Unknown;                                // no such output at all: cannot tell
	while (OSObject *o = it ? it->getNextObject() : nullptr) {
		IOService *fb = OSDynamicCast(IOService, o);
		OSData *type = fb ? OSDynamicCast(OSData, fb->getProperty("connector-type")) : nullptr;
		if (!type || type->getLength() < 4) {
			found = Dp::Unknown;                           // one we cannot name might be it
			break;
		}
		uint32_t t = 0;
		memcpy(&t, type->getBytesNoCopy(), sizeof(t));
		if (t != 0x400)                                    // kConnectorType DP; 0x800 HDMI, 0x2 internal
			continue;
		if (found == Dp::Unknown)
			found = Dp::None;
		OSIterator *kids = fb->getChildIterator(gIOServicePlane);
		while (OSObject *k = kids ? kids->getNextObject() : nullptr)
			if (OSDynamicCast(IOService, k) && OSDynamicCast(IOService, k)->metaCast("IODisplayConnect"))
				found = Dp::Display;
		OSSafeReleaseNULL(kids);
		if (found == Dp::Display)
			break;
	}
	OSSafeReleaseNULL(it);
	return found;
}

static bool usbOnPort() {
	for (uint32_t i = 0; i < gPorts; i++) {
		OSIterator *kids = gPort[i]->getChildIterator(gIOServicePlane);
		bool dev = false;
		while (OSObject *k = kids ? kids->getNextObject() : nullptr)
			dev |= OSDynamicCast(IOService, k) && OSDynamicCast(IOService, k)->metaCast("IOUSBHostDevice");
		OSSafeReleaseNULL(kids);
		if (dev)
			return true;
	}
	return false;
}

// Nothing of any protocol on the connector: Thunderbolt, USB, DP, or a plug that says nothing about itself.
// Whatever cannot be read counts as in use. nullptr = empty, else why not.
static const char *portInUse() {
	uint32_t lane[2] {}, plug[2] {};
	if (g.rtpc.tbt != TbtGone)
		return g.rtpc.tbt == TbtThere ? "a Thunderbolt partner is still there" :
		       g.rtpc.tbt == TbtOther ? "USB or DP is or was just on it" : "its last use was not Thunderbolt";
	if (!bridgeIsIdle())
		return "a computer is or was just connected";
	if (icmReadLanes(lane) != kIOReturnSuccess || icmReadPlug(plug) != kIOReturnSuccess)
		return "its registers cannot be read";
	if (!lanesEmpty(lane))
		return "a Thunderbolt lane is in use";
	if (gTooMany || usbOnPort())
		return "a USB device is on it";
	switch (dpOnUsbC()) {
		case Dp::Display: return "a DP display is on it";
		case Dp::Unknown: return "the DP output cannot be judged";
		case Dp::None: break;
	}
	if (!plugAbsent(plug)) {
		static uint32_t said[2];                           // the automatic cut may ask for hours
		if (!g.rtpc.own || memcmp(said, plug, sizeof(said)))
			TBXLOG("rtpc: plug registers %08x %08x are not those of an empty connector", plug[0], plug[1]);
		memcpy(said, plug, sizeof(said));
		return "something is plugged in";
	}
	return nullptr;
}

static void sample() {
	static uint32_t n = 0;
	if (g.rtpc.phase != RtpcComingBack && !gDpCame && !(n++ % 5) && dpOnUsbC() == Dp::Display) {
		gDpCame = true;
		TBXLOG("rtpc: +%llu ms a DP display came, going back", (unsigned long long)(nowMs() - gStart));
	}
	if (g.rtpc.phase != RtpcComingBack && !gTbtCame && g.rtpc.tbt == TbtThere) {
		gTbtCame = true;
		TBXLOG("rtpc: +%llu ms a Thunderbolt partner came, going back", (unsigned long long)(nowMs() - gStart));
	}
	for (uint32_t i = 0; i < gWatched; i++) {
		const uint32_t p = gW[i].s->getPowerState();
		if (p == gW[i].last)
			continue;
		TBXLOG("rtpc: +%llu ms %s power state %u -> %u", (unsigned long long)(nowMs() - gStart), gW[i].name, gW[i].last, p);
		gW[i].last = p;
		if (p < gW[i].lowest)
			gW[i].lowest = p;
	}
}

static bool came() { return gDpCame || gTbtCame || gChanged; }
// Awake again although the power is about to go or gone: hold ends with the wake scan.
static bool woken() { return g.rtpc.phase == RtpcPowerOff && !g.rtpc.hold; }
static bool interrupted() {
	return g.shutdown || g.rtpc.leaving || came() || woken() ||
	       (!g.rtpc.moving && g.powerEpoch != g.rtpc.epoch);   // a system sleep: Apple wakes the NHI itself for it
}

template <typename F>
static bool waitFor(uint32_t ms, F done) {
	for (const uint64_t end = nowMs() + ms;;) {
		sample();
		if (done())
			return true;
		if (g.shutdown || nowMs() >= end)
			return false;
		IOSleep(100);
	}
}

// Right after a plug the registers stay silent for a moment. That is no failure of the round.
template <typename F>
static IOReturn patiently(F read) {
	IOReturn r = read();
	for (int i = 0; i < 4 && r != kIOReturnSuccess && !g.shutdown; i++) {
		IOSleep(500);
		r = read();
	}
	return r;
}

static uint32_t stateOf(int32_t i) { return i < 0 ? ~0U : gW[i].last; }

static bool claim() {
	uint32_t idle = RtpcIdle;
	return __atomic_compare_exchange_n(&g.rtpc.phase, &idle, (uint32_t)RtpcChecking, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

// A system sleep that waits for the end of the round: whoever takes the reference answers it, once.
static void *volatile gSleepRef = nullptr;
static void *takeSleepRef() { return __atomic_exchange_n(&gSleepRef, (void *)nullptr, __ATOMIC_ACQ_REL); }

static void unclaim() {
	letGo();
	__atomic_store_n(&g.rtpc.phase, RtpcIdle, __ATOMIC_SEQ_CST);
	if (void *ref = takeSleepRef())
		acknowledgeSleepWakeNotification(ref);
}

// ---------------------------------------------------------------------------------------------
// One round
// ---------------------------------------------------------------------------------------------

static bool portsTo(uint32_t state, uint32_t ms) {
	bool ok = true;
	for (uint32_t i = 0; i < gPorts; i++) {
		const IOReturn r = g.fn.usbPortForcePower(gPort[i], state, ms);
		TBXLOG("rtpc: +%llu ms USB port %s to state %u -> 0x%x", (unsigned long long)(nowMs() - gStart), gPort[i]->getName(), state, r);
		ok &= r == kIOReturnSuccess;
	}
	return ok;
}

// kGoneWait: 0.1 s in all cuts so far. It stays if something was plugged in a moment ago: the board then powers it itself.
enum class Cut { None, Kept, Done, Lost };                 // None: not tried. Kept: it stayed on although it was told to go
static constexpr uint32_t kAppleTimer = 10000;            // what Apple's idle timer has without us
static constexpr uint32_t kTimerWait = 40000, kGoneWait = 5000, kOffTime = 3000, kLinkWait = 5000, kSettle = 3000;

// Right before the cut. The chip sleeps, so its registers cannot be asked any more, but macOS and the firmware's reports can.
static const char *changedMeanwhile() {
	if (g.rtpc.events != gEvents || g.rtpc.tbt != TbtGone)
		return "a Thunderbolt partner was there meanwhile";
	if (usbOnPort())
		return "a USB device is on it";
	switch (dpOnUsbC()) {
		case Dp::Display: return "a DP display is on it";
		case Dp::Unknown: return "the DP output cannot be judged";
		case Dp::None: break;
	}
	return nullptr;
}

static bool allOff() {
	for (uint32_t i = 0; i < gWatched; i++)
		if (gW[i].last)
			return false;
	return gWatched != 0;
}

// Power on, link up, chip answers with its own ID. Only then may anything be woken. A second try cuts once more.
static bool powerBack() {
	for (int i = 0; i < 2; i++) {
		if (i) {
			TBXLOG("rtpc: +%llu ms once more: power off", (unsigned long long)(nowMs() - gStart));
			powerForce(false);
			waitFor(kOffTime, [] { return false; });
		}
		const int r = powerForce(true);
		TBXLOG("rtpc: +%llu ms power on -> 0x%x", (unsigned long long)(nowMs() - gStart), r);
		if (g.shutdown)
			return false;                                  // the pin is as the firmware expects it, more is not needed
		const bool up = waitFor(kLinkWait, [] { return powerLink(gRoot) == 1; });
		TBXLOG("rtpc: +%llu ms link %s", (unsigned long long)(nowMs() - gStart), up ? "is up" : "does NOT come up");
		if (!up)
			continue;
		waitFor(kSettle, [] { return false; });            // the chip's firmware starts, the board's plug event runs out
		const bool ok = powerLink(gRoot) == 1 && powerChipAnswers(gRoot, gChip, gChipId, gBuses);
		powerLogPort(gRoot, gChip, ok ? "chip answers" : "chip does NOT answer");
		if (ok)
			return true;
	}
	return false;
}

static Cut powerCycle() {
	waitFor(5000, [] { return interrupted() || allOff(); });
	if (interrupted() || !allOff() || g.icmState == IcmState::Ready) {
		TBXLOG("rtpc: not everything is off: the power stays on");
		return Cut::None;
	}
	powerLogPort(gRoot, gChip, "all off");
	if (powerLink(gRoot) != 1) {
		TBXLOG("rtpc: the root port does not show its link: the power stays on");
		return Cut::None;
	}
	if (!g.rtpc.unloaded) {
		TBXLOG("rtpc: the firmware did not confirm that it is unloaded: the power stays on");
		return Cut::None;
	}
	if (const char *why = changedMeanwhile()) {
		TBXLOG("rtpc: %s: the power stays on", why);
		gChanged = true;
		return Cut::None;
	}
	const int r = powerForce(false);
	TBXLOG("rtpc: +%llu ms power off -> 0x%x", (unsigned long long)(nowMs() - gStart), r);
	bool gone = false;
	if (!r) {
		waitFor(kGoneWait, [] { return interrupted() || powerLink(gRoot) == 0; });
		gone = powerLink(gRoot) == 0;
		TBXLOG("rtpc: +%llu ms the chip %s", (unsigned long long)(nowMs() - gStart), gone ? "is gone" : "is still there");
		if (gone)
			waitFor(gOffMs, [] { return interrupted(); });
	}
	if (!powerBack())
		return Cut::Lost;
	return gone ? Cut::Done : Cut::Kept;
}

static void rtpcThread(thread_call_param_t, thread_call_param_t) {
	const uint32_t what = g.rtpc.what, events = gEvents;
	IOService *nhi = nhiDriver();
	uint8_t *savings = nhi ? reinterpret_cast<uint8_t *>(nhi) + kDoPowerSavings : nullptr;   // checked if it is needed
	uint32_t *length = nhi ? reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(nhi) + kTimerLength) : nullptr, apples = 0;
	bool usbDown = false, tbtDown = false, ok = true, lost = false, cut = false, disturbed = false, bad = false, kept = false;
	bool ours = false, tooShort = false;                   // the timer's length is ours, Apple's is in `apples`

	if (what & RtpcUsb) {
		g.rtpc.phase = RtpcUsbDown;
		const bool asked = portsTo(kPortOff, 1000);
		usbDown = asked && waitFor(15000, [] { return interrupted() || (g.rtpc.xhcOff && stateOf(gXhc) == kXhcOff); }) && !interrupted();
		TBXLOG("rtpc: USB-C controller %s", usbDown ? "is off and said so" : "did NOT get there");
		ok &= usbDown;
	}
	// The first half took some seconds: look once more. The USB ports are off by now, but the plug and DP still show.
	if (const char *why = (what & RtpcTbt) && ok && !interrupted() ? portInUse() : nullptr) {
		TBXLOG("rtpc: the connector is no longer empty: %s. Going back", why);
		ok = false;
		disturbed = true;
	}
	if ((what & RtpcTbt) && ok && !interrupted()) {
		g.rtpc.phase = RtpcTbtDown;
		g.rtpc.entering = true;
		if (g.rtpc.lengthKnown && gTimerMs != kAppleTimer) {
			apples = *length;
			*length = gTimerMs * 1000;                     // also for a second go, which Apple starts by itself
			ours = true;
		}
		*savings = 1;
		g.fn.nhiStartPowerSavingsTimer(nhi);               // Apple's own idle timer; it may take a second or third go
		// hold: the ICM was unloaded for this very sleep. Without it the chip must keep its power: nobody would shake
		// hands with the new firmware afterwards, and the connector would be dead until a restart (seen in a test build).
		tbtDown = waitFor(kTimerWait, [] { return interrupted() || (g.rtpc.hold && g.rtpc.nhiOff && stateOf(gHal) == kHalOff); }) && !interrupted();
		TBXLOG("rtpc: Thunderbolt controller %s", tbtDown ? "is off and said so" : "did NOT get there");
		ok &= tbtDown;
	}
	if (ok && (what & RtpcCut)) {
		g.rtpc.phase = RtpcPowerOff;
		const Cut c = powerCycle();
		lost = c == Cut::Lost;
		cut = c == Cut::Done;
		kept = c == Cut::Kept;
		ok = cut && !interrupted();
		if (cut)                                           // now, not at the end: a computer may be back before that
			g.rtpc.dirty = g.rtpc.device = false;
	} else if (ok) {
		g.rtpc.phase = RtpcBothDown;
		waitFor(5000, [] { return interrupted(); });       // the bridges follow on their own
		ok = !interrupted();
	}

	// The way back is taken in every case, also after a system sleep in between. Only a shutdown needs none. And a
	// chip that did not come back: whoever is woken now finds nothing. hold stays, so we keep away from it as well.
	disturbed |= interrupted();
	g.rtpc.phase = RtpcComingBack;
	const uint32_t epoch = g.powerEpoch;                   // a system sleep from here on explains whatever goes wrong
	if (lost) {
		g.rtpc.entering = false;
		*savings = 0;
		if (ours)
			*length = apples;
		g.rtpc.tbt = TbtNone;
		if (!g.shutdown)
			TBXLOG("rtpc: the chip did NOT come back. Its drivers stay asleep: plug nothing in, restart the Mac");
		g.rtpc.stopped = "the chip did not come back, restart the Mac";
		g.rtpc.result = RtpcLost;
		unclaim();
		schedulePublish();
		return;
	}
	if (!g.shutdown && (what & RtpcTbt)) {
		g.rtpc.entering = false;
		*savings = 0;                                      // first: the timer must not start again behind our back
		if (ours)
			*length = apples;
		g.fn.nhiExitPowerSavings(nhi, true);
		const bool up = waitFor(15000, [] { return stateOf(gHal) == kHalOn; });
		rtpcNhiAwake();                                    // also if it is not: from here on the usual checks apply
		TBXLOG("rtpc: Thunderbolt controller %s", up ? "is back" : "did NOT come back");
		bad |= !up;
	}
	if (!g.shutdown && (what & RtpcUsb)) {
		portsTo(kPortOn, 2000);
		const bool up = waitFor(15000, [] { return stateOf(gXhc) != ~0U && stateOf(gXhc) >= kXhcSuspended; });
		TBXLOG("rtpc: USB-C controller %s", up ? "is back" : "did NOT come back");
		bad |= !up;
	}
	if (!g.shutdown && (what & RtpcTbt)) {
		bool ready = waitFor(20000, [] { return g.icmState == IcmState::Ready; });
		if (!ready && !g.shutdown) {                       // no wake scan: ask for it as after a boot without one
			scheduleKick(1);
			ready = waitFor(20000, [] { return g.icmState == IcmState::Ready; });
		}
		TBXLOG("rtpc: ICM %s", ready ? "answers again" : "does NOT answer");
		bad |= !ready;
	}
	if (!g.shutdown && !g.rtpc.leaving) {
		waitFor(3000, [] { return g.rtpc.leaving; });
		for (uint32_t i = 0; i < gWatched; i++)
			if (!g.rtpc.own || gW[i].last < gW[i].first)   // the log has room for some of our own rounds, not for all this
				TBXLOG("rtpc: %s power state before %u, lowest %u, now %u%s", gW[i].name, gW[i].first, gW[i].lowest, gW[i].last,
			       gW[i].last < gW[i].first ? "  <- lower than before" : "");
		uint32_t lane[2] {};
		const IOReturn r = patiently([&] { return icmReadLanes(lane); });
		TBXLOG("rtpc: lanes afterwards %08x %08x (0x%x)", lane[0], lane[1], r);
		bad |= r != kIOReturnSuccess;
		// Also a partner that is gone again by now, as a computer is for a moment when its lanes are switched off and on:
		// it leaves the register as it was before the cut. And a plug that kept the chip powered is no failure of ours.
		uint32_t plug[2] {};
		const bool visited = g.rtpc.events != events || !lanesEmpty(lane) ||
		                     (patiently([&] { return icmReadPlug(plug); }) == kIOReturnSuccess && !plugAbsent(plug));
		disturbed |= visited && !cut;
		bad |= kept && !disturbed;                         // nothing there that could have fed it: the switch does not work
		if (cut && visited) {
			TBXLOG("rtpc: something was plugged in meanwhile: the link controller cannot tell whether the chip started afresh");
		} else if (what & RtpcCut) {
			uint32_t lc = 0;
			const IOReturn e = patiently([&] { return icmReadLc(&lc); });
			const bool same = e != kIOReturnSuccess || (lc == gLcBefore && gLcBefore != kLcFresh);
			TBXLOG("rtpc: link controller %08x before, %08x now (0x%x): the chip %s", gLcBefore, lc, e,
			       e != kIOReturnSuccess ? "does not say" : same ? "kept its state, that was no real power cut" :
			       lc == kLcFresh ? "started afresh" : "has other values than after a start");
			tooShort = same && cut && gOffMs < kOffTime;   // not long enough for it: once more, with the time that is known to do
			bad |= same && cut && !tooShort;
			if (same && cut)
				g.rtpc.dirty = true;
			if (tooShort) {
				g.rtpc.offMs = kOffTime;
				TBXLOG("rtpc: %u ms without power are too short, from now on %u ms again", gOffMs, kOffTime);
			}
		}
	}
	ok &= !bad && !tooShort;
	TBXLOG("rtpc: round %u over: %s. RTPC calls: Thunderbolt off %u on %u, USB-C off %u on %u", what,
	       ok ? "everything as hoped" : "NOT everything worked, see above",
	       g.rtpc.nhiOff, g.rtpc.nhiOn, g.rtpc.xhcOff, g.rtpc.xhcOn);
	g.rtpc.result = ok ? RtpcOk : RtpcTrouble;
	if (g.rtpc.own && ok) {
		g.rtpc.cuts++;
		g.rtpc.misses = 0;
	} else if (g.rtpc.own && epoch == g.powerEpoch && !g.shutdown && !g.rtpc.leaving &&
	           (bad || (!disturbed && ++g.rtpc.misses >= kMisses))) {          // by itself: it would again
		g.rtpc.stopped = "a cut did not work, see the log";
		TBXLOG("rtpc: no more automatic cuts before the next start of the Mac");
	}
	unclaim();
	if (rtpcNeedsCut())                                    // given up because something came, and it is gone already
		autoArm(kEmptyFor);
	schedulePublish();
}

// Every five seconds, and right after every event. A partner that comes in the same moment goes first: hence the exchange.
static bool seen(uint32_t from, uint32_t to) {
	return __atomic_compare_exchange_n(&g.rtpc.tbt, &from, to, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

void rtpcPortTick() {
	const uint32_t tbt = g.rtpc.tbt;
	if (!g.rtpc.on || (tbt != TbtGone && tbt != TbtOther) || g.shutdown || !g.nhiPci || !claim())
		return;
	letGo();
	collect(rootPort(), 0);
	const bool usb = usbOnPort(), dirty = rtpcNeedsCut();
	const Dp dp = dpOnUsbC();
	if (usb || dp == Dp::Display) {
		if (tbt == TbtGone && seen(TbtGone, TbtOther))
			TBXLOG("rtpc: %s uses the connector now: no round while it is there", usb ? "USB" : "DP");
	} else if (tbt == TbtOther && dp == Dp::None && gPorts && !gTooMany) {
		// Out again. The five seconds start anew, and then everything is looked at once more, the plug's registers too.
		if (dirty)
			g.rtpc.goneAt = nowMs();
		if (seen(TbtOther, dirty ? TbtGone : TbtNone) && dirty) {
			TBXLOG("rtpc: USB or DP is out again, the chip still needs its cut");
			autoArm(kEmptyFor);
		}
	}
	unclaim();
}

// debug.tbxrtpc = 8: read what the power switch depends on. Changes nothing, whatever is plugged in.
static IOReturn look() {
	if (!g.rtpc.on || !g.nhiPci || g.shutdown || g.goingDown || g.rtpc.hold)
		return kIOReturnNotReady;
	if (!claim())
		return kIOReturnBusy;
	IOPCIDevice *root = rootPort(), *chip = chipPort();
	if (root && chip)
		powerLook(root, chip);
	letGo();
	unclaim();
	return root && chip ? kIOReturnSuccess : kIOReturnNotFound;
}

// 1 USB-C controller, 2 Thunderbolt controller, 3 both, 7 both and the power cut in between. Returns at once. If it is
// refused, *why says so. own: not asked for by anyone, so it is quiet about refusals and leaves the last result alone.
static IOReturn start(uint32_t what, bool own, const char **why) {
	*why = "the drivers are not ready";
	if (what != RtpcUsb && what != RtpcTbt && what != RtpcAll && what != (RtpcAll | RtpcCut))
		return kIOReturnBadArgument;
	if (!g.rtpc.on || !g.hooksReady || g.goingDown || g.shutdown || g.icmState != IcmState::Ready || !g.nhiPci)
		return kIOReturnNotReady;
	*why = "Apple's drivers are not the known ones";
	if ((what & RtpcUsb) && (!g.fn.usbPortForcePower || !g.rtpc.xhcHook))
		return kIOReturnUnsupported;
	if ((what & RtpcTbt) && (!g.fn.nhiStartPowerSavingsTimer || !g.fn.nhiExitPowerSavings || !g.rtpc.nhiHook || !nhiDriver()))
		return kIOReturnUnsupported;
	*why = "another round or check is running";
	if (!claim())
		return kIOReturnBusy;

	IOReturn ret = kIOReturnSuccess;
	gStart = nowMs();
	g.rtpc.own = own;
	letGo();
	allocate();
	IOPCIDevice *root = rootPort();
	if (root) {
		watch(root, root->getName());
		collect(root, 0);
		gRoot = root;
		gChip = chipPort();
	}
	gEvents = g.rtpc.events;                               // before the look: what comes during it counts
	if ((*why = portInUse())) {
		ret = kIOReturnBusy;
	} else if (!gCall || !root || gHal < 0 || gXhc < 0 || !gPorts || stateOf(gHal) != kHalOn) {
		if (!own)
			TBXLOG("rtpc: devices of the chip: %u found, %u USB ports, HAL %d, XHC %d", gWatched, gPorts, gHal, gXhc);
		*why = "devices of the chip not as expected";
		ret = kIOReturnNotFound;
	} else if (what & RtpcCut) {
		*why = gChip ? powerSwitchUnknown(root) : "the chip's own port is not where it should be";
		gChipId = gChip ? gChip->extendedConfigRead32(kIOPCIConfigVendorID) : 0;
		gBuses = powerBuses(root);
		if (!*why && ((gChipId & 0xffff) != 0x8086 || gChipId == ~0U || !(gBuses & 0xff00) || gBuses == 0xffffff))
			*why = "the chip does not show its ID";
		if (*why) {
			ret = kIOReturnUnsupported;
		} else if (icmReadLc(&gLcBefore) != kIOReturnSuccess) {
			*why = "the link controller does not answer";
			ret = kIOReturnBusy;
		}
	}
	if (ret == kIOReturnSuccess && g.rtpc.leaving) {       // asked last: it may say so while we look
		*why = "the system goes to sleep or shuts down";
		ret = kIOReturnNotReady;
	}
	if (ret != kIOReturnSuccess) {
		if (!own) {
			TBXLOG("rtpc: refused, nothing touched: %s", *why);
			g.rtpc.result = RtpcRefused;
		}
		unclaim();
		return ret;
	}
	g.rtpc.what = what;
	g.rtpc.unloaded = false;
	gTimerMs = g.rtpc.timerMs;
	gOffMs = g.rtpc.offMs;
	g.rtpc.nhiOff = g.rtpc.nhiOn = g.rtpc.xhcOff = g.rtpc.xhcOn = 0;
	g.rtpc.entering = g.rtpc.hold = g.rtpc.moving = false;
	gDpCame = gTbtCame = gChanged = false;
	g.rtpc.epoch = g.powerEpoch;
	g.rtpc.result = RtpcRunning;
	for (uint32_t i = 0; i < gWatched && !own; i++)
		logLine("rtpc: %s power state %u", gW[i].name, gW[i].first);
	TBXLOG("rtpc: round %u starts%s, %u devices watched, %u USB ports. %s", what, own ? " by itself" : "", gWatched,
	       gPorts, what & RtpcCut ? "The chip's power WILL be cut" : "No power is cut");
	TBXLOG("rtpc: idle timer %u ms, %u ms without power", g.rtpc.lengthKnown ? gTimerMs : kAppleTimer, gOffMs);
	thread_call_enter(gCall);
	return kIOReturnSuccess;
}

// Under the claim: the round that runs keeps its times, and nobody waits for it here.
static IOReturn setTime(volatile uint32_t &time, uint32_t ms, uint32_t most) {
	if (ms < 500 || ms > most)
		return kIOReturnBadArgument;
	if (!claim())
		return kIOReturnBusy;
	time = ms;
	unclaim();
	return kIOReturnSuccess;
}
IOReturn rtpcSetTimer(uint32_t ms) {
	return g.rtpc.lengthKnown ? setTime(g.rtpc.timerMs, ms, kAppleTimer) : kIOReturnUnsupported;
}
IOReturn rtpcSetOff(uint32_t ms) {
	return setTime(g.rtpc.offMs, ms, 5000);
}

// debug.tbxrtpc
IOReturn rtpcTrial(uint32_t what) {
	const char *why = nullptr;
	return what == RtpcLook ? look() : start(what, false, &why);
}

// ---------------------------------------------------------------------------------------------
// The cut by itself (on with -tbxrtpc; -tbxnoautocut or debug.tbxautocut = 0: off)
//
// A computer whose path the firmware set up leaves the chip "dirty": an X5 after a Linux computer comes up on lane 2 only.
// A device does the same the other way round (2027-01-01): after an X5 a Linux computer, which comes in on HopID 8 as the X5
// did, gets a link and a path, it hears us, and we hear nothing (2 of 2; fine after a cut; Windows comes in on 15). Few need
// that and it costs 15 s after every device, so it is off unless asked for (debug.tbxcutdevice). What was there is noted all
// the same: it may be asked for when the device is in, or out again. Once the connector is empty, the chip gets one cut.
// Something that is plugged in sooner runs as it would without this (a disk perhaps on one lane); the chip stays dirty and
// gets its cut when that is gone. The same for USB and DP: never while it is there. A system sleep with nothing plugged in resets the chip as well: seen at its register.
// Everything that refuses a round on request refuses this one. A cut that fails by itself is the last one.
// ---------------------------------------------------------------------------------------------

static void autoThread(thread_call_param_t, thread_call_param_t) {
	static uint32_t asked = 0;
	static uint64_t askedFor = 0;
	Rtpc &r = g.rtpc;
	if (!r.automatic || !rtpcNeedsCut() || r.stopped || g.shutdown || r.tbt != TbtGone) {
		r.waits = nullptr;                                 // the next partner that leaves asks again
		return;
	}
	const uint64_t since = nowMs() - r.goneAt;
	if (since < kEmptyFor) {
		autoArm((uint32_t)(kEmptyFor - since));
		return;
	}
	if (askedFor != r.goneAt)
		asked = 0;
	askedFor = r.goneAt;
	const char *why = nullptr;
	const IOReturn e = start(RtpcAll | RtpcCut, true, &why);
	if (e == kIOReturnSuccess) {
		r.waits = nullptr;
		return;
	}
	if (e == kIOReturnUnsupported) {                       // another board or another macOS: that does not change
		r.stopped = why;
		TBXLOG("rtpc: no automatic cuts: %s", why);
		schedulePublish();
		return;
	}
	if (r.waits != why) {
		TBXLOG("rtpc: the automatic cut waits: %s", why);
		r.waits = why;
	}
	autoArm(++asked < kAskSoonTimes ? kAskSoon : kAskLater);
}

static void allocate() {
	if (!gAuto)
		gAuto = thread_call_allocate(autoThread, nullptr);
	if (!gCall)
		gCall = thread_call_allocate(rtpcThread, nullptr);
}

static void autoArm(uint32_t ms) {
	if (!g.rtpc.on || !g.rtpc.automatic || !rtpcNeedsCut())
		return;
	allocate();
	if (!gAuto)
		return;
	uint64_t deadline;
	clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
	thread_call_enter_delayed(gAuto, deadline);
}

bool rtpcNeedsCut() {
	return g.rtpc.dirty || (g.rtpc.devices && g.rtpc.device);
}

void rtpcDeviceSeen() {
	g.rtpc.device = g.rtpc.on && g.bridge;                 // it matters to a computer's network only
}

IOReturn rtpcSetDevices(bool on) {
	if (on && !(g.rtpc.on && g.bridge))
		return kIOReturnUnsupported;
	g.rtpc.devices = on;
	TBXLOG("rtpc: and after a Thunderbolt device: %s", on ? "on" : "off");
	if (g.rtpc.tbt == TbtGone)                             // out already
		autoArm(1);
	return kIOReturnSuccess;
}

void rtpcPathApproved() {
	if (!g.rtpc.on)
		return;
	g.rtpc.dirty = true;
	if (g.rtpc.tbt == TbtGone)                             // pulled while the firmware was at it: nobody else would ask
		autoArm(kEmptyFor);
}

void rtpcChipSeen(uint32_t lc) {
	if (lc == kLcFresh)                                    // no partner since it started: nothing to clean up
		g.rtpc.dirty = g.rtpc.device = false;
}

void rtpcSetAutomatic(bool on) {
	g.rtpc.automatic = on;
	TBXLOG("rtpc: power cut by itself after a computer: %s", on ? "on" : "off");
	autoArm(1);
}

// The system says early that it is about to sleep, restart or switch off. No round starts then, one that runs goes straight
// back (power on first, then the drivers), and the system waits for it: a sleep by the reference it gave us, a restart and a
// power-off by this call itself, which comes before any driver is told.
static constexpr uint32_t kBackWithin = 20000;

static IOReturn systemMessage(void *, void *, UInt32 type, IOService *, void *arg, vm_size_t) {
	switch (type) {
		case kIOMessageSystemWillSleep: {
			auto note = static_cast<IOPowerStateChangeNotification *>(arg);
			g.rtpc.leaving = true;
			if (note) {
				note->returnValue = 0;
				__atomic_store_n(&gSleepRef, note->powerRef, __ATOMIC_SEQ_CST);
				if (g.rtpc.phase != RtpcIdle)
					note->returnValue = kBackWithin * 1000UL;
				else
					takeSleepRef();
			}
			logLine("rtpc: the system goes to sleep%s", note && note->returnValue ? ", it waits for the round" : "");
			return kIOReturnSuccess;
		}
		case kIOMessageSystemWillPowerOff:
		case kIOMessageSystemWillRestart:
			g.rtpc.leaving = true;
			for (uint32_t t = 0; g.rtpc.phase != RtpcIdle && t < kBackWithin; t += 100)
				IOSleep(100);
			return kIOReturnSuccess;
		case kIOMessageSystemWillNotSleep:
		case kIOMessageSystemWillPowerOn:
		case kIOMessageSystemHasPoweredOn:
			g.rtpc.leaving = false;
			return kIOReturnSuccess;
		default:
			return kIOReturnUnsupported;
	}
}

// Without these messages nothing is done by itself.
bool rtpcListen() {
	static IONotifier *notifier = nullptr;
	allocate();
	if (!notifier)
		notifier = registerPrioritySleepWakeInterest(systemMessage, nullptr, nullptr);
	return notifier && gAuto && gCall;
}

const char *rtpcAutoState() {
	const Rtpc &r = g.rtpc;
	return !r.automatic ? "off" : r.stopped ? "stopped" : r.phase > RtpcChecking && r.own ? "running" :
	       !rtpcNeedsCut() ? "nothing to do" : r.tbt == TbtThere ? "when the connector is empty" :
	       r.tbt == TbtOther ? "when USB or DP is out" : r.tbt == TbtNone ? "after the next Thunderbolt device" : r.waits ? "waiting" : "soon";
}

} // namespace tbx
