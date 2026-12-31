//
//  MyWatch.cpp - the smallest useful Lilu plugin: it watches one function of an Apple driver and
//  changes nothing. A starting point for your own kext, see docs/METHOD.md, section 4.
//
//  It counts the control packets IOThunderboltFamily builds and publishes the number every 5 s:
//      ioreg -lw0 -r -d 1 -c IOThunderboltController | grep MyWatch
//
//  Replace for another driver: bundle id, path, the two symbols and the two function types. Take the
//  types from the disassembly: a wrong argument or return type is a kernel panic or a silent error.
//
#include <Headers/plugin_start.hpp>
#include <Headers/kern_api.hpp>
#include <Headers/kern_util.hpp>
#include <Headers/kern_version.hpp>
#include <IOKit/IOService.h>
#include <kern/thread_call.h>
#include <kern/clock.h>

static const char *path[] {"/System/Library/Extensions/IOThunderboltFamily.kext/Contents/MacOS/IOThunderboltFamily"};
static KernelPatcher::KextInfo target {
	"com.apple.iokit.IOThunderboltFamily", path, arrsize(path), {true}, {}, KernelPatcher::KextInfo::Unloaded};

static mach_vm_address_t orgPoweredStart, orgCheckPacket;   // Apple's code, filled in by Lilu
static IOService *controller;
static volatile SInt32 packets;
static thread_call_t timer;

// Publishing allocates memory, so it is done here and not in the hook.
static void publish(void *, void *) {
	controller->setProperty("MyWatch Packets", static_cast<uint32_t>(packets), 32);
	uint64_t next;
	clock_interval_to_deadline(5, kSecondScale, &next);
	thread_call_enter_delayed(timer, next);
}

// IOThunderboltControlPath::checkPacketUnderSizeLimit(cmd, tx): every control packet, just before it is queued
static bool wrapCheckPacket(void *controlPath, void *cmd, void *tx) {
	OSIncrementAtomic(&packets);
	return FunctionCast(wrapCheckPacket, orgCheckPacket)(controlPath, cmd, tx);
}

// IOThunderboltController::poweredStart(): the first moment the controller is of use
static IOReturn wrapPoweredStart(IOService *that) {
	IOReturn r = FunctionCast(wrapPoweredStart, orgPoweredStart)(that);
	if (!controller && timer) {
		that->retain();
		controller = that;
		thread_call_enter(timer);
	}
	return r;
}

static void onLoaded(void *, KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size) {
	if (index != target.loadIndex)
		return;
	timer = thread_call_allocate(publish, nullptr);
	KernelPatcher::RouteRequest hooks[] {
		{"__ZN23IOThunderboltController12poweredStartEv", wrapPoweredStart, orgPoweredStart},
		{"__ZN24IOThunderboltControlPath25checkPacketUnderSizeLimitEP26IOThunderboltConfigCommandP28IOThunderboltTransmitCommand",
			wrapCheckPacket, orgCheckPacket},
	};
	// A symbol is missing: say so and let macOS run as if the kext were not there.
	if (!patcher.routeMultiple(index, hooks, arrsize(hooks), address, size)) {
		SYSLOG("watch", "hooks not installed, error %d", static_cast<int>(patcher.getError()));
		patcher.clearError();
		return;
	}
	SYSLOG("watch", "watching");
}

static void pluginStart() {
	lilu.onKextLoadForce(&target, 1, onLoaded);
}

static const char *argOff[] {"-mywatchoff"};
static const char *argDebug[] {"-mywatchdbg"};
static const char *argBeta[] {"-mywatchbeta"};

PluginConfiguration ADDPR(config) {
	xStringify(PRODUCT_NAME),
	parseModuleVersion(xStringify(MODULE_VERSION)),
	LiluAPI::AllowNormal,                                    // not in Safe Mode: Shift at boot is the way out
	argOff, arrsize(argOff),
	argDebug, arrsize(argDebug),
	argBeta, arrsize(argBeta),
	KernelVersion::Sonoma, KernelVersion::Tahoe,             // only what you have checked
	pluginStart
};
