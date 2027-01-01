//
//  tbx_power.cpp - the chip's power, away and back (0.4.0, only with -tbxrtpc; used by tbx_rtpc.cpp)
//
//  Made for the firmware of the NUC8i5BEK and tested on nothing else. Where the firmware's methods, its settings or the
//  power pin are not as they are there, powerSwitchUnknown() says so and nothing is touched.
//
//  The board keeps this chip off while nothing is plugged in. Under macOS an SSDT (RP05.PINI) forces it on at boot with
//  \_SB.TBFP(1, 1) and then waits for the root port's link. TBFP(0, 1) takes that away again; both only write one bit of
//  one GPIO pad, whose number and polarity the firmware keeps in \FPG0 and \FP0L.
//
//  Facts it rests on:
//  - macOS saves the configuration of every PCI device when it goes to state 0 and writes it back on the way up, in a
//    round as in a system sleep (IOPCIBridge::saveDeviceState / _restoreDeviceState), with the bridges' plug interrupts
//    off in between. But it takes a chip without a link for gone: so the link has to be up, and the chip has to answer,
//    BEFORE anything is woken. If it does not, nothing is woken: a driver that sleeps does not read a dead chip.
//  - After a system sleep the firmware tells the chip "OS up" (\_GPE.TINI). A chip that waits for this reads as absent.
//  - The firmware's own plug event (GPE 6F) may run when the chip goes or comes; it needs up to 1.3 s. Hence kSettle.
//

#include "tbx.hpp"
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/pci/IOPCIDevice.h>

namespace tbx {

// Offsets in the root port (8086:9dbc): PCI Express capability 0x40, power management capability 0xa0.
static constexpr uint32_t kCapExpress = 0x40, kCapPower = 0xa0, kBuses = 0x18;
static constexpr uint64_t kPadLow = 0xfd000000ULL, kPadHigh = 0xfe000000ULL;        // the PCH's private registers
static constexpr uint32_t kRootPortNumber = 5;

// The firmware is asked through ACPICA itself, as it sits in AppleACPIPlatform. IOACPIPlatformDevice::evaluateObject()
// refuses every name of more than four characters (validateObject() does not), and everything needed here lies in \,
// \_SB and \_GPE, not below the root port. 0 = done, a small positive number = ACPICA's status, negative = ours.
static constexpr int kAcpiUnknown = -1, kAcpiNoNumber = -2;

static int ask(const char *path, const uint32_t *arg, uint32_t args, uint32_t *v) {
	AcpiObject in[4] {}, out[2] {};
	if (!g.fn.acpiEvaluate || args > sizeof(in) / sizeof(in[0]))
		return kAcpiUnknown;
	for (uint32_t i = 0; i < args; i++) {
		in[i].type = AcpiObject::Integer;
		in[i].value = arg[i];
	}
	AcpiList list {args, 0, in};
	AcpiBuffer result {sizeof(out), out};
	const int r = g.fn.acpiEvaluate(nullptr, path, args ? &list : nullptr, v ? &result : nullptr);
	if (r || !v)
		return r;
	if (out[0].type != AcpiObject::Integer || out[0].value > 0xffffffffULL)
		return kAcpiNoNumber;
	*v = (uint32_t)out[0].value;
	return 0;
}

static bool number(const char *path, uint32_t &v) { return !ask(path, nullptr, 0, &v); }

template <uint32_t N>
static bool number(const char *path, uint32_t &v, const uint32_t (&arg)[N]) { return !ask(path, arg, N, &v); }

template <uint32_t N>
static int run(const char *path, const uint32_t (&arg)[N]) { return ask(path, arg, N, nullptr); }

static bool exists(const char *path) {
	void *h = nullptr;
	return !g.fn.acpiGetHandle(nullptr, path, &h) && h;
}

// One register of a GPIO pad. Only the PCH's own range, whatever the firmware's tables say.
static bool padRead(uint64_t addr, uint32_t &v) {
	if (addr < kPadLow || addr >= kPadHigh || (addr & 3))
		return false;
	IOMemoryDescriptor *d = IOMemoryDescriptor::withPhysicalAddress(addr & ~0xfffULL, 0x1000, kIODirectionIn);
	IOMemoryMap *m = d ? d->map(kIOMapInhibitCache | kIOMapReadOnly) : nullptr;
	if (m)
		v = *reinterpret_cast<volatile uint32_t *>(m->getVirtualAddress() + (addr & 0xfff));
	const bool ok = m && v != ~0U;
	if (m)
		m->release();
	if (d)
		d->release();
	return ok;
}

struct Pad { uint32_t pin {0}, conf {0}, group {0}, index {0}; bool ok {false}; };

static Pad padOf(uint32_t pin) {
	Pad p;
	uint32_t base = 0;
	p.pin = pin;
	p.group = (pin >> 16) & 0xff;
	p.index = pin & 0xffff;
	p.ok = pin && p.index < 0x200 && number("\\_SB.GADR", base, {p.group, 2}) && padRead((uint64_t)base + p.index * 0x10, p.conf);
	return p;
}

// Can the switch be used, and is it what it is taken for? nullptr = yes, else why not. Reads only.
const char *powerSwitchUnknown(IOPCIDevice *root) {
	uint32_t on = 0, port = 0, type = 0, pin = 0, level = 0, now = 0;
	if (!g.fn.acpiEvaluate || !g.fn.acpiGetHandle)
		return "Apple's ACPI driver is not the known one";
	if (!exists("\\_SB.TBFP") || !exists("\\_GPE.TINI"))
		return "the firmware has no such method";
	if (!number("\\TBTS", on) || !number("\\RPS0", port) || !number("\\RPT0", type) ||
	    !number("\\FPG0", pin) || !number("\\FP0L", level))
		return "the firmware's settings cannot be read";
	if (on != 1 || port != kRootPortNumber || type != 1)
		return "the firmware's settings are for another port";
	const Pad pad = padOf(pin);
	if (!pad.ok || level > 1 || (pad.conf & 0x1d00))             // bits 10-12 pad mode 0 = GPIO, bit 8 = output off
		return "the power pin is not an output";
	if (!number("\\_SB.GGOV", now, {pin}) || now != level)
		return "the power is not forced on now";
	if ((root->extendedConfigRead32(kCapExpress) & 0xff) != 0x10 || (root->extendedConfigRead32(kCapPower) & 0xff) != 1)
		return "the root port is not the known one";
	if (powerLink(root) != 1)
		return "the root port has no link";
	return nullptr;
}

// 1 the chip's link is up, 0 it is down, -1 the root port does not say
int powerLink(IOPCIDevice *root) {
	const uint32_t v = root->extendedConfigRead32(kCapExpress + 0x10);
	return v == ~0U ? -1 : (v >> 29) & 1;
}

int powerForce(bool on) {
	return run("\\_SB.TBFP", {on ? 1U : 0U, 1U});
}

uint32_t powerBuses(IOPCIDevice *root) {
	return root->extendedConfigRead32(kBuses) & 0xffffff;
}

// The link is up: does the chip answer as before? The root port still sleeps for macOS, but it has to pass the question on.
bool powerChipAnswers(IOPCIDevice *root, IOPCIDevice *chip, uint32_t id, uint32_t buses) {
	const auto wait = [&](uint32_t ms) {
		for (uint32_t t = 0;; t += 50) {
			if (chip->extendedConfigRead32(kIOPCIConfigVendorID) == id)
				return true;
			if (t >= ms || g.shutdown)
				return false;
			IOSleep(50);
		}
	};
	const uint32_t pm = root->extendedConfigRead32(kCapPower + 4);
	if (pm != ~0U && (pm & 3)) {                                // D3hot; bit 15 would clear a status if written back
		root->extendedConfigWrite32(kCapPower + 4, pm & ~0x8003U);
		IOSleep(20);
	}
	const uint32_t was = root->extendedConfigRead32(kBuses);
	if ((was & 0xffffff) != buses)
		root->extendedConfigWrite32(kBuses, (was & 0xff000000U) | buses);
	if (wait(2000))
		return true;
	const int r = run("\\_GPE.TINI", {0U, kRootPortNumber, 1U, 0U});
	TBXLOG("rtpc: the chip reads %08x, told it that the system is up -> 0x%x", (unsigned)chip->extendedConfigRead32(kIOPCIConfigVendorID), r);
	return wait(5000);
}

void powerLogPort(IOPCIDevice *root, IOPCIDevice *chip, const char *when) {
	TBXLOG("rtpc: %s: root port link %08x slot %08x power %08x buses %06x, chip %08x", when,
	       (unsigned)root->extendedConfigRead32(kCapExpress + 0x10), (unsigned)root->extendedConfigRead32(kCapExpress + 0x18),
	       (unsigned)root->extendedConfigRead32(kCapPower + 4), (unsigned)powerBuses(root),
	       (unsigned)chip->extendedConfigRead32(kIOPCIConfigVendorID));
}

// Everything the trial depends on, for the log. Reads only.
void powerLook(IOPCIDevice *root, IOPCIDevice *chip) {
	static const char *const names[] {"TBTS", "RPS0", "RPT0", "RPN0", "CGST", "SOHP", "NOHP", "TWIN", "GP5F", "TRWA", "RTBT", "RTBC", "FP0L"};
	const char *why = powerSwitchUnknown(root);
	TBXLOG("rtpc: look: power switch %s%s", why ? "NOT usable: " : "usable", why ? why : "");
	for (const char *n : names) {
		char path[8] {'\\'};
		uint32_t v = 0;
		strlcpy(path + 1, n, sizeof(path) - 1);
		const int r = ask(path, nullptr, 0, &v);
		if (!r)
			TBXLOG("rtpc: look: %s = %u", n, v);
		else
			TBXLOG("rtpc: look: %s cannot be read (%d)", n, r);
	}
	static const char *const pins[] {"\\FPG0", "\\CPG0"};
	for (const char *n : pins) {
		uint32_t pin = 0, base = 0, sts = 0, en = 0;
		if (const int r = ask(n, nullptr, 0, &pin)) {
			TBXLOG("rtpc: look: %s cannot be read (%d)", n + 1, r);
			continue;
		}
		const Pad p = padOf(pin);
		const uint32_t bit = p.index & 31, reg = (p.index >> 5) * 4;
		const bool gpe = p.ok && number("\\_SB.GADR", base, {p.group, 5}) && padRead((uint64_t)base + reg, sts) && padRead((uint64_t)base + reg + 0x20, en);
		TBXLOG("rtpc: look: %s = %08x, pad %08x%s, event %s seen %u wanted %u", n + 1, pin, p.conf, p.ok ? "" : " (not read)",
		       gpe ? "registers" : "registers not read,", (sts >> bit) & 1, (en >> bit) & 1);
	}
	powerLogPort(root, chip, "look");
}

} // namespace tbx
