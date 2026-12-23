// Behaviour checks for TBICMBridge, run in user space against the real tbx_xlate.cpp / tbx_icm.cpp.
// Each check runs in its own process. Kernel, firmware and Apple's driver are simulated: this shows what
// the plugin decides, not how the hardware reacts.
#include "tbx.hpp"
#include <sys/wait.h>
using namespace tbx;

uint64_t gNow = 1000000000ULL; std::function<void()> gOnSleep; uint16_t gVendor = 0x8086, gDevice = 0x15d9;
uint8_t gBar[0x40000]; std::vector<std::string> gLogLines;
namespace tbx { State g; }
struct tbx::TxCommand { IOBufferMemoryDescriptor md; uint64_t len = 0; uint8_t eof = 0, sof = 0; };
struct tbx::RxCommand { IOBufferMemoryDescriptor md; uint64_t len = 0; uint8_t eof = 0; };
struct tbx::ConfigCommand { const char *n; };
struct tbx::Eeprom { int x; };

static uint32_t crc(const void *p, uint32_t n) {
	uint32_t c = ~0u; auto b = (const uint8_t *)p;
	while (n--) { c ^= *b++; for (int i = 0; i < 8; i++) c = (c >> 1) ^ ((c & 1) ? 0x82F63B78u : 0); }
	return ~c;
}
static ControlPath *cp = (ControlPath *)0x10;
static ConfigCommand A {"A"}, B {"B"}, carrier {"carrier"};
static int completions, rescans; static bool carrierDone; static int carrierStatus;
static std::vector<uint8_t> icmSent;                    // ICM command codes that left the plugin
static std::vector<uint32_t> mailboxCmds;               // INMAIL commands the firmware saw
static std::function<void(uint8_t)> gFirmware;          // answers an ICM command
static std::function<void()> gDuringSubmit;

static uint32_t &reg(uint32_t off) { return *(uint32_t *)(gBar + off); }
static uint32_t ad(uint32_t sp, uint32_t port, uint32_t off, uint32_t len, uint32_t seq) { return Addr {off, len, port, sp, seq}.encode(); }
static void hdr(uint8_t *b, uint64_t r, uint32_t a) { wrBE(b, (uint32_t)(r >> 32)); wrBE(b + 4, (uint32_t)r); wrBE(b + 8, a); }
static TxCommand rd(uint64_t r, uint32_t a) { TxCommand t; hdr(t.md.b, r, a); wrBE(t.md.b + 12, crc(t.md.b, 12)); t.len = 16; t.eof = t.sof = PDF_READ; return t; }
static TxCommand wr(uint64_t r, uint32_t a, uint32_t v) { TxCommand t; hdr(t.md.b, r, a); wrBE(t.md.b + 12, v); wrBE(t.md.b + 16, crc(t.md.b, 16)); t.len = 20; t.eof = t.sof = PDF_WRITE; return t; }
static RxCommand resp(uint8_t pdf, uint64_t r, uint32_t a, uint32_t v, bool bad = false) {
	RxCommand t; hdr(t.md.b, r, a); wrBE(t.md.b + 12, v); wrBE(t.md.b + 16, crc(t.md.b, 16) ^ (bad ? 1 : 0)); t.len = 20; t.eof = pdf; return t; }
static RxCommand errResp(uint64_t r, uint32_t code, bool bad = false) {
	RxCommand t; hdr(t.md.b, r, code); wrBE(t.md.b + 12, crc(t.md.b, 12) ^ (bad ? 1 : 0)); t.len = 16; t.eof = PDF_ERROR; return t; }
static bool crcOk(RxCommand &r) { return rdBE(r.md.b + r.len - 4) == crc(r.md.b, (uint32_t)r.len - 4); }
static void icmFrame(uint8_t pdf, const void *s, uint32_t n) {
	RxCommand t; for (uint32_t i = 0; i < n; i += 4) wrBE(t.md.b + i, rdRaw((const uint8_t *)s + i));
	wrBE(t.md.b + n, crc(t.md.b, n)); t.len = n + 4; t.eof = pdf; onReceive(cp, &t); }
static void answerReady(uint16_t info = 0x2800) { IcmArDriverReadyResp r {}; r.hdr.code = ICM_DRIVER_READY; r.romver = 96; r.ramver = 28; r.info = info; icmFrame(PDF_ICM_RESP, &r, sizeof(r)); }
static void answerApprove() { IcmFrApproveDevice r {}; r.hdr.code = ICM_APPROVE_DEVICE; icmFrame(PDF_ICM_RESP, &r, sizeof(r)); }
static void evConnected(bool approved) { IcmFrEventDeviceConnected e {}; e.hdr.code = ICM_EVENT_DEVICE_CONNECTED; e.link_info = (uint16_t)(1 | 1 << 4 | (approved ? ICM_LINK_INFO_APPROVED : 0)); icmFrame(PDF_ICM_EVENT, &e, sizeof(e)); }
static void evDisconnected(uint32_t link, uint32_t depth) { IcmFrEventDeviceDisconnected e {}; e.hdr.code = ICM_EVENT_DEVICE_DISCONNECTED; e.link_info = (uint16_t)(link | depth << 4); icmFrame(PDF_ICM_EVENT, &e, sizeof(e)); }

static bool reachesHw(uint64_t route, uint32_t off, uint32_t v = 0x12345678) { auto w = wr(route, ad(CFG_SWITCH, 0, off, 1, 1), v); onTransmit(cp, &A, &w); return w.eof == PDF_WRITE; }
static void run(thread_call_t c) { if (c && c->pending) { c->pending = false; c->fn(nullptr, nullptr); } }
static size_t sent(uint8_t code) { size_t n = 0; for (auto c : icmSent) n += c == code; return n; }
static bool mbox(uint32_t cmd) { for (auto c : mailboxCmds) if (c == cmd) return true; return false; }

static void mailboxModel() { uint32_t v = reg(REG_INMAIL_CMD); if (v & REG_INMAIL_OP_REQUEST) { mailboxCmds.push_back(v & 0xff); reg(REG_INMAIL_CMD) = v & ~REG_INMAIL_OP_REQUEST; } }
static int submitSync(ConfigCommand *c) {
	carrierDone = false; auto t = rd(0, ad(CFG_SWITCH, 0, 0, 1, 0)); onTransmit(cp, c, &t);
	if (gDuringSubmit) gDuringSubmit();
	if (t.eof == PDF_ICM_CMD) { uint8_t code = (uint8_t)rdBE(t.md.b); icmSent.push_back(code); if (gFirmware) gFirmware(code); }
	gNow += 800000000ULL; return carrierDone ? carrierStatus : kIOReturnTimeout; }

static IOPCIDevice pci; static IOService ctrl;
static void setup() {
	g.fn.txGetMD = [](TxCommand *t) -> IOMemoryDescriptor * { return &t->md; }; g.fn.txGetLength = [](TxCommand *t) -> uint64_t { return t->len; };
	g.fn.txSetLength = [](TxCommand *t, uint64_t l) { t->len = l; }; g.fn.txGetEOF = [](TxCommand *t) -> uint8_t { return t->eof; };
	g.fn.txSetEOF = [](TxCommand *t, uint8_t e) { t->eof = e; }; g.fn.txSetSOF = [](TxCommand *t, uint8_t e) { t->sof = e; };
	g.fn.rxGetMD = [](RxCommand *t) -> IOMemoryDescriptor * { return &t->md; }; g.fn.rxGetRecvLength = [](RxCommand *t) -> uint64_t { return t->len; };
	g.fn.rxGetEOF = [](RxCommand *t) -> uint8_t { return t->eof; };
	g.fn.cpCompleteCommand = [](ControlPath *, ConfigCommand *c, int st) { if (c == &carrier) { carrierDone = true; carrierStatus = st; } else completions++; };
	g.fn.crc32 = crc; g.fn.readWithController = [](Controller *) { return &carrier; };
	g.fn.cmdSetRoute = [](ConfigCommand *, uint64_t) { return 0; };
	g.fn.readSetSpace = g.fn.readSetLength = g.fn.readSetOffset = g.fn.readSetPort = [](ConfigCommand *, uint32_t) { return 0; };
	g.fn.readSetRespMD = [](ConfigCommand *, IOMemoryDescriptor *) { return 0; }; g.fn.cmdSubmitSync = submitSync;
	g.fn.cmStartRescan = [](ConnManager *) { rescans++; };
	initLog(); if (!initTranslation() || !initIcm()) _exit(9);
	ctrl.provider = &pci; g.ctrl = (Controller *)&ctrl; g.cm = (ConnManager *)0x20; g.hooksReady = true;
	reg(REG_FW_STS) = 0x80000121; reg(REG_OUTMAIL_CMD) = 0x800003f5; gOnSleep = mailboxModel;
	gFirmware = [](uint8_t c) { if (c == ICM_DRIVER_READY) answerReady(); if (c == ICM_APPROVE_DEVICE) answerApprove(); }; }
static void ready() { ensureIcmReady("scan"); }
static uint64_t cmdTimeout; static int timeoutSets;     // macOS 26 only: the timeout accessors are resolved
static void reg26() { g.fn.cmdGetTimeout = [](ConfigCommand *) { return cmdTimeout; };
	g.fn.cmdSetTimeout = [](ConfigCommand *, uint64_t t) { cmdTimeout = t; timeoutSets++; return (int)kIOReturnSuccess; }; }
static void allOnes(bool on) { static uint32_t f, o; if (on) { f = reg(REG_FW_STS); o = reg(REG_OUTMAIL_CMD); reg(REG_FW_STS) = reg(REG_OUTMAIL_CMD) = reg(REG_INMAIL_CMD) = ~0u; } else { reg(REG_FW_STS) = f; reg(REG_OUTMAIL_CMD) = o; reg(REG_INMAIL_CMD) = 0; } }

struct Check { const char *group, *name; std::function<bool()> f; };
static std::vector<Check> checks {
 // ---- things that worked before and must keep working
 {"base", "handshake reaches ready", [] { return ensureIcmReady("scan") && g.icmState == IcmState::Ready && g.translate && sent(ICM_DRIVER_READY) == 1; }},
 {"base", "write is shadowed, read-back shows Apple's bits", [] { ready(); auto w = wr(0, ad(2, 0, 0x3c, 1, 1), 0x04000000); onTransmit(cp, &A, &w);
	auto r = resp(1, 0, ad(2, 5, 0x3c, 1, 1), 0); bool c = onReceive(cp, &r); auto q = rd(0, ad(2, 0, 0x3c, 1, 2)); onTransmit(cp, &A, &q);
	auto r2 = resp(1, 0, ad(2, 5, 0x3c, 1, 2), 0x1); bool c2 = onReceive(cp, &r2); return w.eof == PDF_READ && c && completions == 1 && !c2 && rdBE(r2.md.b + 12) == 0x04000001 && crcOk(r2); }},
 {"base", "DROM bit-bang write (cap+4) still reaches the hardware", [] { ready(); Eeprom e; eepromNoteRoute(&e, 1); eepromNoteCap(&e, 0x40); return reachesHw(1, 0x44); }},
 {"base", "hot plug: event leads to a rescan", [] { ready(); evConnected(true); run(g.evCall); run(g.rescanCall); return rescans == 1; }},
 {"base", "surprise removal: event leads to a rescan", [] { ready(); evDisconnected(1, 1); run(g.evCall); run(g.rescanCall); return rescans == 1; }},
 {"base", "removal and quick re-plug: new device's DROM is readable", [] { ready(); Eeprom o, n; eepromNoteRoute(&o, 1); eepromNoteCap(&o, 0x40); evDisconnected(1, 1); evConnected(true);
	eepromNoteRoute(&n, 1); eepromNoteCap(&n, 0x60); run(g.evCall); run(g.rescanCall); return reachesHw(1, 0x64) && rescans == 1; }},
 {"base", "40 plug cycles, two devices at once: both DROMs readable", [] { ready(); static Eeprom e[81]; Eeprom *root = &e[80]; eepromNoteRoute(root, 0); eepromNoteCap(root, 0x28);
	for (int i = 0; i < 40; i++) { Eeprom *a = &e[2 * i], *b = &e[2 * i + 1]; eepromNoteRoute(a, 1); eepromNoteCap(a, 0x40); eepromNoteRoute(b, 0x301); eepromNoteCap(b, 0x40);
		if (!reachesHw(1, 0x44) || !reachesHw(0x301, 0x44)) return false; evDisconnected(1, 1); run(g.evCall); } return true; }},
 {"base", "sleep unloads the ICM, wake handshakes again", [] { ready(); icmBeforeSleep(); bool u = g.icmState == IcmState::Unloaded && mbox(NHI_MAILBOX_SAVE_DEVS) && mbox(NHI_MAILBOX_DRV_UNLOADS);
	return u && ensureIcmReady("wakeScan") && sent(ICM_DRIVER_READY) == 2; }},
 {"base", "after wake Apple's next DROM read works", [] { ready(); Eeprom e; eepromNoteRoute(&e, 1); eepromNoteCap(&e, 0x40); icmBeforeSleep(); ensureIcmReady("wakeScan"); eepromNoteRoute(&e, 1); eepromNoteCap(&e, 0x40); return reachesHw(1, 0x44); }},
 {"base", "SL1: unapproved device is approved", [] { gFirmware = [](uint8_t c) { if (c == ICM_DRIVER_READY) answerReady(0x2801); else answerApprove(); }; ready(); evConnected(false); run(g.evCall); return sent(ICM_APPROVE_DEVICE) == 1; }},
 {"base", "controller without ICM stays pass-through", [] { reg(REG_FW_STS) = 0x80000120; controllerStarting(g.ctrl); ensureIcmReady("scan"); return !g.translate && reachesHw(0, 0x100) && icmSent.empty(); }},
 {"base", "other NHI (Titan Ridge) stays pass-through", [] { gDevice = 0x15eb; controllerStarting(g.ctrl); ensureIcmReady("scan"); return !g.translate && icmSent.empty() && g.icmState == IcmState::NotSupported; }},
 {"base", "real error answer still fails the write through Apple", [] { ready(); auto w = wr(0, ad(2, 0, 0x100, 1, 1), 5); onTransmit(cp, &A, &w); auto e = errResp(0, 2); bool c = onReceive(cp, &e); return !c && completions == 0; }},
 // ---- high: EEPROM window
 {"high", "plug-event mask (cap+1) no longer reaches the hardware", [] { ready(); Eeprom e; eepromNoteRoute(&e, 0); eepromNoteCap(&e, 0x28); return !reachesHw(0, 0x29); }},
 {"high", "nothing else in the capability passes", [] { ready(); Eeprom e; eepromNoteRoute(&e, 0); eepromNoteCap(&e, 0x28); for (uint32_t o = 0x20; o < 0x40; o++) if ((o != 0x2c) && reachesHw(0, o)) return false;
	TxCommand w; hdr(w.md.b, 0, ad(2, 0, 0x2c, 2, 1)); w.len = 24; w.eof = PDF_WRITE; onTransmit(cp, &A, &w); return w.eof != PDF_WRITE; }},
 {"high", "Apple reads its plug-event value back from the shadow", [] { ready(); Eeprom e; eepromNoteRoute(&e, 0); eepromNoteCap(&e, 0x28); auto w = wr(0, ad(2, 0, 0x29, 1, 1), 0x78); onTransmit(cp, &A, &w); auto r = resp(1, 0, ad(2, 5, 0x29, 1, 1), 0); onReceive(cp, &r);
	auto q = rd(0, ad(2, 0, 0x29, 1, 2)); onTransmit(cp, &A, &q); auto r2 = resp(1, 0, ad(2, 5, 0x29, 1, 2), 0); onReceive(cp, &r2); return rdBE(r2.md.b + 12) == 0x78; }},
 // ---- medium: window lifetime
 {"med1", "window closes when its device leaves", [] { ready(); Eeprom e; eepromNoteRoute(&e, 1); eepromNoteCap(&e, 0x40); evDisconnected(1, 1); return !reachesHw(1, 0x44); }},
 {"med1", "leaving deeper device keeps the nearer one readable", [] { ready(); Eeprom a, b; eepromNoteRoute(&a, 1); eepromNoteCap(&a, 0x40); eepromNoteRoute(&b, 0x301); eepromNoteCap(&b, 0x50); evDisconnected(1, 2); return reachesHw(1, 0x44) && !reachesHw(0x301, 0x54); }},
 {"med1", "windows close for sleep", [] { ready(); Eeprom e; eepromNoteRoute(&e, 0); eepromNoteCap(&e, 0x28); icmBeforeSleep(); return !reachesHw(0, 0x2c); }},
 {"med1", "object moved to another route does not keep the old cap", [] { ready(); Eeprom e; eepromNoteRoute(&e, 1); eepromNoteCap(&e, 0x40); eepromNoteRoute(&e, 3); return !reachesHw(3, 0x44); }},
 // ---- medium: CRC
 {"med2", "damaged answer does not complete a write", [] { ready(); auto w = wr(0, ad(2, 0, 0x100, 1, 1), 5); onTransmit(cp, &A, &w); auto r = resp(1, 0, ad(2, 5, 0x100, 1, 1), 0, true); return !onReceive(cp, &r) && completions == 0 && !crcOk(r); }},
 {"med2", "the retry after a damaged answer completes it", [] { ready(); auto w = wr(0, ad(2, 0, 0x100, 1, 1), 5); onTransmit(cp, &A, &w); auto r = resp(1, 0, ad(2, 5, 0x100, 1, 1), 0, true); if (onReceive(cp, &r)) return false; gNow += 100000000;
	auto w2 = wr(0, ad(2, 0, 0x100, 1, 2), 5); onTransmit(cp, &A, &w2); auto r2 = resp(1, 0, ad(2, 5, 0x100, 1, 2), 0); return onReceive(cp, &r2) && completions == 1; }},
 {"med2", "overlay does not repair a damaged read", [] { ready(); auto w = wr(0, ad(2, 0, 0x100, 1, 1), 5); onTransmit(cp, &A, &w); auto r = resp(1, 0, ad(2, 5, 0x100, 1, 1), 0); onReceive(cp, &r);
	auto q = rd(0, ad(2, 0, 0x100, 1, 2)); onTransmit(cp, &A, &q); auto r2 = resp(1, 0, ad(2, 5, 0x100, 1, 2), 0, true); onReceive(cp, &r2); return !crcOk(r2); }},
 {"med2", "damaged error frame does not drop the write in flight", [] { ready(); auto w = wr(0, ad(2, 0, 0x100, 1, 1), 5); onTransmit(cp, &A, &w); auto e = errResp(0, 2, true); onReceive(cp, &e); auto r = resp(1, 0, ad(2, 5, 0x100, 1, 1), 0); return onReceive(cp, &r) && completions == 1; }},
 // ---- medium: passing states
 {"med3", "all-ones PCI ID is not remembered as unsupported", [] { gVendor = gDevice = 0xffff; controllerStarting(g.ctrl); ensureIcmReady("scan"); gVendor = 0x8086; gDevice = 0x15d9; return ensureIcmReady("rescan"); }},
 {"med3", "late ICM_EN at poweredStart is not remembered as absent", [] { reg(REG_FW_STS) = 0x80000120; controllerStarting(g.ctrl); reg(REG_FW_STS) = 0x80000121; return ensureIcmReady("scan") && g.translate; }},
 {"med3", "ICM_EN dropping once never opens pass-through", [] { controllerStarting(g.ctrl); reg(REG_FW_STS) = 0x80000120; ensureIcmReady("scan"); bool shut = g.translate && !reachesHw(0, 0x100); reg(REG_FW_STS) = 0x80000121; return shut && ensureIcmReady("rescan"); }},
 {"med3", "no command while the NVM is not authenticated", [] { reg(REG_FW_STS) = 0x00000121; bool r = ensureIcmReady("scan"); return !r && icmSent.empty() && mailboxCmds.empty() && g.translate; }},
 {"med3", "authentication finishing later is picked up", [] { reg(REG_FW_STS) = 0x00000121; ensureIcmReady("scan"); size_t early = icmSent.size(); reg(REG_FW_STS) = 0x80000121; return early == 0 && ensureIcmReady("rescan"); }},
 {"med3", "NHI vanishing during the wait is retried", [] { reg(REG_FW_STS) = 0x00000121; int n = 0; gOnSleep = [&n] { mailboxModel(); if (++n == 3) allOnes(true); }; ensureIcmReady("scan"); gOnSleep = mailboxModel; allOnes(false); reg(REG_FW_STS) = 0x80000121; return icmSent.empty() && ensureIcmReady("rescan"); }},
 {"med3", "unreadable NHI at start keeps writes away from the hardware", [] { allOnes(true); controllerStarting(g.ctrl); ensureIcmReady("scan"); return !reachesHw(0, 0x100); }},
 // ---- medium: carrier
 {"med4", "late answer to another command does not finish this one", [] { gFirmware = [](uint8_t) { answerApprove(); answerReady(); }; return ensureIcmReady("scan") && g.stats.icmStrayResponses == 1; }},
 // ---- medium: sleep / shutdown
 {"med5", "kick after shutdown sends nothing", [] { ready(); scheduleKick(1); icmBeforeShutdown(); icmSent.clear(); mailboxCmds.clear(); run(g.kickCall); return icmSent.empty() && mailboxCmds.empty() && rescans == 0; }},
 {"med5", "event after shutdown: no approval, no rescan", [] { gFirmware = [](uint8_t c) { if (c == ICM_DRIVER_READY) answerReady(0x2801); else answerApprove(); }; ready(); icmBeforeShutdown(); evConnected(false); run(g.evCall); run(g.rescanCall); return sent(ICM_APPROVE_DEVICE) == 0 && rescans == 0; }},
 {"med5", "event queued before sleep: no approval after the unload", [] { gFirmware = [](uint8_t c) { if (c == ICM_DRIVER_READY) answerReady(0x2801); else answerApprove(); }; ready(); evConnected(false); icmBeforeSleep(); run(g.evCall); return sent(ICM_APPROVE_DEVICE) == 0; }},
 {"med5", "sleep during a handshake does not hang", [] { gDuringSubmit = [] { gDuringSubmit = nullptr; icmBeforeSleep(); }; ensureIcmReady("kick"); return true; }},
 // ---- macOS 26: 50 ms default timeout
 {"tahoe", "command created with 50 ms gets 100 ms back", [] { reg26(); ready(); cmdTimeout = 50000; keepCommandTimeout(&A); return cmdTimeout == 100000; }},
 {"tahoe", "macOS 15 default (100 ms) and longer values are left alone", [] { reg26(); ready(); cmdTimeout = 100000; int n = timeoutSets; keepCommandTimeout(&A); cmdTimeout = 500000; keepCommandTimeout(&A); return timeoutSets == n && cmdTimeout == 500000; }},
 {"tahoe", "without the ICM Apple's own timeout stays", [] { reg26(); reg(REG_FW_STS) = 0x80000120; controllerStarting(g.ctrl); ensureIcmReady("scan"); cmdTimeout = 50000; keepCommandTimeout(&A); return cmdTimeout == 50000; }},
 {"tahoe", "handshake carrier waits 100 ms per try even without the init hook", [] { reg26(); cmdTimeout = 50000; return ensureIcmReady("scan") && cmdTimeout == 100000; }},
 {"tahoe", "root switch: 200 ms per call is retried for 2.4 s, not five times", [] { uint64_t t0 = gNow; uint32_t n = 0; gNow += 200000000ULL; while (rootRetryAllowed(n, t0)) { n++; gNow += 200000000ULL; } return n == 11 && gNow - t0 == 2400000000ULL; }},
 {"tahoe", "root switch: 400 ms per call (macOS 15) still means five retries", [] { uint64_t t0 = gNow; uint32_t n = 0; gNow += 400000000ULL; while (rootRetryAllowed(n, t0)) { n++; gNow += 400000000ULL; } return n == 5; }},
 {"tahoe", "root switch: calls that fail at once end after 16 tries", [] { uint64_t t0 = gNow; uint32_t n = 0; while (rootRetryAllowed(n, t0)) n++; return n == 16; }},
 {"tahoe", "missing timeout API: handshake still works, nothing is called", [] { cmdTimeout = 50000; keepCommandTimeout(&A); return ensureIcmReady("scan") && cmdTimeout == 50000; }},
 {"med5", "handshake overtaken by sleep is done again after wake", [] { gDuringSubmit = [] { gDuringSubmit = nullptr; icmBeforeSleep(); }; ensureIcmReady("kick"); size_t n = sent(ICM_DRIVER_READY); return ensureIcmReady("wakeScan") && sent(ICM_DRIVER_READY) == n + 1; }},
};
int main() {
	int ok = 0;
	for (auto &c : checks) {
		fflush(stdout); pid_t p = fork();
		if (!p) { setup(); bool r = c.f(); fflush(stdout); _exit(r ? 0 : 1); }
		int st = 0; waitpid(p, &st, 0); bool pass = WIFEXITED(st) && WEXITSTATUS(st) == 0; ok += pass;
		printf("%s  %-4s  %s%s\n", pass ? "PASS" : "FAIL", c.group, c.name, WIFSIGNALED(st) ? "  [crashed]" : "");
	}
	printf("%d of %zu passed\n", ok, checks.size()); return ok != (int)checks.size();
}
