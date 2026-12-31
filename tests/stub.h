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
enum : int { kIOReturnSuccess = 0, kIOReturnError = (int)0xe00002bc, kIOReturnNoDevice = (int)0xe00002c0,
	kIOReturnBadArgument = (int)0xe00002c2, kIOReturnIOError = (int)0xe00002ca, kIOReturnTimeout = (int)0xe00002d6,
	kIOReturnOffline = (int)0xe00002d7, kIOReturnNotReady = (int)0xe00002d8, kIOReturnAborted = (int)0xe00002eb, kIOReturnNotResponding = (int)0xe00002ed };
enum { kIODirectionIn = 1, kIOMapInhibitCache = 1, kIOPCIConfigVendorID = 0, kIOPCIConfigDeviceID = 2,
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
inline void *IOMallocZero(size_t n) { return calloc(1, n); }
#define SYSLOG(m, f, ...) do {} while (0)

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

typedef void *thread_call_param_t; typedef void (*thread_call_func_t)(void *, void *);
struct ThreadCall { thread_call_func_t fn; bool pending; }; typedef ThreadCall *thread_call_t;
inline std::vector<thread_call_t> gCalls;
inline thread_call_t thread_call_allocate(thread_call_func_t f, void *) { gCalls.push_back(new ThreadCall {f, false}); return gCalls.back(); }
inline bool thread_call_enter(thread_call_t c) { c->pending = true; return true; }
inline bool thread_call_enter_delayed(thread_call_t c, uint64_t) { c->pending = true; return true; }

struct OSMetaClass {};
struct OSObject { virtual ~OSObject() {} virtual void release() {} };
#define OSDynamicCast(T, o) dynamic_cast<T *>(o)
#define OSSafeReleaseNULL(p) do { p = nullptr; } while (0)
struct OSMetaClassBase { static OSObject *safeMetaCast(const void *o, const OSMetaClass *) { return (OSObject *)o; } };
struct OSNumber : OSObject { static OSNumber *withNumber(uint64_t, int) { return nullptr; } };
struct OSString : OSObject { static OSString *withCString(const char *) { return nullptr; } };
struct OSData : OSObject { static OSData *withBytes(const void *, size_t) { return nullptr; } };
struct OSArray : OSObject { static OSArray *withCapacity(int) { return nullptr; } void setObject(OSObject *) {} };
struct OSDictionary : OSObject { static OSDictionary *withCapacity(int) { return nullptr; } void setObject(const char *, OSObject *) {} };
struct OSIterator : OSObject { OSObject *getNextObject() { return nullptr; } };
struct IOMemoryDescriptor : OSObject {};
struct IOBufferMemoryDescriptor : IOMemoryDescriptor {
	uint8_t b[256] {};
	static IOBufferMemoryDescriptor *withCapacity(size_t, int) { return new IOBufferMemoryDescriptor; }
	size_t getCapacity() { return sizeof(b); } void *getBytesNoCopy() { return b; }
};
struct IOMemoryMap : OSObject { uint64_t getLength() { return sizeof(gBar); } uint64_t getVirtualAddress() { return (uint64_t)gBar; } };
struct IORegistryPlane {}; inline const IORegistryPlane *gIOServicePlane = nullptr;
struct IORegistryEntry : OSObject {
	IORegistryEntry *getParentEntry(const IORegistryPlane *) { return nullptr; }
	OSIterator *getChildIterator(const IORegistryPlane *) { return nullptr; }
};
struct IOService : IORegistryEntry {
	IOService *provider = nullptr; IOService *getProvider() { return provider; }
	static OSDictionary *serviceMatching(const char *) { return nullptr; }
	static IOService *copyMatchingService(OSDictionary *) { return nullptr; }
	void setProperty(const char *, OSObject *) {}
};
struct IOPCIDevice : IOService {
	uint16_t configRead16(int r) { return r == kIOPCIConfigVendorID ? gVendor : gDevice; }
	uint8_t getDeviceNumber() { return 0; }
	IOMemoryMap *mapDeviceMemoryWithRegister(int, int) { return new IOMemoryMap; }
};
