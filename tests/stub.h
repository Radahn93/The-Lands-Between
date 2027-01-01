// User-space stand-ins for the few kernel / IOKit / Lilu pieces that tbx_xlate.cpp and tbx_icm.cpp use.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <unistd.h>
#include <functional>
#include <vector>
#include <string>

typedef int IOReturn; typedef unsigned long long mach_vm_address_t; typedef int boolean_t;
typedef size_t IOByteCount; typedef uint32_t UInt32;
enum : int { kIOReturnSuccess = 0, kIOReturnError = (int)0xe00002bc, kIOReturnNoDevice = (int)0xe00002c0,
	kIOReturnBadArgument = (int)0xe00002c2, kIOReturnIOError = (int)0xe00002ca, kIOReturnTimeout = (int)0xe00002d6,
	kIOReturnOffline = (int)0xe00002d7, kIOReturnNotReady = (int)0xe00002d8, kIOReturnNotFound = (int)0xe00002f0, kIOReturnBusy = (int)0xe00002d5, kIOReturnUnsupported = (int)0xe00002c7, kIOReturnNoMemory = (int)0xe00002bd, kIOReturnAborted = (int)0xe00002eb, kIOReturnNotResponding = (int)0xe00002ed };
enum { kIODirectionIn = 1, kIOMapInhibitCache = 1, kIOMapReadOnly = 0x1000, kIOPCIConfigVendorID = 0, kIOPCIConfigDeviceID = 2,
	kIOPCIConfigBaseAddress0 = 0x10, kMillisecondScale = 1000000 };

extern uint64_t gNow;                       // fake clock, ns
extern std::function<void()> gOnSleep;      // the fake firmware runs whenever the code sleeps
extern uint16_t gVendor, gDevice;
extern uint8_t gBar[0x40000];
extern std::vector<std::string> gLogLines;
inline uint64_t fake_mat() { return gNow; }
#define mach_absolute_time fake_mat
inline void absolutetime_to_nanoseconds(uint64_t a, uint64_t *n) { *n = a; }
inline void nanoseconds_to_absolutetime(uint64_t n, uint64_t *a) { *a = n; }
inline void clock_interval_to_deadline(uint32_t v, uint32_t s, uint64_t *d) { *d = gNow + (uint64_t)v * s; }
inline void IOSleep(unsigned ms) { gNow += (uint64_t)ms * 1000000; if (gOnSleep) gOnSleep(); }
extern std::function<void()> gOnDelay;      // same for a busy wait
inline void IODelay(unsigned us) { gNow += (uint64_t)us * 1000; if (gOnDelay) gOnDelay(); }
inline void *IOMallocZero(size_t n) { return calloc(1, n); }
extern std::vector<std::string> gLogLines;
inline void fakeSyslog(const char *f, ...) { char b[256]; va_list a; va_start(a, f); vsnprintf(b, sizeof(b), f, a); va_end(a); gLogLines.push_back(b); }
#define SYSLOG(m, f, ...) fakeSyslog(f, ##__VA_ARGS__)

struct Lock { int held; };
typedef Lock IOSimpleLock; typedef Lock IOLock;
[[noreturn]] inline void hang(const char *w) { printf("HANG (%s) ", w); fflush(stdout); _exit(3); }
inline Lock *IOSimpleLockAlloc() { return (Lock *)calloc(1, sizeof(Lock)); }
inline Lock *IOLockAlloc() { return IOSimpleLockAlloc(); }
inline void IOSimpleLockLock(Lock *l) { if (l->held) hang("spinlock"); l->held = 1; }
inline void IOSimpleLockUnlock(Lock *l) { if (!l->held) hang("unlock"); l->held = 0; }
inline void IOLockLock(Lock *l) { if (l->held) hang("waits forever for a lock"); l->held = 1; }
inline boolean_t IOLockTryLock(Lock *l) { if (l->held) return 0; l->held = 1; return 1; }
inline void IOLockUnlock(Lock *l) { IOSimpleLockUnlock(l); }

typedef unsigned long vm_size_t;
struct IOService; struct IONotifier {};
struct IOPowerStateChangeNotification { void *powerRef; unsigned long returnValue, stateNumber, stateFlags; };
enum : uint32_t { kIOMessageSystemWillPowerOff = 0xe0000250, kIOMessageSystemWillSleep = 0xe0000280, kIOMessageSystemWillNotSleep = 0xe0000290,
	kIOMessageSystemHasPoweredOn = 0xe0000300, kIOMessageSystemWillRestart = 0xe0000310, kIOMessageSystemWillPowerOn = 0xe0000320 };
typedef IOReturn (*IOServiceInterestHandler)(void *, void *, UInt32, IOService *, void *, vm_size_t);
inline IOServiceInterestHandler gSystem; inline std::vector<std::pair<void *, uint64_t>> gAcks;
inline IONotifier *registerPrioritySleepWakeInterest(IOServiceInterestHandler h, void *, void * = nullptr) { static IONotifier n; gSystem = h; return &n; }
inline IOReturn acknowledgeSleepWakeNotification(void *ref) { gAcks.push_back({ref, gNow}); return kIOReturnSuccess; }
typedef void *thread_call_param_t; typedef void (*thread_call_func_t)(void *, void *);
struct ThreadCall { thread_call_func_t fn; bool pending; uint64_t at = 0; }; typedef ThreadCall *thread_call_t;
inline std::vector<thread_call_t> gCalls;
inline thread_call_t thread_call_allocate(thread_call_func_t f, void *) { gCalls.push_back(new ThreadCall {f, false}); return gCalls.back(); }
inline bool thread_call_enter(thread_call_t c) { c->pending = true; c->at = gNow; return true; }
inline bool thread_call_enter_delayed(thread_call_t c, uint64_t at) { c->pending = true; c->at = at; return true; }

struct OSMetaClass {};
struct OSObject { int refs = 0; virtual ~OSObject() {} virtual void retain() { refs++; } virtual void release() { refs--; } };
#define OSDynamicCast(T, o) dynamic_cast<T *>(o)
#define OSSafeReleaseNULL(p) do { p = nullptr; } while (0)
struct OSMetaClassBase { static OSObject *safeMetaCast(const void *o, const OSMetaClass *) { return (OSObject *)o; } };
struct OSNumber : OSObject { uint64_t v = 0; static inline int alive = 0; static OSNumber *withNumber(unsigned long long n, int) { auto *o = new OSNumber; o->v = n; alive++; return o; } void release() override { alive--; } };
struct OSString : OSObject { static OSString *withCString(const char *) { return nullptr; } };
struct OSData : OSObject { std::vector<uint8_t> b; static OSData *withBytes(const void *, size_t) { return nullptr; } unsigned getLength() { return (unsigned)b.size(); } const void *getBytesNoCopy() { return b.data(); } };
struct OSArray : OSObject { static OSArray *withCapacity(int) { return nullptr; } void setObject(OSObject *) {} };
struct OSDictionary : OSObject { static OSDictionary *withCapacity(int) { return nullptr; } void setObject(const char *, OSObject *) {} };
struct OSIterator : OSObject { std::vector<OSObject *> all; size_t at = 0; OSObject *getNextObject() { return at < all.size() ? all[at++] : nullptr; } };
struct IOMemoryMap;
extern uint8_t gPads[0x1000]; extern std::vector<uint64_t> gPhys;          // GPIO registers, and which pages were mapped
struct IOMemoryDescriptor : OSObject {
	static IOMemoryDescriptor *withPhysicalAddress(uint64_t a, size_t, int) { gPhys.push_back(a); return new IOMemoryDescriptor; }
	IOMemoryMap *map(int);
};
struct IOBufferMemoryDescriptor : IOMemoryDescriptor {
	uint8_t b[256] {};
	static IOBufferMemoryDescriptor *withCapacity(size_t, int) { return new IOBufferMemoryDescriptor; }
	size_t getCapacity() { return sizeof(b); } void *getBytesNoCopy() { return b; }
};
struct IOMemoryMap : OSObject { uint8_t *base = gBar; uint64_t getLength() { return sizeof(gBar); } uint64_t getVirtualAddress() { return (uint64_t)base; } };
inline IOMemoryMap *IOMemoryDescriptor::map(int) { auto *m = new IOMemoryMap; m->base = gPads; return m; }
struct IORegistryPlane {}; inline const IORegistryPlane *gIOServicePlane = nullptr;
struct IORegistryEntry : OSObject {
	IORegistryEntry *parentEntry = nullptr;
	IORegistryEntry *getParentEntry(const IORegistryPlane *) { return parentEntry; }
	std::vector<IORegistryEntry *> kids; const char *label = "?"; const char *getName() { return label; }
	OSIterator *getChildIterator(const IORegistryPlane *) { if (kids.empty()) return nullptr; auto *i = new OSIterator; for (auto *k : kids) i->all.push_back(k); return i; }
};
struct IOService : IORegistryEntry {
	std::vector<std::string> isA; void *metaCast(const char *c) { for (auto &n : isA) if (n == c) return this; return nullptr; }
	uint32_t power = 2; uint32_t getPowerState() { return power; }
	IOService *provider = nullptr; IOService *getProvider() { return provider; }
	static OSDictionary *serviceMatching(const char *) { static OSDictionary d; return &d; }
	static IOService *copyMatchingService(OSDictionary *) { return nullptr; }
	OSObject *prop = nullptr; OSObject *getProperty(const char *) { return prop; }   // connector-type is the only one asked for
	static OSIterator *getMatchingServices(OSDictionary *) { extern std::vector<IOService *> gFramebuffers; auto *i = new OSIterator; for (auto *f : gFramebuffers) i->all.push_back(f); return i; }
	void setProperty(const char *, OSObject *) {}
};
struct IOPCIDevice : IOService {
	uint16_t vendorId = 0, deviceId = 0;
	std::function<uint32_t(size_t)> onExtRead32;
	std::function<void(size_t, uint32_t)> onExtWrite32;
	std::function<uint32_t(uint32_t, IOByteCount *)> onFindCap;
	uint16_t configRead16(int r) {
		if (vendorId || deviceId) return r == kIOPCIConfigVendorID ? vendorId : deviceId;
		return r == kIOPCIConfigVendorID ? gVendor : gDevice;
	}
	uint8_t getDeviceNumber() { return 0; }
	IOMemoryMap *mapDeviceMemoryWithRegister(int, int) { return new IOMemoryMap; }
	uint32_t extendedConfigRead32(IOByteCount off) { return onExtRead32 ? onExtRead32(off) : 0xffffffffu; }
	void extendedConfigWrite32(IOByteCount off, uint32_t v) { if (onExtWrite32) onExtWrite32(off, v); }
	virtual uint32_t extendedFindPCICapability(uint32_t id, IOByteCount *off = 0) {
		return onFindCap ? onFindCap(id, off) : 0u;
	}
};

