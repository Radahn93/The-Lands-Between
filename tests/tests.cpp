// Behaviour checks for TBICMBridge, run in user space against the real tbx_xlate.cpp / tbx_icm.cpp.
// Each check runs in its own process. Kernel, firmware and Apple's driver are simulated: this shows what
// the plugin decides, not how the hardware reacts.
#include <map>
#include "tbx.hpp"
#include <sys/wait.h>
using namespace tbx;

uint64_t gNow = 1000000000ULL; std::function<void()> gOnSleep, gOnDelay; uint16_t gVendor = 0x8086, gDevice = 0x15d9;
uint8_t gBar[0x40000]; uint8_t gPads[0x1000]; std::vector<uint64_t> gPhys; std::vector<std::string> gLogLines; std::vector<IOService *> gFramebuffers;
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
static int completions, rescans; static bool carrierDone; static int lastStatus; static std::vector<uint8_t> lastIcm;  // last ICM command as the firmware reads it
 static int carrierStatus;
static std::vector<uint8_t> icmSent;                    // ICM command codes that left the plugin
static std::vector<uint32_t> mailboxCmds, mailboxData;  // INMAIL commands the firmware saw, and their data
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

static std::function<bool(uint32_t cmd)> gMailboxFails;
static void mailboxModel() { uint32_t v = reg(REG_INMAIL_CMD); if (v & REG_INMAIL_OP_REQUEST) { mailboxCmds.push_back(v & 0xff); mailboxData.push_back(reg(REG_INMAIL_DATA)); reg(REG_INMAIL_CMD) = (v & ~REG_INMAIL_OP_REQUEST) | (gMailboxFails && gMailboxFails(v & 0xff) ? REG_INMAIL_ERROR : 0); } }
// Host lane adapters as the hardware has them; writes that arrive are recorded. gLaneAnswer: 0 = answer,
// 1 = error frame, 2 = silence, 3 = answer with a bad CRC first, then an old ICM answer, then the good one.
static uint32_t laneReg[5] {0, 0x0824003c, 0x0824003c, 0x1c14001c, 0x1c14001c};
struct LaneWrite { uint32_t port, v; }; static std::vector<LaneWrite> laneWrites; static int laneReads;
static std::function<int(bool write, uint32_t port, uint32_t v)> gLaneAnswer; static std::function<void()> gAfterLane;
static void answerReady(uint16_t info);
static int wrongFrames; static uint32_t carrierSeq;          // any of these fails the check it happens in
// What only the lane record reads: lane status 0 and the link controller, whose header is at 0xff.
static uint32_t lcReg[0x300]; static int recordReads; static bool recordSilent; static bool sw2bW1c;
static std::map<std::pair<uint32_t, uint32_t>, uint32_t> portReg;
// Hop entries, first dword, by port and offset; the disconnect of a real firmware may or may not clear them.
static std::map<std::pair<uint32_t, uint32_t>, uint32_t> hopReg; static std::vector<std::pair<uint32_t, uint32_t>> hopWrites;
// Snapshots read everything: the router's own space ends at 0x300 here, an adapter's at 0x40.
static bool snapAll, snapHoles; static void snapModel() { snapAll = true; }
static void laneModel(TxCommand &t) {
	if (snapAll && t.eof == PDF_READ && !recordSilent) {
		Addr a = Addr::decode(rdBE(t.md.b + 8)); if (a.seq != carrierSeq || a.length != 1 || pktRoute(t.md.b) || t.len != 16) wrongFrames++;
		const bool gap = snapHoles && ((a.space == CFG_SWITCH && (a.offset == 0x175 || a.offset == 0x1a1)) || (a.space == CFG_PORT && a.offset >= 0x30 && a.offset < 0x36));
		if (gap || (a.space != CFG_HOPS && a.offset >= (a.space == CFG_SWITCH ? 0x300u : 0x40u))) { auto e = errResp(0, 2); onReceive(cp, &e); return; }
		uint32_t v = a.space == CFG_HOPS ? hopReg[{a.port, a.offset}] : a.space == CFG_SWITCH ? lcReg[a.offset] : a.offset == 0x37 && a.port < 5 ? laneReg[a.port] : portReg.count({a.port, a.offset}) ? portReg[{a.port, a.offset}] : 0x0c300000 + a.port;
		RxCommand r = resp(PDF_READ, 0, Addr {a.offset, 1, 5, a.space, a.seq}.encode(), v); onReceive(cp, &r); return; }
	Addr a = Addr::decode(rdBE(t.md.b + 8)); bool w = t.eof == PDF_WRITE; uint32_t v = w ? rdBE(t.md.b + 12) : 0;
	if (a.space == CFG_HOPS) {
		if (a.seq != carrierSeq || a.length != 1 || pktRoute(t.md.b) || t.len != (w ? 20u : 16u)) wrongFrames++;
		if (w) { hopReg[{a.port, a.offset}] = v; hopWrites.push_back({a.port, v}); } else recordReads++;
		if (recordSilent) return;
		RxCommand r = resp(w ? PDF_WRITE : PDF_READ, 0, Addr {a.offset, 1, a.port, CFG_HOPS, a.seq}.encode(), hopReg[{a.port, a.offset}]);
		if (w) { wrBE(r.md.b + 12, crc(r.md.b, 12)); r.len = 16; } onReceive(cp, &r); return; }
	if (a.space == CFG_SWITCH && a.offset == 0x2b && !a.port) {
		if (a.seq != carrierSeq || a.length != 1 || pktRoute(t.md.b) || t.len != (w ? 20u : 16u)) wrongFrames++;
		if (w) lcReg[0x2b] = sw2bW1c ? ((v & 0xffff0000U) | ((lcReg[0x2b] & 0xffffU) & ~(v & 0xffffU))) : v;
		else recordReads++;
		if (recordSilent) return;
		RxCommand r = resp(w ? PDF_WRITE : PDF_READ, 0, Addr {a.offset, 1, 5, CFG_SWITCH, a.seq}.encode(), lcReg[0x2b]);
		if (w) { wrBE(r.md.b + 12, crc(r.md.b, 12)); r.len = 16; } onReceive(cp, &r); return; }
	if (a.space == CFG_PORT && ((a.port == 5 && a.offset == 0x05) || ((a.offset == 0x06 || a.offset == 0x07) && a.port >= 1 && a.port <= 5))) {
		if (a.seq != carrierSeq || a.length != 1 || pktRoute(t.md.b) || t.len != (w ? 20u : 16u)) wrongFrames++;
		if (w) portReg[{a.port, a.offset}] = v; else recordReads++;
		if (recordSilent) return;
		RxCommand r = resp(w ? PDF_WRITE : PDF_READ, 0, Addr {a.offset, 1, a.port, CFG_PORT, a.seq}.encode(), portReg[{a.port, a.offset}]);
		if (w) { wrBE(r.md.b + 12, crc(r.md.b, 12)); r.len = 16; } onReceive(cp, &r); return; }
	if (!w && ((a.space == CFG_SWITCH && a.offset < 0x300 && !a.port) || (a.space == CFG_PORT && a.offset == 0x36))) {
		if (a.seq != carrierSeq || a.length != 1 || pktRoute(t.md.b) || t.len != 16) wrongFrames++;
		recordReads++; if (recordSilent) return;
		RxCommand r = resp(PDF_READ, 0, Addr {a.offset, 1, 5, a.space, a.seq}.encode(), a.space == CFG_SWITCH ? lcReg[a.offset] : 0x0c300000 + a.port); onReceive(cp, &r); return; }
	if (a.seq != carrierSeq || a.space != CFG_PORT || a.offset != 0x37 || a.length != 1 || a.port < 1 || a.port > 4 || pktRoute(t.md.b) || t.sof != t.eof || rdBE(t.md.b + t.len - 4) != crc(t.md.b, (uint32_t)t.len - 4) || t.len != (w ? 20u : 16u)) { wrongFrames++; return; }
	int how = gLaneAnswer ? gLaneAnswer(w, a.port, v) : 0; if (how == 2) return;
	if (how == 1) { auto e = errResp(0, 2); onReceive(cp, &e); return; }
	if (w) { laneWrites.push_back({a.port, v}); laneReg[a.port] = v; } else laneReads++;
	uint32_t ra = Addr {a.offset, 1, 5, CFG_PORT, a.seq}.encode(); RxCommand r = resp(w ? PDF_WRITE : PDF_READ, 0, ra, laneReg[a.port]);
	if (w) { wrBE(r.md.b + 12, crc(r.md.b, 12)); r.len = 16; }
	if (how == 3) { auto bad = r; bad.md.b[r.len - 1] ^= 1; onReceive(cp, &bad); wrongFrames += carrierDone; IcmArDriverReadyResp o {}; o.hdr.code = ICM_DRIVER_READY; icmFrame(PDF_ICM_RESP, &o, sizeof(o)); wrongFrames += carrierDone; }
	onReceive(cp, &r); if (gAfterLane) gAfterLane(); }
static int submitSync(ConfigCommand *c) {
	carrierDone = false; carrierSeq = (carrierSeq + 1) & 3; auto t = rd(0, ad(CFG_SWITCH, 0, 0, 1, carrierSeq)); onTransmit(cp, c, &t);
	if (gDuringSubmit) gDuringSubmit();
	if (t.eof == PDF_ICM_CMD) { uint8_t code = (uint8_t)rdBE(t.md.b); icmSent.push_back(code);
		lastIcm.resize(t.len - 4); for (size_t i = 0; i < lastIcm.size(); i += 4) wrRaw(&lastIcm[i], rdBE(t.md.b + i)); if (gFirmware) gFirmware(code); }
	else if (t.eof == PDF_WRITE || Addr::decode(rdBE(t.md.b + 8)).space == CFG_PORT || Addr::decode(rdBE(t.md.b + 8)).offset || snapAll) { laneModel(t); if (carrierDone) return carrierStatus; }
	gNow += 800000000ULL; return carrierDone ? carrierStatus : kIOReturnTimeout; }

static IOPCIDevice pci; static IOService ctrl;
#ifdef TBX_HAS_CIO
static void net();
static IORegistryEntry cioBr0, cioDsb0, cioBrUp;
static IOPCIDevice cioUpsb;
static std::map<uint32_t, uint32_t> cioExtCfg, cioSw;
static std::map<std::pair<uint32_t, uint32_t>, uint32_t> cioPort, cioHops;
struct CioWrite { uint32_t space, port, offset, val; };
static std::vector<CioWrite> cioWrites;
static uint32_t cioWrData, cioRdData, cioCmdReg;
static std::function<void(uint32_t fwSts)> gOnCioReset;

static void cioModelInit(uint32_t vsec = 0x540u) {
	pci.parentEntry = &cioBr0; cioBr0.parentEntry = &cioDsb0; cioDsb0.parentEntry = &cioBrUp; cioBrUp.parentEntry = &cioUpsb;
	cioUpsb.vendorId = 0x8086; cioUpsb.deviceId = 0x15da;
	cioExtCfg.clear(); cioSw.clear(); cioPort.clear(); cioHops.clear(); cioWrites.clear();
	cioWrData = cioRdData = cioCmdReg = 0; gOnCioReset = nullptr;
	// Extended cap list: 0x100 AER -> 0x200 non-TBT VSEC (0x0001) -> vsec Intel TBT VSEC (0x1234)
	cioExtCfg[0x100] = (0x200u << 20) | (1u << 16) | 0x0001u;
	cioExtCfg[0x200] = (vsec ? (vsec << 20) : 0u) | (1u << 16) | PCI_EXT_CAP_ID_VNDR;
	cioExtCfg[0x204] = (0x20u << 20) | 0x0001u;
	if (vsec) {
		cioExtCfg[vsec] = (1u << 16) | PCI_EXT_CAP_ID_VNDR;
		cioExtCfg[vsec + 4] = (0x50u << 20) | VSEC_ID_INTEL_TBT;
		cioExtCfg[vsec + PCIE2CIO_TBT2PCIE] = 0x00000001u;
		cioExtCfg[vsec + PCIE2CIO_PCIE2TBT] = 0x00000000u;
	}
	cioSw[0x00] = 0x15da8086u; cioSw[0x2b] = 0xffff0020u; cioSw[0x50] = 0u; cioSw[0x1a0] = 0x0100b303u;
	cioPort[{1, kLaneCs1}] = 0x1c14001cu; cioPort[{2, kLaneCs1}] = 0x1c14001cu;
	cioPort[{5, 0x05}] = 0x0380580bu;
	cioPort[{9, 0x02}] = 0x000e0101u; cioPort[{10, 0x02}] = 0x000e0101u;
	cioHops[{1, 16}] = 0x00182806u; cioHops[{5, 12}] = 0x00180808u;
	cioHops[{6, 16}] = 0u; cioHops[{7, 16}] = 0u;
	cioHops[{9, 16}] = 0u; cioHops[{9, 18}] = 0u; cioHops[{10, 16}] = 0u; cioHops[{10, 18}] = 0u;
	reg(REG_TX_RING0_BASE_LO) = 0x12340000u; reg(REG_TX_RING0_BASE_HI) = 1u;
	reg(REG_TX_RING0_CONS_PROD) = 0x00050005u; reg(REG_TX_RING0_SIZE) = 0x10u; reg(REG_TX_RING0_OPTIONS) = REG_RING_VALID;
	reg(REG_RX_RING0_BASE_LO) = 0x12350000u; reg(REG_RX_RING0_BASE_HI) = 1u;
	reg(REG_RX_RING0_CONS_PROD) = 0x00040004u; reg(REG_RX_RING0_SIZE) = 0x10u; reg(REG_RX_RING0_OPTIONS) = REG_RING_VALID;
	reg(REG_RING_INTR_MASK) = 0x00000003u;
	cioUpsb.onExtRead32 = [vsec](size_t off) -> uint32_t {
		if (vsec && off == vsec + PCIE2CIO_CMD) return cioCmdReg;
		if (vsec && off == vsec + PCIE2CIO_WRDATA) return cioWrData;
		if (vsec && off == vsec + PCIE2CIO_RDDATA) return cioRdData;
		return cioExtCfg.count((uint32_t)off) ? cioExtCfg[(uint32_t)off] : 0u;
	};
	cioUpsb.onExtWrite32 = [vsec](size_t off, uint32_t val) {
		if (vsec && off == vsec + PCIE2CIO_WRDATA) { cioWrData = val; return; }
		if (vsec && off == vsec + PCIE2CIO_CMD) {
			cioCmdReg = val;
			if (val & PCIE2CIO_CMD_START) {
				uint32_t sp = (val >> PCIE2CIO_CMD_CS_SHIFT) & 3u;
				uint32_t pt = (val >> PCIE2CIO_CMD_PORT_SHIFT) & 0x3fu;
				uint32_t idx = val & PCIE2CIO_CMD_INDEX_MASK;
				bool wr = (val & PCIE2CIO_CMD_WRITE) != 0;
				if (wr) {
					cioWrites.push_back({sp, pt, idx, cioWrData});
					if (sp == CFG_SWITCH) cioSw[idx] = cioWrData;
					else if (sp == CFG_PORT) cioPort[{pt, idx}] = cioWrData;
					else if (sp == CFG_HOPS) cioHops[{pt, idx}] = cioWrData;
					if (sp == CFG_SWITCH && pt == 0 && idx == AR_CIO_RESET_REG && (cioWrData & AR_CIO_RESET_BIT) && gOnCioReset)
						gOnCioReset(reg(REG_FW_STS));
				} else {
					if (sp == CFG_SWITCH) cioRdData = cioSw.count(idx) ? cioSw[idx] : 0u;
					else if (sp == CFG_PORT) cioRdData = cioPort.count({pt, idx}) ? cioPort[{pt, idx}] : 0u;
					else if (sp == CFG_HOPS) cioRdData = cioHops.count({pt, idx}) ? cioHops[{pt, idx}] : 0u;
					else cioRdData = 0u;
				}
				cioCmdReg &= ~PCIE2CIO_CMD_START;
			}
		}
	};
	net();
}
#endif
static void setup() {
	g.fn.txGetMD = [](TxCommand *t) -> IOMemoryDescriptor * { return &t->md; }; g.fn.txGetLength = [](TxCommand *t) -> uint64_t { return t->len; };
	g.fn.txSetLength = [](TxCommand *t, uint64_t l) { t->len = l; }; g.fn.txGetEOF = [](TxCommand *t) -> uint8_t { return t->eof; };
	g.fn.txSetEOF = [](TxCommand *t, uint8_t e) { t->eof = e; }; g.fn.txSetSOF = [](TxCommand *t, uint8_t e) { t->sof = e; };
	g.fn.rxGetMD = [](RxCommand *t) -> IOMemoryDescriptor * { return &t->md; }; g.fn.rxGetRecvLength = [](RxCommand *t) -> uint64_t { return t->len; };
	g.fn.rxGetEOF = [](RxCommand *t) -> uint8_t { return t->eof; };
	g.fn.cpCompleteCommand = [](ControlPath *, ConfigCommand *c, int st) { if (c == &carrier) { carrierDone = true; carrierStatus = st; } else { completions++; lastStatus = st; } };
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


// ---- Thunderbolt networking. A peer on link 1 / route 1 unless said otherwise.
struct tbx::Port { uint32_t num; uint64_t route; uint16_t maxIn = 0; int sets = 0; };
struct tbx::Path { Port *src, *dst; uint32_t srcHop, dstHop; };
static Port nhiPort {5, 0}, lane1 {1, 0}, lane3 {3, 0};
static Path tx1 {&nhiPort, &lane1, 1, 8}, rx1 {&lane1, &nhiPort, 9, 2};
static uint8_t U(uint8_t base, int i) { return (uint8_t)(base + i); }
static const uint8_t kPeer = 0x10, kPeer2 = 0x30, kIcm = 0x50, kApple = 0x70;
static uint8_t domainBase = kApple;
static void answerXd(uint8_t flags = 0) { IcmFrApproveXDomain r {}; r.hdr.code = ICM_APPROVE_XDOMAIN; r.hdr.flags = flags; icmFrame(PDF_ICM_RESP, &r, sizeof(r)); }
static void evPeer(uint8_t peer = kPeer, uint16_t li = 0x0301, uint32_t route = 1) { IcmFrEventXDomainConnected e {}; e.hdr.code = ICM_EVENT_XDOMAIN_CONNECTED; e.link_info = li;
	for (int i = 0; i < 16; i++) { e.remote_uuid[i] = U(peer, i); e.local_uuid[i] = U(kIcm, i); } e.local_route_lo = route; e.remote_route_lo = 1; icmFrame(PDF_ICM_EVENT, &e, sizeof(e)); }
static void evPeerGone(uint8_t peer = kPeer, uint32_t len = sizeof(IcmFrEventXDomainDisconnected)) { IcmFrEventXDomainDisconnected e {}; e.hdr.code = ICM_EVENT_XDOMAIN_DISCONNECTED; e.link_info = 1; for (int i = 0; i < 16; i++) e.remote_uuid[i] = U(peer, i); icmFrame(PDF_ICM_EVENT, &e, len); }
static thread_call_t bridgeCall, bridgeTimer;
static void netBoot();
static void net() { netBoot(); gNow += 60000000000ULL; }   // long after the boot: plain hot-plug
static bool runBridge() { bool p = bridgeCall->pending; run(bridgeCall); return p; }
static void netBoot() {                                  // what -tbxbridge resolves
	g.bridge = true;
	g.fn.rxSetEOF = [](RxCommand *r, uint8_t e) { r->eof = e; }; g.fn.rxSetRecvLength = [](RxCommand *r, uint64_t l) { r->len = l; };
	g.fn.ctrlGetLocalNode = [](Controller *) -> void * { return &nhiPort; }; g.fn.nodeGetDomainUUID = [](void *, uint8_t *u) { for (int i = 0; i < 16; i++) u[i] = U(domainBase, i); };
	g.fn.ctrlGetNHIPort = [](Controller *) { return &nhiPort; }; g.fn.pathGetSrcPort = [](Path *p) { return p->src; }; g.fn.pathGetDstPort = [](Path *p) { return p->dst; };
	g.fn.pathGetSrcHop = [](Path *p) { return p->srcHop; }; g.fn.pathGetDstHop = [](Path *p) { return p->dstHop; };
	g.fn.portGetRoute = [](Port *p) { return p->route; }; g.fn.portGetNumber = [](Port *p) { return p->num; };
	g.fn.portGetMaxInHop = [](Port *p) { return p->maxIn; }; g.fn.portSetMaxInHop = [](Port *p, uint16_t v) { p->maxIn = v; p->sets++; };
	reg(REG_CAPS) = 0x0001000c;                           // as on Alpine Ridge: 12 rings; the upper half is a version
	size_t before = gCalls.size(); if (!initBridge()) _exit(9); bridgeCall = gCalls[before]; bridgeTimer = gCalls[before + 1];
	gFirmware = [](uint8_t c) { if (c == ICM_DRIVER_READY) answerReady(); if (c == ICM_APPROVE_DEVICE) answerApprove(); if (c == ICM_APPROVE_XDOMAIN) answerXd(); };
	ready(); }
static void putUuid(uint8_t *b, uint32_t dw, uint8_t base) { for (int i = 0; i < 4; i++) { uint8_t h[4]; for (int k = 0; k < 4; k++) h[k] = U(base, 4 * i + k); wrBE(b + 4 * (dw + i), rdRaw(h)); } }
static bool hasUuid(const uint8_t *b, uint32_t dw, uint8_t base) { uint8_t e[16]; putUuid(e, 0, base); return !memcmp(b + 4 * dw, e, 16); }
// XDomain frame: protocol UUID, then `words` dwords filled with a pattern
template <class T> static T xd(uint8_t pdf, uint64_t route, const uint8_t proto[16], uint32_t words, uint32_t seq = 2) {
	T t; hdr(t.md.b, route, (words + 4) | seq << 27); for (int i = 0; i < 16; i += 4) wrBE(t.md.b + 12 + i, rdRaw(proto + i));
	for (uint32_t i = 0; i < words; i++) wrBE(t.md.b + 28 + 4 * i, 0xabcd0000 + i); t.len = 28 + 4 * words + 4; t.eof = pdf; return t; }
template <class T> static void sealX(T &t) { wrBE(t.md.b + t.len - 4, crc(t.md.b, (uint32_t)t.len - 4)); }
template <class T> static T disc(uint8_t pdf, uint32_t type, uint32_t words, uint64_t route = 1) { T t = xd<T>(pdf, route, kXdpUuid, words); wrBE(t.md.b + 28, type); sealX(t); return t; }
static const uint8_t kIpProto[16] {0x79, 0x8f, 0x58, 0x9e, 0x36, 0x16, 0x8a, 0x47, 0x97, 0xc6, 0x56, 0x64, 0xa9, 0x20, 0xc8, 0xdd};
template <class T> static bool sealed(T &t) { return rdBE(t.md.b + t.len - 4) == crc(t.md.b, (uint32_t)t.len - 4); }
static RxCommand hostReply(TxCommand &q) { return resp(1, 0, rdBE(q.md.b + 8), 0x15da8086); }
static IcmFrApproveXDomain approveSent() { IcmFrApproveXDomain r {}; if (lastIcm.size() == sizeof(r)) memcpy(&r, lastIcm.data(), sizeof(r)); return r; }
static bool approvedWith(uint16_t tp, uint16_t tr, uint16_t rp, uint16_t rr, uint8_t peer = kPeer) { auto r = approveSent(); bool id = true; for (int i = 0; i < 16; i++) id &= r.remote_uuid[i] == U(peer, i);
	return id && r.hdr.code == ICM_APPROVE_XDOMAIN && r.reserved == 0 && r.transmit_path == tp && r.transmit_ring == tr && r.receive_path == rp && r.receive_ring == rr; }
// any answer of the host router about itself names the NHI's adapter
static void hostAnswers(uint32_t port = 5, bool bad = false) { auto q = rd(0, ad(CFG_SWITCH, 0, 0, 1, 1)); onTransmit(cp, &B, &q); auto r = resp(1, 0, ad(CFG_SWITCH, port, 0, 1, 1), 0x15da8086, bad); onReceive(cp, &r); }
static TxCommand hopEntry(uint64_t route, uint32_t port, uint32_t off = 12) { TxCommand t; hdr(t.md.b, route, ad(CFG_HOPS, port, off, 2, 1)); wrBE(t.md.b + 12, 0x80000808); wrBE(t.md.b + 16, 0x01800301); t.len = 24; t.eof = PDF_WRITE; wrBE(t.md.b + 20, crc(t.md.b, 20)); return t; }
static Addr sentTo(TxCommand &t) { return Addr::decode(rdBE(t.md.b + 8)); }
static size_t boxes(uint32_t cmd) { size_t n = 0; for (auto c : mailboxCmds) n += c == cmd; return n; }
// after a wake: the firmware reports a peer that was there all along, the lanes go off and on, it reports it again
static void sleepWake() { icmBeforeSleep(); ensureIcmReady("wakeScan"); }
static void peerBack(uint8_t peer = kPeer) { evPeerGone(peer); evPeer(peer); }
// what the peer sends when it reads our properties or logs in, and what our own login looks like on the cable
static RxCommand peerAsks(uint8_t us) { auto r = disc<RxCommand>(PDF_XDOMAIN_REQ, XDP_PROPERTIES_REQUEST, 10); putUuid(r.md.b, 8, kPeer); putUuid(r.md.b, 12, us); sealX(r); return r; }
static RxCommand peerLogsIn(uint8_t us) { auto r = xd<RxCommand>(PDF_XDOMAIN_RESP, 1, kIpProto, 12); putUuid(r.md.b, 7, kPeer); putUuid(r.md.b, 11, us); sealX(r); return r; }
static bool weLogInAs(uint8_t us) { auto q = xd<TxCommand>(PDF_XDOMAIN_RESP, 1, kIpProto, 12); putUuid(q.md.b, 7, kApple); putUuid(q.md.b, 11, kPeer); sealX(q); onTransmit(cp, &A, &q); return hasUuid(q.md.b, 7, us) && sealed(q); }
// IOThunderboltPath::allocate() of 26.7.5 for a path that ends at a ring: start > end is 0xe00002bc
static bool ringAllowed(uint32_t ring) { return std::max(1u, ring) <= std::min({ring, 0x7ffu, (uint32_t)nhiPort.maxIn}); }
static void bothUp() { evPeer(); bridgePathActivated(&rx1); bridgePathActivated(&tx1); runBridge(); }
// IOThunderboltConfigReadCommand::processResponse() of 26.7.5: length, space, offset and sequence have to match, and
// outside the switch space the port too. What fails is dropped and the command runs into its timeout.
static bool appleTakes(uint32_t asked, RxCommand &r) { Addr q = Addr::decode(asked), a = Addr::decode(rdBE(r.md.b + 8));
	return r.eof == PDF_READ && sealed(r) && q.length == a.length && q.space == a.space && q.offset == a.offset && q.seq == a.seq && (q.space == CFG_SWITCH || q.port == a.port); }
// The router's answer to what was really sent: about itself it names the NHI, about an adapter that adapter.
struct Answer { bool taken; bool consumed; std::vector<uint32_t> data; RxCommand r; };
static Answer askRouter(uint64_t route, uint32_t asked, std::vector<uint32_t> hw, bool bad = false) { TxCommand q; hdr(q.md.b, route, asked); wrBE(q.md.b + 12, crc(q.md.b, 12)); q.len = 16; q.eof = PDF_READ; onTransmit(cp, &A, &q);
	Addr a = Addr::decode(rdBE(q.md.b + 8)); if (a.space == CFG_SWITCH) a.port = 5; uint32_t n = (uint32_t)hw.size(); RxCommand r; hdr(r.md.b, route, a.encode()); for (uint32_t i = 0; i < n; i++) wrBE(r.md.b + 12 + 4 * i, hw[i]);
	wrBE(r.md.b + 12 + 4 * n, crc(r.md.b, 12 + 4 * n)); if (bad) r.md.b[13] ^= 1; r.len = 16 + 4 * n; r.eof = PDF_READ; bool c = onReceive(cp, &r); Answer o {!c && appleTakes(asked, r), c, {}, r}; for (uint32_t i = 0; i < n; i++) o.data.push_back(rdBE(r.md.b + 12 + 4 * i)); return o; }
static bool writeShadowed(uint32_t space, uint32_t port, uint32_t off, std::vector<uint32_t> v, std::vector<uint32_t> hw) { int c = completions; uint32_t n = (uint32_t)v.size(); TxCommand t; hdr(t.md.b, 0, ad(space, port, off, n, 1)); for (uint32_t i = 0; i < n; i++) wrBE(t.md.b + 12 + 4 * i, v[i]);
	wrBE(t.md.b + 12 + 4 * n, crc(t.md.b, 12 + 4 * n)); t.len = 16 + 4 * n; t.eof = PDF_WRITE; onTransmit(cp, &A, &t); if (t.eof != PDF_READ) return false; Addr a = Addr::decode(rdBE(t.md.b + 8)); RxCommand r; hdr(r.md.b, 0, a.encode()); for (uint32_t i = 0; i < n; i++) wrBE(r.md.b + 12 + 4 * i, hw[i]);
	wrBE(r.md.b + 12 + 4 * n, crc(r.md.b, 12 + 4 * n)); r.len = 16 + 4 * n; r.eof = PDF_READ; return onReceive(cp, &r) && completions == c + 1 && lastStatus == 0; }
// Apple's hop entries (IOThunderboltPath::getPacketForPath) against a modelled hardware table
static uint32_t hopHw[64][64]; static uint32_t gSeq;
static bool hopWrite(uint32_t port, uint32_t off, uint32_t d0, uint32_t d1) { int c = completions; TxCommand t; hdr(t.md.b, 0, ad(CFG_HOPS, port, off, 2, ++gSeq & 3)); wrBE(t.md.b + 12, d0); wrBE(t.md.b + 16, d1); wrBE(t.md.b + 20, crc(t.md.b, 20)); t.len = 24; t.eof = PDF_WRITE;
	onTransmit(cp, &A, &t); if (t.eof == PDF_WRITE) { hopHw[port][off] = d0; hopHw[port][off + 1] = d1; return true; }
	RxCommand r; hdr(r.md.b, 0, ad(CFG_HOPS, port, off, 2, gSeq & 3)); wrBE(r.md.b + 12, hopHw[port][off]); wrBE(r.md.b + 16, hopHw[port][off + 1]); wrBE(r.md.b + 20, crc(r.md.b, 20)); r.len = 24; r.eof = PDF_READ; return onReceive(cp, &r) && completions == c + 1; }
static int pollForQNE(uint32_t port, uint32_t off) { for (int n = 0; n <= 0x31; n++) { TxCommand q; hdr(q.md.b, 0, ad(CFG_HOPS, port, off, 2, ++gSeq & 3)); wrBE(q.md.b + 12, crc(q.md.b, 12)); q.len = 16; q.eof = PDF_READ; onTransmit(cp, &B, &q);
	if (hopHw[port][off] >> 31) hopHw[port][off + 1] |= 1u << 28;    // the firmware's path still carries traffic
	RxCommand r; hdr(r.md.b, 0, ad(CFG_HOPS, port ? port : 5, off, 2, gSeq & 3)); wrBE(r.md.b + 12, hopHw[port][off]); wrBE(r.md.b + 16, hopHw[port][off + 1]); wrBE(r.md.b + 20, crc(r.md.b, 20)); r.len = 24; r.eof = PDF_READ; onReceive(cp, &r);
	if (!appleTakes(ad(CFG_HOPS, port, off, 2, gSeq & 3), r)) return -2;
	gNow += 100000; if (!(rdBE(r.md.b + 16) >> 28 & 1)) return n; } return -1; }

struct Check { const char *group, *name; std::function<bool()> f; };
// IOThunderboltCommandQueue as far as it matters: the list at +0x10 points to itself when it is empty.
struct Fifo { void *vtable = nullptr, *workLoop = nullptr, *first = &first, *last = &first; void *lock = nullptr; };
static_assert(offsetof(Fifo, first) == 0x10 && offsetof(Fifo, lock) == 0x20, "");
static int dmaObject; static void *dma; static void dmaStub() { dma = &dmaObject; g.fn.txGetDMACommand = [](TxCommand *) { return dma; }; g.fn.rxGetDMACommand = [](RxCommand *) { return dma; }; }
// what the plugin's wrapper around copyMapper() does; Apple's answer is `mapper`, asked counts how often it was needed
static int asked; static void *mapperOf(const void *queue, bool receive, void *mapper = nullptr) { if (bridgeNoMapper(queue, receive)) return nullptr; asked++; bridgeMapperSeen(queue, receive, mapper); return mapper; }
static int asks(const void *queue, bool receive, int n = 3) { asked = 0; for (int i = 0; i < n; i++) mapperOf(queue, receive); return asked; }
// A Linux computer with an approved path: it comes in on port 1 with HopID 8 and leads to ring 6 of adapter 5.
static Path rx8 {&lane1, &nhiPort, 8, 6};
static void way(uint32_t hop) { ready(); g.hostAdapter = 5; evPeer(); bridgePathActivated(&rx8); bridgePathActivated(&tx1); while (runBridge()) {} hopReg[{1, 2 * hop}] = 0x800e2806; hopWrites.clear(); }
static uint32_t lines() { uint32_t n = 0; while (laneLine(n)) n++; return n; }
static bool has(uint32_t i, const char *text) { const char *l = laneLine(i); return l && strstr(l, text); }
static void evDevice() { IcmFrEventDeviceConnected e {}; e.hdr.code = ICM_EVENT_DEVICE_CONNECTED; e.link_info = 0x0111; icmFrame(PDF_ICM_EVENT, &e, sizeof(e)); }
static void empty() { laneReg[1] = laneReg[2] = 0x1c14001c; }      // nothing plugged in
static void recordReady() { lcReg[0xff] = 0x00060500; lcReg[0x1a9] = 0x300001a0; ready(); }
static const uint8_t kDequeue26[56] {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x50, 0x49, 0x89, 0xfe, 0x48, 0x8b, 0x7f, 0x20, 0xe8, 0x42, 0x88, 0x90, 0xfd, 0x49, 0x8d, 0x7e, 0x10, 0x49, 0x8b, 0x5e, 0x10, 0x48, 0x39, 0xdf, 0x74, 0x37, 0x48, 0x8b, 0x43, 0x10, 0x48, 0x8b, 0x4b, 0x18, 0x48, 0x39, 0xf8, 0x48, 0x89, 0xc2, 0x49, 0x0f, 0x44, 0xd6, 0x48, 0x39, 0xf9};


#ifdef TBX_HAS_RTPC
// ---- The chip as macOS sees it, and what Apple's two drivers do with it (tbx_rtpc.cpp). Times are the drivers' own.
struct NhiDrv : IOService { uint8_t rest[0x200] {}; };
static_assert(sizeof(IOService) < 0xf0, "the byte at 0xf8 has to be in rest[]");
static IOPCIDevice rp05, pxsx, tbl1, tbl2, tbl3, tbtu; static IOService brR, brU, br1, br3, hal, xhc, ub2, ub3, disk; static NhiDrv nhiDrv;
static std::vector<std::pair<uint64_t, std::function<void()>>> rtAt; static std::vector<std::string> rtDid;
static IOService fbPanel, fbHdmi, fbDp, display; static OSData typePanel, typeHdmi, typeDp;
static bool rtUsbStuck, rtNhiStuck, rtNoWakeScan, rtAsleep; static int rtUndone; static bool rtUndoneLate, rtUndoneOff;   // the next sleeps of the timer that Apple takes back
static void after(uint32_t ms, std::function<void()> f) { rtAt.push_back({gNow + ms * 1000000ULL, f}); }
static uint32_t &length() { return *reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(&nhiDrv) + 0xf4); }   // us, Apple's
static uint64_t rtTimerAt;                                // when the timer was started last
static uint8_t &savings() { return reinterpret_cast<uint8_t *>(&nhiDrv)[0xf8]; }
static bool rtSaid(const char *t) { for (auto &l : gLogLines) if (l.find(t) != std::string::npos) return true; return false; }
static size_t rtCount(const char *t) { size_t n = 0; for (auto &d : rtDid) n += d == t; return n; }
static void bridges() { tbl3.power = tbtu.power; pxsx.power = rp05.power = tbl1.power || tbl3.power ? 2 : 0; }
static void rtTick() {
	mailboxModel();
	for (size_t i = 0; i < rtAt.size();) if (rtAt[i].first <= gNow) { auto f = rtAt[i].second; rtAt.erase(rtAt.begin() + i); f(); i = 0; } else i++;
	if (g.kickCall->pending && rtNoWakeScan && !rtAsleep) run(g.kickCall);
}
static void nhiAwake() { hal.power = 3; pci.power = tbl1.power = tbl2.power = 2; bridges(); if (rtAsleep) allOnes(false); rtAsleep = false; if (!rtNoWakeScan) { rtpcNhiAwake(); ensureIcmReady("wakeScan"); } }
static uint8_t &fired() { return reinterpret_cast<uint8_t *>(&nhiDrv)[0xf9]; }
static void nhiAsleep() { fired() = 1; rtpcNhiSleeping(&nhiDrv); fired() = 0; rtDid.push_back(g.icmState == IcmState::Unloaded ? "nhi off, icm unloaded" : "nhi off, icm loaded"); rtpcNhiPower(false); hal.power = pci.power = tbl1.power = tbl2.power = 0; bridges(); allOnes(true); rtAsleep = true; }
static void rtpcNet() {
	net(); g.rtpc.on = g.rtpc.nhiHook = g.rtpc.xhcHook = true; laneReg[1] = laneReg[2] = 0x1c14001c;
	pci.isA = rp05.isA = pxsx.isA = tbl1.isA = tbl2.isA = tbl3.isA = tbtu.isA = {"IOPCIDevice"};
	hal.isA = {"AppleThunderboltGenericHAL"}; nhiDrv.isA = {"AppleThunderboltNHIType3"}; xhc.isA = {"AppleUSBXHCIAR"}; ub2.isA = ub3.isA = {"AppleUSBHostPort"}; disk.isA = {"IOUSBHostDevice"};
	rp05.label = "RP05"; pxsx.label = "PXSX"; tbl1.label = "TBL1"; tbl2.label = "TBL2"; tbl3.label = "TBL3"; tbtu.label = "TBTU"; pci.label = "NHI0"; ub2.label = "UB21"; ub3.label = "UB31";
	rp05.kids = {&brR}; brR.kids = {&pxsx}; pxsx.kids = {&brU}; brU.kids = {&tbl1, &tbl2, &tbl3}; tbl1.kids = {&br1}; br1.kids = {&pci}; pci.kids = {&hal}; hal.kids = {&nhiDrv}; tbl3.kids = {&br3}; br3.kids = {&tbtu}; tbtu.kids = {&xhc}; xhc.kids = {&ub2, &ub3};
	pci.parentEntry = &br1; br1.parentEntry = &tbl1; tbl1.parentEntry = &brU; brU.parentEntry = &pxsx; pxsx.parentEntry = &brR; brR.parentEntry = &rp05;
	typePanel.b = {2, 0, 0, 0}; typeHdmi.b = {0, 8, 0, 0}; typeDp.b = {0, 4, 0, 0}; fbPanel.prop = &typePanel; fbHdmi.prop = &typeHdmi; fbDp.prop = &typeDp; display.isA = {"IODisplayConnect"};
	fbHdmi.kids = {&display}; gFramebuffers = {&fbPanel, &fbHdmi, &fbDp}; lcReg[0x13d] = 0x80c00057; lcReg[0x13f] = 0x0000700f;   // a display on HDMI, as on this machine
	ctrl.provider = &nhiDrv; nhiDrv.provider = &hal; hal.provider = &pci; hal.power = 3;
	g.fn.usbPortForcePower = [](void *p, uint32_t st, uint32_t ms) -> IOReturn { auto *port = (IOService *)p; rtDid.push_back(st ? "port on" : "port off");
		after(ms, [port, st] { port->power = st; if (rtUsbStuck) return; const bool any = ub2.power || ub3.power;
			if (!any && xhc.power) { rtpcXhcPower(0); xhc.power = tbtu.power = 0; bridges(); } if (any && !xhc.power) { rtpcXhcPower(1); xhc.power = tbtu.power = 2; bridges(); } }); return kIOReturnSuccess; };
	// 2026-12-31, 1662.894 s: woken as the timer fires, sleep() without its byte, HAL 3-0-3, and the timer starts anew.
	// Late: the byte was still there, so it slept as ours for a moment.
	static std::function<void()> timer; timer = [] { if (!savings()) return; if (!rtUndone) { nhiAsleep(); return; } if (rtUndone > 0) rtUndone--;
		if (rtUndoneLate) { fired() = 1; rtpcNhiSleeping(&nhiDrv); fired() = 0; rtpcNhiPower(false); hal.power = 0; allOnes(true); rtAsleep = true; after(200, nhiAwake); } else { rtpcNhiPower(true); rtpcNhiSleeping(&nhiDrv); rtpcNhiPower(!rtUndoneOff); hal.power = 0; after(200, [] { hal.power = 3; }); }
		rtTimerAt = gNow; after(length() / 1000, timer); };
	rtUndone = 0; rtUndoneLate = rtUndoneOff = false; length() = 10000000; g.rtpc.lengthKnown = true;
	g.fn.nhiStartPowerSavingsTimer = [](void *) { rtDid.push_back(savings() ? "timer" : "timer without the byte"); rtTimerAt = gNow; if (savings() && !rtNhiStuck) after(length() / 1000, timer); };
	g.fn.nhiExitPowerSavings = [](void *, bool) -> IOReturn { rtDid.push_back("exit"); rtpcNhiPower(true); if (rtAsleep) after(500, nhiAwake); return kIOReturnSuccess; };
	evConnected(true); run(g.evCall); evDisconnected(1, 1); run(g.evCall);   // a disk was in and is out again
	gOnSleep = rtTick; gLogLines.clear(); mailboxCmds.clear();
}
static thread_call_t rtCall() { return gCalls.back(); }
static bool rtRound(uint32_t what) { if (rtpcTrial(what) != kIOReturnSuccess) return false; run(rtCall()); return true; }
static bool rtLetGo() { for (OSObject *o : std::vector<OSObject *> {&rp05, &pxsx, &tbl1, &tbl2, &tbl3, &tbtu, &pci, &hal, &xhc, &ub2, &ub3}) if (o->refs != (o == &pci ? 1 : 0)) return false; return true; }
// ---- The board: a pin that forces the chip on, the root port with its link, the chip behind it (tbx_power.cpp).
// The firmware, asked as AcpiEvaluateObject() and AcpiGetHandle() of 26.7.5 are (read from their code): no handle means a
// path from the root, a path's parts have one to four characters, at most 7 arguments, a result needs 0x18 bytes of room.
static struct { std::function<int(const std::string &, std::vector<uint32_t>, uint32_t *)> onCall; std::function<bool(const std::string &)> has; } acpi; static int acpiOdd;
static bool acpiPath(void *h, const char *n) { if (h || !n || n[0] != '\\') { acpiOdd++; return false; } for (const char *s = n + 1;;) { const size_t k = strcspn(s, "."); if (k < 1 || k > 4) { acpiOdd++; return false; } if (!s[k]) return true; s += k + 1; } }
static int acpiEval(void *h, const char *n, AcpiList *l, AcpiBuffer *b) {
	if (!acpiPath(h, n)) return 0x1001; std::vector<uint32_t> a; if (l && (!l->count || l->count > 7)) acpiOdd++;
	for (uint32_t i = 0; l && i < l->count; i++) { if (l->at[i].type != 1) acpiOdd++; a.push_back((uint32_t)l->at[i].value); }
	uint32_t v = 0xdeadbeef; int r = acpi.onCall(n, a, &v); if (r) return r; if (!b) return 0;
	if (v == 0xdeadbeef) { b->length = 0; return 0; } const uint64_t room = b->length; b->length = 0x18; if (room < 0x18) return 0xb;
	memset(b->at, 0, 0x18); *(uint32_t *)b->at = 1; ((uint64_t *)b->at)[1] = v; return 0; }
static int acpiHandle(void *h, const char *n, void **out) { if (!acpiPath(h, n)) return 0x1001; if (!acpi.has(n)) return 5; *out = (void *)n; return 0; }
static std::map<std::string, uint32_t> fw; static std::vector<std::string> pw;   // what was asked of the firmware
static bool pin, linkOn, hidden; static uint32_t pmcsr, busReg, chipId; static int goneMs, linkMs, deadStarts; static bool keepsState, losesBuses, pinFails; static int clearsIn; static uint64_t cutAt, onAt;   // clearsIn: ms without power until the chip forgets
static size_t pwCount(const char *t) { size_t n = 0; for (auto &d : pw) n += d == t; return n; }
static const char *const kAsleep = "power off, all asleep", *const kAwake = "power off, NOT all asleep";
static bool everythingAsleep() { for (IOService *s : std::vector<IOService *> {&rp05, &pxsx, &tbl1, &tbl2, &tbl3, &tbtu, &pci, &hal, &xhc}) if (s->power) return false; return true; }
static void setPin(bool on) {
	(on ? onAt : cutAt) = gNow; pin = on; memset(gPads, 0, sizeof(gPads)); uint32_t v = 0x44000000u | on; memcpy(gPads + 0x600 + 3 * 0x10, &v, 4);
	if (!on && goneMs >= 0) after(goneMs, [] { if (!pin) { linkOn = false; if (!keepsState) after(clearsIn, [] { if (!pin) { lcReg[0x1a0] = 0x01003300; laneReg[1] = laneReg[2] = 0x1c18001c; } }); } });
	if (on && !linkOn) { if (deadStarts) deadStarts--; else after(linkMs, [] { if (pin) linkOn = true; }); }
}
static void cutNet() {
	rtpcNet(); pw.clear(); gPhys.clear(); hidden = keepsState = losesBuses = pinFails = false; goneMs = 1500; clearsIn = 0; linkMs = 200; deadStarts = 0; linkOn = true; pmcsr = 0x8000; busReg = 0x006f0100; chipId = 0x15d38086; setPin(true);
	lcReg[0x1a0] = 0x0100b303; acpiOdd = 0; g.fn.acpiEvaluate = acpiEval; g.fn.acpiGetHandle = acpiHandle; acpi.has = [](const std::string &n) { return n == "\\_SB.TBFP" || n == "\\_GPE.TINI"; };
	fw = {{"\\TBTS", 1}, {"\\RPS0", 5}, {"\\RPT0", 1}, {"\\FPG0", 0x03040003}, {"\\FP0L", 1}, {"\\CPG0", 0x03040024}, {"\\RPN0", 1}, {"\\SOHP", 1}};
	acpi.onCall = [](const std::string &n, std::vector<uint32_t> a, uint32_t *r) -> int {
		if (n == "\\_SB.TBFP") { if (a.size() != 2 || a[1] != 1) { pw.push_back("wrong switch"); return kIOReturnSuccess; } pw.push_back(a[0] ? "power on" : everythingAsleep() ? kAsleep : kAwake); if (pinFails && !a[0]) return 0x300a; setPin(a[0]); return 0; }
		if (n == "\\_GPE.TINI") { pw.push_back(a == std::vector<uint32_t> {0, 5, 1, 0} ? "system up" : "system up, wrong"); hidden = false; return kIOReturnSuccess; }
		if (n == "\\_SB.GADR") { *r = 0xfd6e0000 + (a[1] == 2 ? 0x600 : 0x100); return a[0] == 4 ? 0 : 0x300a; }
		if (n == "\\_SB.GGOV") { *r = pin; return a[0] == fw["\\FPG0"] ? 0 : 0x300a; }
		auto f = fw.find(n); if (f == fw.end()) return 5; *r = f->second; return 0; };
	rp05.onExtRead32 = [](size_t o) -> uint32_t { return o == 0x40 ? 0x0142a010 : o == 0x50 ? 0x50430000u | (linkOn ? 1u << 29 : 0) : o == 0x58 ? 0x01480000 : o == 0xa0 ? 0xc8030001 : o == 0xa4 ? pmcsr : o == 0x18 ? busReg : 0xffffffffu; };
	rp05.onExtWrite32 = [](size_t o, uint32_t v) { if (o == 0xa4) { if (v & 0x8000) pw.push_back("status cleared"); if ((pmcsr & 3) && !(v & 3) && losesBuses) busReg = 0; pmcsr = (pmcsr & 0x8000) | (v & 3); } else if (o == 0x18) busReg = v; else pw.push_back("other write"); };
	pxsx.onExtRead32 = [](size_t o) -> uint32_t { return o == 0 && linkOn && !(pmcsr & 3) && (busReg & 0xffffff) == 0x6f0100 && !hidden ? chipId : 0xffffffffu; };
	pxsx.onExtWrite32 = [](size_t, uint32_t) { pw.push_back("chip written"); };
	auto old = g.fn.nhiExitPowerSavings; static decltype(old) wake; wake = old;
	g.fn.nhiExitPowerSavings = [](void *p, bool b) -> IOReturn { pw.push_back(linkOn && pin ? "woken" : "woken DEAD"); return wake(p, b); };
	static decltype(g.fn.usbPortForcePower) ports; ports = g.fn.usbPortForcePower;
	g.fn.usbPortForcePower = [](void *p, uint32_t st, uint32_t ms) -> IOReturn { if (st && !(linkOn && pin)) pw.push_back("woken DEAD"); return ports(p, st, ms); };
}
// ---- The automatic cut: time goes by and every thread call comes when it is due. The round itself runs in one go; what
// happens meanwhile comes from gOnSleep, as above.
static void live(uint32_t ms) { for (const uint64_t end = gNow + ms * 1000000ULL; gNow < end;) { IOSleep(100); for (size_t i = 0; i < gCalls.size(); i++) if (gCalls[i] != g.publishCall && gCalls[i] != g.kickCall && gCalls[i]->pending && gCalls[i]->at <= gNow) run(gCalls[i]); } }
static void autoNet(bool on = true) { cutNet(); lcReg[0xff] = 0x00060500; if (!rtpcListen()) _exit(9); gAcks.clear(); if (on) rtpcSetAutomatic(true); gLogLines.clear(); }
static void pcIn() { bothUp(); run(g.evCall); while (runBridge()) {} }
static void pcOut() { evPeerGone(); run(g.evCall); while (runBridge()) {} bridgePathDeactivating(&rx1); bridgePathDeactivating(&tx1); while (runBridge()) {} }
static void diskIn() { evConnected(true); run(g.evCall); }
static void diskOut() { evDisconnected(1, 1); run(g.evCall); }
static void tick() { g.publishCall->pending = true; run(g.publishCall); }
static void ticks(uint32_t ms) { for (const uint64_t end = gNow + ms * 1000000ULL; gNow < end;) { live(5000); tick(); } }   // as on the Mac: looked at every five seconds
static size_t said(const char *t) { size_t n = 0; for (auto &l : gLogLines) n += l.find(t) != std::string::npos; return n; }
static bool state(const char *t) { return !strcmp(rtpcAutoState(), t); }
static IOPowerStateChangeNotification note; static int ref;
static bool tell(uint32_t type) { note = {&ref, 77, 0, 0}; return gSystem(nullptr, nullptr, type, nullptr, &note, sizeof(note)) == kIOReturnSuccess; }
static void devNet(bool on) { autoNet(); g.rtpc.device = false; if (on && rtpcSetDevices(true) != kIOReturnSuccess) _exit(9); }   // nothing was in since the start
static void diskUsed() { lcReg[0x1a0] = 0x0100b303; diskIn(); live(5000); }
static bool toldIdle(uint32_t type);
static const std::vector<std::string> kOneCut {kAsleep, "power on", "woken"};
static const std::vector<std::string> kTwoCuts {kAsleep, "power on", "woken", kAsleep, "power on", "woken"};
static uint64_t ms(uint64_t from, uint64_t to) { return (to - from) / 1000000ULL; }
static bool about(uint64_t v, uint64_t want, uint64_t more = 600) { return v >= want && v <= want + more; }
static bool rtAllBack() { return hal.power == 3 && xhc.power >= 2 && ub2.power == 3 && ub3.power == 3 && pxsx.power == 2 && rp05.power == 2 && !savings() && !g.rtpc.hold && !g.rtpc.entering && g.rtpc.phase == RtpcIdle && g.icmState == IcmState::Ready; }
static bool noCut() { return !pwCount(kAsleep) && !pwCount(kAwake) && !pwCount("power on") && !pwCount("woken DEAD") && rtAllBack() && length() == 10000000 && !g.rtpc.cuts; }
// The mailbox command `bad` fails during the round: nothing is cut. Later it works again, and so does the cut.
static bool unconfirmed(uint32_t bad) { autoNet(); static uint32_t which; which = bad; gMailboxFails = [](uint32_t c) { return c == which; }; pcIn(); pcOut(); live(24000); const bool r = noCut() && rtSaid("did not confirm that it is unloaded") && g.rtpc.dirty && !g.rtpc.stopped; gMailboxFails = nullptr; live(60000); return r && pwCount(kAsleep) == 1 && g.rtpc.cuts == 1 && rtAllBack(); }
static bool toldIdle(uint32_t type) { autoNet(); pcIn(); pcOut(); live(3000); const uint64_t t = gNow; if (!tell(type) || gNow != t || note.returnValue != (type == kIOMessageSystemWillSleep ? 0 : 77)) return false; live(60000); if (!pw.empty() || !rtDid.empty() || !gAcks.empty() || rtpcTrial(7) != kIOReturnNotReady) return false; tell(kIOMessageSystemWillNotSleep); live(60000); return pw == kOneCut && gAcks.empty(); }
#endif

static std::vector<Check> checks {
#ifdef TBX_HAS_RTPC
 {"rtpc", "both: each driver says RTPC(0) and (1) once, the bridges follow, everything is back", [] { rtpcNet(); bool r = rtRound(3); return r && g.rtpc.result == RtpcOk && g.rtpc.nhiOff == 1 && g.rtpc.nhiOn == 1 && g.rtpc.xhcOff == 1 && g.rtpc.xhcOn == 1 && rtSaid("PXSX power state before 2, lowest 0, now 2") && rtSaid("RP05 power state before 2, lowest 0") && rtAllBack() && rtLetGo(); }},
 {"rtpc", "the ICM is unloaded right before the NHI sleeps and shakes hands once after it", [] { rtpcNet(); size_t n = sent(ICM_DRIVER_READY); rtRound(3); return rtCount("nhi off, icm unloaded") == 1 && mbox(NHI_MAILBOX_DRV_UNLOADS) && sent(ICM_DRIVER_READY) == n + 1; }},
 {"rtpc", "1: the Thunderbolt driver and the ICM are left alone, its byte too", [] { rtpcNet(); savings() = 0; bool r = rtRound(1); return r && g.rtpc.result == RtpcOk && !rtCount("timer") && !rtCount("exit") && !mbox(NHI_MAILBOX_DRV_UNLOADS) && rtCount("port off") == 2 && rtCount("port on") == 2 && rtAllBack(); }},
 {"rtpc", "2: the USB ports are left alone, the shared bridge stays up", [] { rtpcNet(); bool r = rtRound(2); return r && g.rtpc.result == RtpcOk && !rtCount("port off") && !rtCount("port on") && rtSaid("PXSX power state before 2, lowest 2") && rtSaid("NHI0 power state before 2, lowest 0") && !savings() && g.icmState == IcmState::Ready; }},
 {"rtpc", "USB-C controller stays up: the other one is not touched, the ports come back on", [] { rtpcNet(); rtUsbStuck = true; rtRound(3); return g.rtpc.result == RtpcTrouble && !rtCount("timer") && !mbox(NHI_MAILBOX_DRV_UNLOADS) && ub2.power == 3 && ub3.power == 3 && rtLetGo(); }},
 {"rtpc", "Apple's timer never comes: given up, byte cleared; a late sleep unloads nothing", [] { rtpcNet(); rtNhiStuck = true; uint64_t t = gNow; rtRound(2); bool bounded = gNow - t < 90000000000ULL; rtpcNhiSleeping(&nhiDrv); return bounded && g.rtpc.result == RtpcTrouble && !savings() && rtCount("exit") == 1 && !mbox(NHI_MAILBOX_DRV_UNLOADS) && g.icmState == IcmState::Ready; }},
 {"rtpc", "no wake scan afterwards: the kick does the handshake", [] { rtpcNet(); rtNoWakeScan = true; bool r = rtRound(3); return r && g.icmState == IcmState::Ready && g.rtpc.result == RtpcOk; }},
 {"rtpc", "the NHI does not come back: said, USB is switched on all the same, no lock left behind", [] { rtpcNet(); g.fn.nhiExitPowerSavings = [](void *, bool) -> IOReturn { rtpcNhiPower(true); return kIOReturnSuccess; }; uint64_t t = gNow; rtRound(3); return gNow - t < 180000000000ULL && g.rtpc.result == RtpcTrouble && rtSaid("Thunderbolt controller did NOT come back") && ub2.power == 3 && !g.rtpc.hold && g.rtpc.phase == RtpcIdle && rtLetGo(); }},
 {"rtpc", "nobody talks to the NHI while it sleeps", [] { rtpcNet(); static size_t n; static uint32_t k; static bool quiet; quiet = true; n = sent(ICM_DRIVER_READY); k = (uint32_t)g.stats.kicks;
	gOnSleep = [] { rtTick(); if (rtAsleep) { g.kickCall->pending = true; run(g.kickCall); quiet &= g.kickCall->pending && !ensureIcmReady("rescan") && sent(ICM_DRIVER_READY) == n && g.stats.kicks == k; } }; rtRound(3); return quiet && g.rtpc.result == RtpcOk && !rtSaid("all-ones"); }},
 {"rtpc", "system sleep in the middle: said, ports back on, ICM as after any sleep", [] { rtpcNet(); static bool slept; slept = false;
	gOnSleep = [] { rtTick(); if (rtAsleep && !slept) { slept = true; g.fn.nhiExitPowerSavings(&nhiDrv, true); nhiAwake(); rtAt.clear(); icmBeforeSleep(); rtpcNhiAwake(); ensureIcmReady("wakeScan"); } }; rtRound(3); return slept && g.rtpc.result == RtpcTrouble && rtAllBack() && rtLetGo(); }},
 {"rtpc", "shutdown in the middle: nothing is switched on again", [] { rtpcNet(); gOnSleep = [] { rtTick(); if (rtAsleep) g.shutdown = true; }; rtRound(3); return !rtCount("port on") && !rtCount("exit") && rtLetGo(); }},
 {"rtpc", "an ordinary system sleep is not taken for ours", [] { rtpcNet(); fired() = 1; rtpcNhiSleeping(&nhiDrv); rtpcNhiPower(false); rtpcNhiPower(true); return !mbox(NHI_MAILBOX_DRV_UNLOADS) && !g.rtpc.nhiOff && !g.rtpc.hold; }},
 {"rtpc", "refused, nothing touched: lane in use, USB device, computer there, wrong number", [] { rtpcNet(); laneReg[2] = 0x0824003c; bool lane = rtpcTrial(3) == kIOReturnBusy; laneReg[2] = 0x1c14001c; ub3.kids = {&disk}; bool usb = rtpcTrial(3) == kIOReturnBusy; ub3.kids.clear(); evPeer(); bool peer = rtpcTrial(3) == kIOReturnBusy; return lane && usb && peer && rtpcTrial(0) == kIOReturnBadArgument && rtpcTrial(4) == kIOReturnBadArgument && rtDid.empty() && rtLetGo() && g.rtpc.phase == RtpcIdle; }},
 {"rtpc", "refused, nothing touched: USB only, DP only, both (dock)", [] { rtpcNet(); auto no = [](const char *why) { gLogLines.clear(); return rtpcTrial(3) == kIOReturnBusy && rtSaid(why); };
	ub2.kids = {&disk}; bool usb2 = no("a USB device is on it"); ub2.kids.clear(); fbDp.kids = {&display}; bool dp = no("a DP display is on it"); ub3.kids = {&disk}; bool both = no("a USB device is on it"); ub3.kids.clear(); fbDp.kids.clear(); return usb2 && dp && both && rtDid.empty() && rtLetGo() && rtpcTrial(3) == kIOReturnSuccess; }},
 {"rtpc", "only after Thunderbolt: never used or partner still there: refused; computer in and out: allowed", [] { rtpcNet(); g.rtpc.tbt = TbtNone; bool never = rtpcTrial(3) == kIOReturnBusy && rtSaid("its last use was not Thunderbolt"); evConnected(true); run(g.evCall); bool there = rtpcTrial(3) == kIOReturnBusy; evDisconnected(1, 1); run(g.evCall); bool disk1 = rtRound(1); g.rtpc.tbt = TbtNone; evPeer(); run(g.evCall); bool pc = rtpcTrial(3) == kIOReturnBusy; evPeerGone(); run(g.evCall); while (runBridge()) {} return never && there && disk1 && pc && rtRound(1) && g.rtpc.result == RtpcOk; }},
 {"rtpc", "USB or DP on the connector after Thunderbolt alone: no trial, also when it is empty again", [] { rtpcNet(); auto used = [](IOService &where, IOService &what) { g.rtpc.tbt = TbtGone; where.kids = {&what}; run(g.publishCall); bool on = g.rtpc.tbt == TbtOther && rtpcTrial(3) == kIOReturnBusy; where.kids.clear(); on &= rtpcTrial(3) == kIOReturnBusy; g.publishCall->pending = true; run(g.publishCall); return on && g.rtpc.tbt == TbtNone && rtpcTrial(3) == kIOReturnBusy; }; g.publishCall->pending = true; run(g.publishCall); bool stays = g.rtpc.tbt == TbtGone;
	g.publishCall->pending = true; bool usb = used(ub3, disk); g.publishCall->pending = true; bool dp = used(fbDp, display); return stays && usb && dp && rtDid.empty() && rtLetGo() && g.rtpc.phase == RtpcIdle; }},
 {"rtpc", "a system sleep takes the permission away, our own round does not", [] { rtpcNet(); bool two = rtRound(3) && rtRound(3) && g.rtpc.result == RtpcOk; icmBeforeSleep(); rtpcNhiAwake(); ensureIcmReady("wakeScan"); return two && rtpcTrial(3) == kIOReturnBusy; }},
 {"rtpc", "a DP display comes while both are down: noticed at once, everything back", [] { rtpcNet(); static uint64_t at, back; at = back = 0; gOnSleep = [] { rtTick(); if (rtAsleep && !at) { at = gNow; fbDp.kids = {&display}; } if (at && !back && rtCount("exit")) back = gNow; }; rtRound(3); return at && back && back - at < 1500000000ULL && g.rtpc.result == RtpcTrouble && rtSaid("a DP display came") && rtAllBack() && rtLetGo(); }},
 {"rtpc", "refused: a plug nobody announces, values never seen, registers silent", [] { rtpcNet(); auto no = [](uint32_t a, uint32_t b) { lcReg[0x13d] = a; lcReg[0x13f] = b; return rtpcTrial(3) == kIOReturnBusy; }; bool plug = no(0x80c30257, 0x704c), one = no(0x80c30250, 0x700f), other = no(0x80c00057, 0x704c), change = no(0x80c01857, 0x700f), odd = no(0, 0), ones = no(~0u, ~0u);
	lcReg[0x13d] = 0x80c00010; lcReg[0x13f] = 0x700f; recordSilent = true; bool silent = rtpcTrial(3) == kIOReturnBusy; recordSilent = false; return plug && one && other && change && odd && ones && silent && rtDid.empty() && rtLetGo() && rtpcTrial(3) == kIOReturnSuccess; }},
 {"rtpc", "refused: DP output unknown (none there, or one without a type); HDMI alone does not matter", [] { rtpcNet(); gFramebuffers = {&fbPanel, &fbHdmi}; bool none = rtpcTrial(3) == kIOReturnBusy; gFramebuffers.clear(); bool empty = rtpcTrial(3) == kIOReturnBusy; static IOService odd; gFramebuffers = {&fbDp, &odd}; bool untyped = rtpcTrial(3) == kIOReturnBusy; gFramebuffers = {&fbPanel, &fbHdmi, &fbDp}; return none && empty && untyped && rtDid.empty() && rtRound(3) && g.rtpc.result == RtpcOk; }},
 {"rtpc", "DP or a plug arrives while the USB half runs: Thunderbolt half left out, ports back on", [] { rtpcNet(); gOnSleep = [] { rtTick(); if (!xhc.power) fbDp.kids = {&display}; }; rtRound(3); bool dp = g.rtpc.result == RtpcTrouble && !rtCount("timer") && ub3.power == 3; fbDp.kids.clear(); rtDid.clear(); gOnSleep = [] { rtTick(); if (!xhc.power) lcReg[0x13d] = 0x80c30257; }; rtRound(3); return dp && g.rtpc.result == RtpcTrouble && !rtCount("timer") && ub3.power == 3 && !mbox(NHI_MAILBOX_DRV_UNLOADS) && rtLetGo(); }},
 {"rtpc", "refused: no -tbxrtpc, ICM not ready, unknown driver, chip not found", [] { rtpcNet(); g.rtpc.on = false; bool off = rtpcTrial(3) == kIOReturnNotReady; g.rtpc.on = true; auto t = g.fn.nhiStartPowerSavingsTimer; g.fn.nhiStartPowerSavingsTimer = nullptr; bool drv = rtpcTrial(2) == kIOReturnUnsupported; g.fn.nhiStartPowerSavingsTimer = t; xhc.isA = {"AppleUSBXHCI"}; bool chip = rtpcTrial(3) == kIOReturnNotFound; xhc.isA = {"AppleUSBXHCIAR"}; icmBeforeSleep(); return off && drv && chip && rtpcTrial(3) == kIOReturnNotReady && rtDid.empty() && rtLetGo(); }},
 {"rtpc", "one round at a time", [] { rtpcNet(); bool first = rtpcTrial(3) == kIOReturnSuccess; bool second = rtpcTrial(1) == kIOReturnBusy; run(rtCall()); return first && second && g.rtpc.what == 3 && g.rtpc.result == RtpcOk && rtRound(3) && g.rtpc.result == RtpcOk; }},
 {"cut", "7: off only when all sleep, on again and answering before anyone is woken, chip fresh, all back", [] { cutNet(); bool r = rtRound(7); return r && g.rtpc.result == RtpcOk && pw == std::vector<std::string> {kAsleep, "power on", "woken"} && rtSaid("the chip started afresh") && rtSaid("The chip's power WILL be cut") && rtAllBack() && rtLetGo() && !acpiOdd; }},
 {"cut", "a round asks the firmware only what Apple's ACPI takes; no answer, or none that is a number, is none", [] { cutNet(); hidden = false; static bool once; once = false; gOnSleep = [] { rtTick(); if (!linkOn && !once) once = hidden = true; }; bool all = rtRound(7) && pwCount("system up") == 1 && !acpiOdd; cutNet(); auto old = acpi.onCall; acpi.onCall = [old](const std::string &n, std::vector<uint32_t> a, uint32_t *r) { return n == "\\FPG0" ? 0 : old(n, a, r); }; bool none = rtpcTrial(7) == kIOReturnUnsupported && rtSaid("cannot be read"); gLogLines.clear(); rtpcTrial(8); none &= rtSaid("FPG0 cannot be read (-2)"); cutNet(); g.fn.acpiEvaluate = [](void *, const char *, AcpiList *, AcpiBuffer *b) { *(uint32_t *)b->at = 2; ((uint64_t *)b->at)[1] = 1; return 0; }; return all && none && rtpcTrial(7) == kIOReturnUnsupported && rtSaid("cannot be read") && pw.empty(); }},
 {"cut", "without the ACPI driver 1 to 3 still run, 7 and 8 do no harm", [] { cutNet(); g.fn.acpiEvaluate = nullptr; g.fn.acpiGetHandle = nullptr; bool r = rtRound(3) && g.rtpc.result == RtpcOk; gLogLines.clear(); r &= rtpcTrial(7) == kIOReturnUnsupported && rtpcTrial(8) == kIOReturnSuccess && rtSaid("TBTS cannot be read (-1)"); return r && pw == std::vector<std::string> {"woken"}; }},
 {"cut", "it stays off for the time it is told and gets three seconds before it is asked", [] { cutNet(); static uint64_t off, on, asked; off = on = asked = 0; auto old = pxsx.onExtRead32; gOnSleep = [] { rtTick(); if (!linkOn && !off) off = gNow; if (off && linkOn && !on) on = gNow; }; pxsx.onExtRead32 = [old](size_t o) { if (on && !asked) asked = gNow; return old(o); }; rtRound(7); return on - off >= 1000000000ULL && on - off < 1500000000ULL && asked - on >= 2900000000ULL && g.rtpc.result == RtpcOk; }},
 {"cut", "1, 2, 3 and 8 never touch the switch; 4, 5, 6, 9 and 15 are no rounds", [] { cutNet(); bool r = rtRound(1) && rtRound(2) && rtRound(3) && rtpcTrial(8) == kIOReturnSuccess; for (uint32_t w : {4u, 5u, 6u, 9u, 12u, 15u, ~0u}) r &= rtpcTrial(w) == kIOReturnBadArgument; return r && !pwCount(kAsleep) && !pwCount(kAwake) && !pwCount("power on"); }},
 {"cut", "the chip keeps its power: given up in time, switch on again, everything back", [] { cutNet(); goneMs = -1; uint64_t t = gNow; rtRound(7); return gNow - t < 120000000000ULL && g.rtpc.result == RtpcTrouble && rtSaid("the chip is still there") && pwCount("power on") == 1 && pwCount("woken") == 1 && rtAllBack() && rtLetGo(); }},
 {"cut", "the firmware refuses the switch: on again, everything back", [] { cutNet(); pinFails = true; rtRound(7); return g.rtpc.result == RtpcTrouble && pin && pwCount("power on") == 1 && rtAllBack() && rtLetGo(); }},
 {"cut", "no link afterwards: tried twice, then nobody is woken, no handshake, no further round", [] { cutNet(); deadStarts = 2; size_t n = sent(ICM_DRIVER_READY); rtRound(7); g.kickCall->pending = true; run(g.kickCall); return g.rtpc.result == RtpcLost && pwCount("power on") == 2 && pin && !pwCount("woken") && !pwCount("woken DEAD") && !rtCount("port on") && g.rtpc.hold && !g.rtpc.entering && !savings() && sent(ICM_DRIVER_READY) == n && rtSaid("restart the Mac") && rtpcTrial(3) != kIOReturnSuccess && rtpcTrial(7) != kIOReturnSuccess && rtpcTrial(8) != kIOReturnSuccess && rtLetGo() && g.rtpc.phase == RtpcIdle; }},
 {"cut", "the link comes at the second try: fine", [] { cutNet(); deadStarts = 1; rtRound(7); return g.rtpc.result == RtpcOk && pwCount("power on") == 2 && !pwCount("woken DEAD") && rtAllBack(); }},
 {"cut", "a chip that waits for the system is told once, then answers", [] { cutNet(); static bool once; once = false; gOnSleep = [] { rtTick(); if (!linkOn && !once) once = hidden = true; }; rtRound(7); return once && g.rtpc.result == RtpcOk && pwCount("system up") == 1 && !pwCount("system up, wrong") && rtAllBack(); }},
 {"cut", "it answers as another chip: not woken", [] { cutNet(); gOnSleep = [] { rtTick(); if (!linkOn) chipId = 0x15d28086; }; rtRound(7); return g.rtpc.result == RtpcLost && !pwCount("woken") && !pwCount("woken DEAD"); }},
 {"cut", "one device does not go down: the switch is not touched", [] { cutNet(); gOnSleep = [] { rtTick(); tbl2.power = 2; }; rtRound(7); return g.rtpc.result == RtpcTrouble && rtSaid("not everything is off") && !pwCount(kAsleep) && !pwCount(kAwake) && !pwCount("power on") && rtCount("exit") == 1 && rtLetGo(); }},
 {"cut", "the root port hides its link while it sleeps: the switch is not touched", [] { cutNet(); auto old = rp05.onExtRead32; rp05.onExtRead32 = [old](size_t o) { return o == 0x50 && !rp05.power ? ~0u : old(o); }; rtRound(7); return g.rtpc.result == RtpcTrouble && rtSaid("does not show its link") && !pwCount(kAsleep) && rtAllBack(); }},
 {"cut", "a sleeping root port is opened first, lost bus numbers are put back, its status is left alone", [] { cutNet(); losesBuses = true; gOnSleep = [] { rtTick(); if (!rp05.power && !linkOn) pmcsr |= 3; }; rtRound(7); return g.rtpc.result == RtpcOk && busReg == 0x006f0100 && !(pmcsr & 3) && !pwCount("status cleared") && !pwCount("other write") && !pwCount("chip written"); }},
 {"cut", "the link went but the chip knows everything: not called a success", [] { cutNet(); keepsState = true; rtpcSetOff(3000); rtRound(7); return g.rtpc.result == RtpcTrouble && rtSaid("no real power cut") && rtAllBack(); }},
 {"cut", "refused, nothing touched: settings of another board, no method, pin not an output or not on", [] { cutNet(); auto no = [](const char *why) { gLogLines.clear(); bool r = rtpcTrial(7) == kIOReturnUnsupported && rtSaid(why) && g.rtpc.result == RtpcRefused && g.rtpc.phase == RtpcIdle && rtLetGo(); cutNet(); return r; };
	fw["\\TBTS"] = 0; bool a = no("another port"); fw["\\RPS0"] = 4; bool b = no("another port"); fw["\\FPG0"] = 0; bool c = no("not an output"); fw.erase("\\FP0L"); bool d = no("cannot be read"); acpi.has = [](const std::string &n) { return n == "\\_SB.TBFP"; }; bool e = no("no such method"); g.fn.acpiEvaluate = nullptr; bool f = no("not the known one"); g.fn.acpiGetHandle = nullptr; f &= no("not the known one");
	gPads[0x631] = 1; bool h = no("not an output"); gPads[0x631] = 4; bool i = no("not an output"); pin = false; bool j = no("not forced on"); fw["\\FP0L"] = 2; bool k = no("not an output"); linkOn = false; bool l = no("no link"); chipId = 0xffffffff; bool m = no("does not show its ID"); bool n = rtDid.empty() && pw.empty();
	return a && b && c && d && e && f && h && i && j && k && l && m && n && rtRound(7) && g.rtpc.result == RtpcOk; }},
 {"cut", "only the PCH's registers are ever mapped", [] { cutNet(); auto old = acpi.onCall; acpi.onCall = [old](const std::string &n, std::vector<uint32_t> a, uint32_t *r) { int e = old(n, a, r); if (n == "\\_SB.GADR") *r = 0x1000; return e; }; bool r = rtpcTrial(7) == kIOReturnUnsupported && gPhys.empty(); rtpcTrial(8); r &= gPhys.empty(); acpi.onCall = old; rtpcTrial(8); for (uint64_t p : gPhys) r &= p == 0xfd6e0000; return r && !gPhys.empty(); }},
 {"cut", "refused as before: something plugged in, last use not Thunderbolt", [] { cutNet(); fbDp.kids = {&display}; bool dp = rtpcTrial(7) == kIOReturnBusy; fbDp.kids.clear(); ub3.kids = {&disk}; bool usb = rtpcTrial(7) == kIOReturnBusy; ub3.kids.clear(); g.rtpc.tbt = TbtNone; bool last = rtpcTrial(7) == kIOReturnBusy; return dp && usb && last && pw.empty() && rtDid.empty(); }},
 {"cut", "a display comes while the chip is off: power back first, then everything", [] { cutNet(); gOnSleep = [] { rtTick(); if (!linkOn) fbDp.kids = {&display}; }; rtRound(7); return rtSaid("a DP display came") && g.rtpc.result == RtpcTrouble && pw == std::vector<std::string> {kAsleep, "power on", "woken"} && rtAllBack(); }},
 {"cut", "system sleep while the chip is off: power back at once", [] { cutNet(); static uint64_t at; at = 0; auto old = acpi.onCall; static uint64_t onAt; onAt = 0; acpi.onCall = [old](const std::string &n, std::vector<uint32_t> a, uint32_t *r) { if (n == "\\_SB.TBFP" && a[0]) onAt = gNow; return old(n, a, r); }; gOnSleep = [] { rtTick(); if (!linkOn && !at) { at = gNow; g.powerEpoch++; } }; rtRound(7); return at && onAt - at < 300000000ULL && pwCount("woken") == 1 && !pwCount("woken DEAD") && g.rtpc.result == RtpcTrouble && rtLetGo(); }},
 {"cut", "shutdown while the chip is off: the switch is put back, nobody is woken", [] { cutNet(); gOnSleep = [] { rtTick(); if (!linkOn) g.shutdown = true; }; rtRound(7); return pin && pwCount("power on") == 1 && !pwCount("woken") && !pwCount("woken DEAD") && !rtCount("port on") && rtLetGo(); }},
 {"cut", "8 reads only, also with something plugged in, and says what it finds", [] { cutNet(); laneReg[2] = 0x0824003c; fbDp.kids = {&display}; ub3.kids = {&disk}; bool r = rtpcTrial(8) == kIOReturnSuccess; return r && rtSaid("power switch usable") && rtSaid("FPG0 = 03040003, pad 44000001") && rtSaid("TBTS = 1") && rtSaid("TWIN cannot be read (5)") && !acpiOdd && rtSaid("chip 15d38086") && pw.empty() && rtDid.empty() && mailboxCmds.empty() && g.rtpc.phase == RtpcIdle && rtLetGo(); }},
 {"auto", "a computer leaves: one cut, five seconds after, all back, and not a second one", [] { autoNet(); pcIn(); live(20000); bool there = pw.empty() && g.rtpc.dirty && state("when the connector is empty"); pcOut(); bool soon = state("soon"); live(4500); bool early = pw.empty(); live(40000); bool once = pw == kOneCut && g.rtpc.cuts == 1 && !g.rtpc.dirty && g.rtpc.result == RtpcOk && rtAllBack() && rtLetGo() && state("nothing to do"); live(120000); return there && soon && early && once && pw == kOneCut && rtSaid("by itself") && !acpiOdd; }},
 {"auto", "off unless asked for; switched on later it makes up for it, switched off it stays quiet", [] { autoNet(false); pcIn(); pcOut(); live(60000); bool off = pw.empty() && g.rtpc.dirty && state("off"); rtpcSetAutomatic(true); live(40000); bool on = pw == kOneCut; rtpcSetAutomatic(false); pcIn(); pcOut(); live(60000); return off && on && pw == kOneCut; }},
 {"auto", "while it waits: switched off, cut on request, or switched on right after the computer left", [] { autoNet(); pcIn(); pcOut(); live(2000); rtpcSetAutomatic(false); live(60000); bool off = pw.empty() && rtDid.empty(); rtpcSetAutomatic(true); live(40000); off &= pw == kOneCut; pw.clear(); lcReg[0x1a0] = 0x0100b303; pcIn(); pcOut(); live(2000); bool hand = rtRound(7); live(60000); hand &= pw == kOneCut; pw.clear(); lcReg[0x1a0] = 0x0100b303; rtpcSetAutomatic(false); pcIn(); pcOut(); rtpcSetAutomatic(true); live(4000); bool early = pw.empty() && rtDid.back() == "port on"; live(40000); return off && hand && early && pw == kOneCut; }},
 {"auto", "a disk, or a computer without an approved path: no cut", [] { autoNet(); diskIn(); live(5000); diskOut(); live(60000); evPeer(); run(g.evCall); live(5000); evPeerGone(); run(g.evCall); while (runBridge()) {} live(60000); return pw.empty() && !g.rtpc.dirty && rtDid.empty(); }},
 {"auto", "a disk comes before the cut: left alone, the cut comes when it is gone", [] { autoNet(); pcIn(); pcOut(); live(3000); diskIn(); live(90000); bool alone = pw.empty() && rtDid.empty() && g.rtpc.dirty; diskOut(); live(4000); alone &= pw.empty(); live(40000); return alone && pw == kOneCut && !g.rtpc.dirty; }},
 {"auto", "a disk that comes and goes by itself every four seconds is never cut off", [] { autoNet(); pcIn(); pcOut(); for (int i = 0; i < 8; i++) { live(1500); diskIn(); live(2500); diskOut(); } bool alone = pw.empty() && rtDid.empty(); live(40000); return alone && pw == kOneCut; }},
 {"auto", "a chain is pulled from its end: five seconds count from the last piece", [] { autoNet(); pcIn(); pcOut(); diskIn(); evDisconnected(1, 2); run(g.evCall); live(4000); diskOut(); live(4000); bool early = pw.empty() && rtDid.empty(); live(40000); return early && pw == kOneCut; }},
 {"auto", "something comes while Apple's timer runs: given up at once, no failure, cut later", [] { autoNet(); static uint64_t at, back; at = back = 0; pcIn(); pcOut(); gOnSleep = [] { rtTick(); if (savings() && !at) { at = gNow; diskIn(); } if (at && !back && rtCount("exit")) back = gNow; }; live(40000); bool up = at && back && back - at < 500000000ULL && pw == std::vector<std::string> {"woken"} && !rtCount("nhi off, icm unloaded") && rtSaid("a Thunderbolt partner came") && rtAllBack() && rtLetGo() && g.rtpc.dirty && !g.rtpc.stopped && !g.rtpc.misses && !g.rtpc.cuts && !savings();
	gOnSleep = rtTick; live(60000); up &= pw.size() == 1; pw.clear(); diskOut(); live(40000); return up && pw == kOneCut && g.rtpc.cuts == 1; }},
 {"auto", "something comes while the power is off: power back as planned, it is found, no second cut", [] { autoNet(); static bool in, told; in = told = false; pcIn(); pcOut(); gOnSleep = [] { rtTick(); in |= !linkOn; if (in && !told && !rtAsleep && g.icmState == IcmState::Ready) { told = true; laneReg[1] = laneReg[2] = 0x0824003c; lcReg[0x1a0] = 0x0100b303; diskIn(); } }; live(60000); return told && pw == kOneCut && g.rtpc.cuts == 1 && g.rtpc.result == RtpcOk && !g.rtpc.dirty && !g.rtpc.stopped && rtSaid("something was plugged in meanwhile") && rtAllBack() && g.rtpc.tbt == TbtThere; }},
 {"auto", "the computer is back before the round is over: it gets its own cut when it leaves", [] { autoNet(); static bool told; told = false; pcIn(); pcOut(); gOnSleep = [] { rtTick(); if (!told && pwCount("woken") && !rtAsleep && g.icmState == IcmState::Ready) { told = true; lcReg[0x1a0] = 0x0100b303; pcIn(); } }; live(60000); bool again = told && g.rtpc.cuts == 1 && g.rtpc.dirty; gOnSleep = rtTick; live(20000); again &= pw == kOneCut; pcOut(); live(40000); return again && pw.size() == 6 && g.rtpc.cuts == 2 && !g.rtpc.dirty; }},
 {"auto", "USB: never cut while it is there, however long; out again: one cut, then clean", [] { IOService &where = ub3, &what = disk; autoNet(); pcIn(); pcOut(); where.kids = {&what}; tick(); bool on = state("when USB or DP is out"); ticks(900000); on &= pw.empty() && rtDid.empty() && g.rtpc.dirty && rtpcTrial(7) == kIOReturnBusy && said("uses the connector now") == 1; where.kids.clear(); live(4000); on &= pw.empty(); ticks(60000); return on && pw == kOneCut && g.rtpc.cuts == 1 && !g.rtpc.dirty && state("nothing to do") && rtAllBack() && rtLetGo(); }},
 {"auto", "DP: never cut while it is there, however long; out again: one cut, then clean", [] { IOService &where = fbDp, &what = display; autoNet(); pcIn(); pcOut(); where.kids = {&what}; tick(); bool on = state("when USB or DP is out"); ticks(900000); on &= pw.empty() && rtDid.empty() && g.rtpc.dirty && rtpcTrial(7) == kIOReturnBusy && said("uses the connector now") == 1; where.kids.clear(); live(4000); on &= pw.empty(); ticks(60000); return on && pw == kOneCut && g.rtpc.cuts == 1 && !g.rtpc.dirty && state("nothing to do") && rtAllBack() && rtLetGo(); }},
 {"auto", "USB: out for three seconds only, again and again: never cut", [] { IOService &where = ub3, &what = disk; autoNet(); pcIn(); pcOut(); for (int i = 0; i < 20; i++) { where.kids = {&what}; tick(); live(7000); where.kids.clear(); tick(); live(3000); } where.kids = {&what}; live(20000); bool none = pw.empty() && rtDid.empty() && g.rtpc.dirty; where.kids.clear(); ticks(60000); return none && pw == kOneCut; }},
 {"auto", "DP: out for three seconds only, again and again: never cut", [] { IOService &where = fbDp, &what = display; autoNet(); pcIn(); pcOut(); for (int i = 0; i < 20; i++) { where.kids = {&what}; tick(); live(7000); where.kids.clear(); tick(); live(3000); } where.kids = {&what}; live(20000); bool none = pw.empty() && rtDid.empty() && g.rtpc.dirty; where.kids.clear(); ticks(60000); return none && pw == kOneCut; }},
 {"auto", "USB: used alone, without a computer before: never a cut", [] { IOService &where = ub3, &what = disk; autoNet(); diskIn(); live(2000); diskOut(); where.kids = {&what}; ticks(30000); where.kids.clear(); ticks(120000); return pw.empty() && rtDid.empty() && g.rtpc.tbt == TbtNone && state("nothing to do"); }},
 {"auto", "DP: used alone, without a computer before: never a cut", [] { IOService &where = fbDp, &what = display; autoNet(); diskIn(); live(2000); diskOut(); where.kids = {&what}; ticks(30000); where.kids.clear(); ticks(120000); return pw.empty() && rtDid.empty() && g.rtpc.tbt == TbtNone && state("nothing to do"); }},
 {"auto", "USB: gone for macOS, but the plug is still in: waits until it is out", [] { IOService &where = ub3, &what = disk; autoNet(); pcIn(); pcOut(); where.kids = {&what}; tick(); where.kids.clear(); lcReg[0x13d] = 0x80c01850; ticks(120000); bool in = pw.empty() && rtDid.empty() && state("waiting") && said("something is plugged in") == 1; lcReg[0x13d] = 0x80c00057; ticks(60000); return in && pw == kOneCut; }},
 {"auto", "DP: gone for macOS, but the plug is still in: waits until it is out", [] { IOService &where = fbDp, &what = display; autoNet(); pcIn(); pcOut(); where.kids = {&what}; tick(); where.kids.clear(); lcReg[0x13d] = 0x80c01850; ticks(120000); bool in = pw.empty() && rtDid.empty() && state("waiting") && said("something is plugged in") == 1; lcReg[0x13d] = 0x80c00057; ticks(60000); return in && pw == kOneCut; }},
 {"auto", "USB: a disk comes right after it: left alone, cut when it is gone", [] { IOService &where = ub3, &what = disk; autoNet(); pcIn(); pcOut(); where.kids = {&what}; tick(); live(20000); where.kids.clear(); tick(); live(2000); diskIn(); ticks(60000); bool left = pw.empty() && rtDid.empty(); diskOut(); ticks(40000); return left && pw == kOneCut; }},
 {"auto", "DP: a disk comes right after it: left alone, cut when it is gone", [] { IOService &where = fbDp, &what = display; autoNet(); pcIn(); pcOut(); where.kids = {&what}; tick(); live(20000); where.kids.clear(); tick(); live(2000); diskIn(); ticks(60000); bool left = pw.empty() && rtDid.empty(); diskOut(); ticks(40000); return left && pw == kOneCut; }},
 {"auto", "USB out, a display in at once, and the other way round: both have to be gone", [] { autoNet(); pcIn(); pcOut(); ub3.kids = {&disk}; tick(); fbDp.kids = {&display}; ub3.kids.clear(); ticks(60000); bool a = pw.empty() && state("when USB or DP is out"); ub3.kids = {&disk}; tick(); fbDp.kids.clear(); ticks(60000); a &= pw.empty() && rtDid.empty(); ub3.kids.clear(); ticks(60000); return a && pw == kOneCut; }},
 {"auto", "the DP output cannot be judged any more: still no cut", [] { autoNet(); pcIn(); pcOut(); fbDp.kids = {&display}; tick(); fbDp.kids.clear(); gFramebuffers = {&fbPanel, &fbHdmi}; ticks(120000); return pw.empty() && rtDid.empty() && g.rtpc.tbt == TbtOther; }},
 {"auto", "a firmware event while USB is there does not make the connector empty", [] { autoNet(); pcIn(); pcOut(); ub3.kids = {&disk}; tick(); diskOut(); bool other = g.rtpc.tbt == TbtOther; ticks(60000); return other && pw.empty() && rtDid.empty(); }},
 {"auto", "switched off and on right after USB came out: five seconds all the same", [] { autoNet(); pcIn(); pcOut(); ub3.kids = {&disk}; tick(); live(30000); ub3.kids.clear(); tick(); live(1000); rtpcSetAutomatic(false); rtpcSetAutomatic(true); live(3500); bool early = pw.empty() && rtDid.empty(); live(40000); return early && pw == kOneCut; }},
 {"auto", "switched off while USB is there, on again after it is out: cut then", [] { autoNet(); pcIn(); pcOut(); ub3.kids = {&disk}; tick(); rtpcSetAutomatic(false); ub3.kids.clear(); ticks(60000); bool off = pw.empty() && state("off"); rtpcSetAutomatic(true); ticks(40000); return off && pw == kOneCut; }},
 {"auto", "a display or a cable that is still in: waits, says so once, goes on when it is out", [] { autoNet(); pcIn(); pcOut(); lcReg[0x13d] = 0x80c30257; lcReg[0x13f] = 0x704c; live(300000); bool w = pw.empty() && rtDid.empty() && state("waiting") && said("the automatic cut waits") == 1 && said("plug registers") == 1 && g.rtpc.result == RtpcNever; lcReg[0x13d] = 0x80c00057; lcReg[0x13f] = 0x700f; fbDp.kids = {&display}; live(60000); w &= pw.empty() && said("the automatic cut waits") == 2; fbDp.kids.clear(); live(45000); return w && pw == kOneCut && !g.rtpc.waits; }},
 {"auto", "the chip keeps its power: tried once, then never again, but on request", [] { autoNet(); goneMs = -1; pcIn(); pcOut(); live(200000); bool once = pwCount(kAsleep) == 1 && g.rtpc.stopped && state("stopped") && rtAllBack(); pcIn(); pcOut(); live(200000); once &= pwCount(kAsleep) == 1 && !g.rtpc.cuts; goneMs = 1500; return once && rtRound(7) && g.rtpc.result == RtpcOk && !g.rtpc.dirty; }},
 {"auto", "the link went for three seconds but the chip knows everything: the last one, still to be cleaned", [] { autoNet(); keepsState = true; rtpcSetOff(3000); pcIn(); pcOut(); live(60000); return pwCount(kAsleep) == 1 && g.rtpc.stopped && g.rtpc.dirty && rtAllBack(); }},
 {"auto", "a controller does not come back after something came: also the last one", [] { autoNet(); g.fn.nhiExitPowerSavings = [](void *, bool) -> IOReturn { rtpcNhiPower(true); hal.power = 0; return kIOReturnSuccess; }; pcIn(); pcOut(); static bool d; d = false; gOnSleep = [] { rtTick(); if (savings() && !d) { d = true; diskIn(); } }; live(120000); return d && g.rtpc.stopped && rtSaid("did NOT come back"); }},
 {"auto", "the chip is lost: nobody is woken, nothing more", [] { autoNet(); deadStarts = 2; pcIn(); pcOut(); live(60000); size_t n = pw.size(); live(300000); return g.rtpc.result == RtpcLost && state("stopped") && strstr(g.rtpc.stopped, "restart the Mac") && !pwCount("woken") && !pwCount("woken DEAD") && pw.size() == n; }},
 {"auto", "another board: nothing touched, said once, off for good", [] { autoNet(); fw["\\TBTS"] = 0; pcIn(); pcOut(); live(120000); return pw.empty() && rtDid.empty() && g.rtpc.stopped && said("no automatic cuts") == 1 && strstr(g.rtpc.stopped, "another port") && rtLetGo(); }},
 {"auto", "a system sleep with nothing plugged in has done it already", [] { autoNet(); pcIn(); pcOut(); live(2000); icmBeforeSleep(); lcReg[0x1a0] = 0x01003300; rtpcNhiAwake(); ensureIcmReady("wakeScan"); live(3000); bool clean = !g.rtpc.dirty; lcReg[0x1a0] = 0x0100b303; diskIn(); live(2000); diskOut(); live(60000); return clean && pw.empty() && rtDid.empty(); }},
 {"auto", "a system sleep with a disk on the uncut chip: still dirty, cut when it leaves", [] { autoNet(); pcIn(); pcOut(); diskIn(); icmBeforeSleep(); rtpcNhiAwake(); ensureIcmReady("wakeScan"); diskIn(); live(20000); bool still = g.rtpc.dirty && pw.empty(); diskOut(); live(40000); return still && pw == kOneCut; }},
 {"auto", "a system sleep in the middle of it is no failure", [] { autoNet(); static uint64_t at; at = 0; pcIn(); pcOut(); gOnSleep = [] { rtTick(); if (!linkOn && !at) { at = gNow; g.powerEpoch++; } }; live(60000); return at && !g.rtpc.stopped && !g.rtpc.misses && pwCount("woken") == 1 && !pwCount("woken DEAD") && rtLetGo(); }},
 {"auto", "registers that stay silent for a second at the end are asked again", [] { autoNet(); static uint64_t t0; t0 = 0; pcIn(); pcOut(); gOnSleep = [] { rtTick(); if (g.rtpc.phase == RtpcComingBack && ub3.power == 3 && g.icmState == IcmState::Ready) { if (!t0) t0 = gNow; recordSilent = gNow - t0 < 4000000000ULL && gNow - t0 > 2500000000ULL; } }; live(60000); recordSilent = false; return t0 && g.rtpc.cuts == 1 && !g.rtpc.stopped; }},
 {"auto", "a system sleep while Apple's timer runs is not taken for ours", [] { autoNet(); static uint64_t at; static bool early; at = 0; early = false; pcIn(); pcOut(); mailboxCmds.clear(); gOnSleep = [] { rtTick(); if (savings() && !at) { at = gNow; rtpcNhiSleeping(&nhiDrv); early = g.rtpc.hold || mbox(NHI_MAILBOX_DRV_UNLOADS); gOnSleep = [] { rtTick(); if (gNow - at > 1000000000ULL && g.icmState == IcmState::Ready && g.rtpc.tbt == TbtGone) { icmBeforeSleep(); rtpcNhiAwake(); ensureIcmReady("wakeScan"); } }; } }; live(60000); return at && !early && !pwCount(kAsleep) && !pwCount(kAwake) && !g.rtpc.stopped && !g.rtpc.hold && rtSaid("is not the timer's") && rtLetGo(); }},
 {"auto", "woken as the timer fires, as after a computer that restarted: the second go counts, the ICM is unloaded for it", [] { for (int k : {0}) { (void)k; autoNet(); rtUndone = 1; pcIn(); pcOut(); mailboxCmds.clear(); const size_t n = sent(ICM_DRIVER_READY); live(60000); return pw == kOneCut && g.rtpc.cuts == 1 && !g.rtpc.stopped && !g.rtpc.dirty && rtCount("nhi off, icm unloaded") == 1 && !rtCount("nhi off, icm loaded") && mbox(NHI_MAILBOX_DRV_UNLOADS) && sent(ICM_DRIVER_READY) == n + 1 && rtAllBack() && rtSaid("is not the timer's"); } return false; }},
 {"auto", "off for a moment in a sleep that was not the timer's: it waits for the real one in the same round", [] { autoNet(); rtUndone = 1; rtUndoneOff = true; pcIn(); pcOut(); live(60000); return pw == kOneCut && rtCount("timer") == 1 && g.rtpc.cuts == 1 && rtCount("nhi off, icm unloaded") == 1 && rtAllBack(); }},
 {"auto", "the ICM could not be unloaded: that chip keeps its power, the next round does it", [] { autoNet(); static bool held; held = false; pcIn(); pcOut(); gOnSleep = [] { rtTick(); if (savings() && !held && !rtCount("nhi off, icm loaded")) held = IOLockTryLock(g.icmLock); if (held && rtCount("nhi off, icm loaded")) { IOLockUnlock(g.icmLock); held = false; } }; live(90000); return rtCount("nhi off, icm loaded") == 1 && rtCount("nhi off, icm unloaded") == 1 && pw == std::vector<std::string> {"woken", kAsleep, "power on", "woken"} && g.rtpc.cuts == 1 && !g.rtpc.stopped; }},
 {"auto", "woken right after it slept as ours: nothing is cut, hands shaken again, the next round does it", [] { autoNet(); rtUndone = 1; rtUndoneLate = true; pcIn(); pcOut(); const size_t n = sent(ICM_DRIVER_READY); live(60000); return pwCount(kAsleep) == 1 && !pwCount(kAwake) && !pwCount("woken DEAD") && g.rtpc.cuts == 1 && !g.rtpc.stopped && sent(ICM_DRIVER_READY) == n + 2 && rtAllBack(); }},
 {"auto", "someone asks the controller for something while the timer runs: no matter", [] { autoNet(); static uint64_t at; at = 0; pcIn(); pcOut(); gOnSleep = [] { rtTick(); if (savings() && !at) at = gNow; if (at && gNow - at > 5000000000ULL && gNow - at < 5200000000ULL) rtpcNhiPower(true); }; live(60000); return at && pw == kOneCut && g.rtpc.cuts == 1 && rtCount("nhi off, icm unloaded") == 1 && rtAllBack(); }},
 {"auto", "it never sleeps for good: the power stays on, three rounds, then no more", [] { autoNet(); rtUndone = -1; pcIn(); pcOut(); live(600000); bool none = !pwCount(kAsleep) && !pwCount(kAwake) && rtCount("timer") == 3 && g.rtpc.stopped && g.rtpc.dirty && !mbox(NHI_MAILBOX_DRV_UNLOADS) && rtAllBack() && rtLetGo(); return none; }},
 {"auto", "two rounds that do not get there, then one that does: it goes on", [] { autoNet(); rtNhiStuck = true; pcIn(); pcOut(); live(100000); bool two = rtCount("timer") == 2 && !g.rtpc.stopped; rtNhiStuck = false; live(60000); return two && pw.size() >= 3 && g.rtpc.cuts == 1 && !g.rtpc.misses && !g.rtpc.stopped; }},
 {"auto", "awake while the chip has no power: power back at once, no failure", [] { autoNet(); static uint64_t at, on; at = on = 0; pcIn(); pcOut(); gOnSleep = [] { rtTick(); if (!linkOn && !at) { at = gNow; rtpcNhiAwake(); } if (at && !on && pin) on = gNow; }; live(60000); return at && on && on - at < 300000000ULL && !g.rtpc.stopped && rtLetGo(); }},
 {"auto", "the system wants to sleep while the timer runs: back at once, it waits for that, nothing is cut", [] { autoNet(); static uint64_t at; static unsigned long waits; at = 0; pcIn(); pcOut(); gOnSleep = [] { rtTick(); if (savings() && !at) { at = gNow; tell(kIOMessageSystemWillSleep); waits = note.returnValue; } }; live(20000); bool ok = at && waits == 20000000 && gAcks.size() == 1 && gAcks[0].first == &ref && gAcks[0].second - at < 5000000000ULL && !pwCount(kAsleep) && rtAllBack() && !g.rtpc.stopped && g.rtpc.dirty; live(60000); ok &= !pwCount(kAsleep) && gAcks.size() == 1; gOnSleep = rtTick; tell(kIOMessageSystemHasPoweredOn); live(40000); return ok && pwCount(kAsleep) == 1 && g.rtpc.cuts == 1; }},
 {"auto", "the system wants to sleep while the power is off: power, drivers, then the answer", [] { autoNet(); static uint64_t at; at = 0; pcIn(); pcOut(); gOnSleep = [] { rtTick(); if (!linkOn && !at) { at = gNow; tell(kIOMessageSystemWillSleep); } }; live(60000); return at && pw == kOneCut && gAcks.size() == 1 && gAcks[0].second - at < 12000000000ULL && rtAllBack() && !g.rtpc.stopped && pin; }},
 {"auto", "the system wants to sleep while nothing runs: no delay, no round", [] { return toldIdle(kIOMessageSystemWillSleep) && !tell(0xe0000340); }},
 {"auto", "the system wants to restart while nothing runs: no delay, no round", [] { return toldIdle(kIOMessageSystemWillRestart); }},
 {"auto", "the system wants to switch off while nothing runs: no delay, no round", [] { return toldIdle(kIOMessageSystemWillPowerOff); }},
 {"auto", "a restart waits for the round, but not for ever", [] { autoNet(); static uint64_t at, took; at = took = 0; pcIn(); pcOut(); gOnSleep = [] { rtTick(); if (!linkOn && !at) { at = gNow; tell(kIOMessageSystemWillRestart); took = gNow - at; } }; live(60000); return at && took >= 20000000000ULL && took < 21000000000ULL && pw == kOneCut && rtAllBack() && !g.rtpc.stopped; }},
 {"auto", "something plugged in that nobody announced keeps the chip powered: soon back, no failure, cut later", [] { autoNet(); static uint64_t at; static bool told; at = 0; told = false; goneMs = -1; pcIn(); pcOut(); gOnSleep = [] { rtTick(); if (rtAsleep && !at) { at = gNow; lcReg[0x13d] = 0x80c30257; lcReg[0x13f] = 0x704c; } if (at && !told && !rtAsleep && g.icmState == IcmState::Ready) { told = true; laneReg[1] = laneReg[2] = 0x0824003c; diskIn(); } }; live(20000); uint64_t t = gNow - at; live(40000); bool ok = told && t < 20000000000ULL && rtAllBack() && !g.rtpc.stopped && g.rtpc.dirty && !g.rtpc.cuts; gOnSleep = rtTick; goneMs = 1500; empty(); lcReg[0x13d] = 0x80c00057; lcReg[0x13f] = 0x700f; pw.clear(); diskOut(); live(40000); return ok && pw == kOneCut && g.rtpc.cuts == 1; }},
 {"auto", "a plug that keeps the chip powered and is never reported: no failure", [] { autoNet(); goneMs = -1; pcIn(); pcOut(); gOnSleep = [] { rtTick(); if (rtAsleep) { lcReg[0x13d] = 0x80c30257; lcReg[0x13f] = 0x704c; } }; live(60000); return pwCount(kAsleep) == 1 && !g.rtpc.stopped && g.rtpc.dirty && state("waiting"); }},
 {"auto", "a partner that is there for a moment after the cut: the cut still counts", [] { autoNet(); static bool done; done = false; pcIn(); pcOut(); gOnSleep = [] { rtTick(); if (!done && pwCount("woken") && !rtAsleep && g.icmState == IcmState::Ready) { done = true; lcReg[0x1a0] = 0x0100b303; diskIn(); diskOut(); } }; live(60000); return done && !g.rtpc.stopped && g.rtpc.cuts == 1 && !g.rtpc.dirty && g.rtpc.result == RtpcOk; }},
 {"auto", "pulled while the firmware still approves its path: cut all the same", [] { autoNet(); evPeer(); run(g.evCall); bridgePathActivated(&rx1); bridgePathActivated(&tx1); gDuringSubmit = [] { gDuringSubmit = nullptr; evPeerGone(); run(g.evCall); }; while (runBridge()) {} bridgePathDeactivating(&rx1); bridgePathDeactivating(&tx1); while (runBridge()) {} bool d = g.rtpc.dirty && g.rtpc.tbt == TbtGone; live(40000); return d && pw == kOneCut; }},
 {"rtpc", "the way back's code: known bytes only", [] { std::vector<uint8_t> c(0x200, 0x90); const uint8_t k[] {0xf6, 0x83, 0xf9, 0, 0, 0, 1, 0x75}; memcpy(&c[0x152], k, sizeof(k)); bool good = rtpcWayBackKnown(c.data()); c[0x154] = 0xfa; return good && !rtpcWayBackKnown(c.data()) && !rtpcWayBackKnown(nullptr); }},
 {"auto", "shutdown while it waits or runs: nothing more is started", [] { autoNet(); pcIn(); pcOut(); g.shutdown = true; live(60000); return pw.empty() && rtDid.empty(); }},
 {"auto", "a cut on request counts as well", [] { autoNet(false); pcIn(); pcOut(); bool r = rtRound(7) && !g.rtpc.dirty; rtpcSetAutomatic(true); live(60000); return r && pw == kOneCut; }},
 {"device", "off as it comes: an X5 alone is never followed by a cut, a computer is", [] { devNet(false); diskUsed(); bool none = state("nothing to do"); diskOut(); ticks(120000); none &= pw.empty() && rtDid.empty() && state("nothing to do") && !rtpcNeedsCut(); pcIn(); pcOut(); live(60000); return none && pw == kOneCut; }},
 {"device", "on: one cut, five seconds after it is out, and then none until the next one", [] { devNet(true); diskUsed(); bool r = pw.empty() && state("when the connector is empty"); diskOut(); r &= state("soon"); live(4500); r &= pw.empty() && rtDid.empty(); live(40000); r &= pw == kOneCut && g.rtpc.cuts == 1 && !rtpcNeedsCut() && state("nothing to do") && rtAllBack() && rtLetGo(); ticks(120000); r &= pw == kOneCut; diskUsed(); diskOut(); live(60000); return r && pw == kTwoCuts && g.rtpc.cuts == 2; }},
 {"device", "asked for while it is in: cut when it is out", [] { devNet(false); diskUsed(); rtpcSetDevices(true); bool r = state("when the connector is empty"); live(60000); r &= pw.empty() && rtDid.empty(); diskOut(); live(45000); return r && pw == kOneCut; }},
 {"device", "asked for when it is out already: cut at once, but never before the five seconds are over", [] { devNet(false); diskUsed(); diskOut(); live(60000); bool r = pw.empty(); rtpcSetDevices(true); live(25000); r &= pw == kOneCut && !rtpcNeedsCut(); rtpcSetDevices(false); diskUsed(); diskOut(); live(1000); rtpcSetDevices(true); live(3500); r &= pw == kOneCut; live(40000); return r && pw == kTwoCuts; }},
 {"device", "switched off again: no cut for a device, for a computer all the same", [] { devNet(true); diskUsed(); rtpcSetDevices(false); diskOut(); live(60000); bool r = pw.empty() && state("nothing to do"); rtpcSetDevices(true); rtpcSetDevices(false); live(60000); r &= pw.empty(); pcIn(); pcOut(); live(60000); return r && pw == kOneCut; }},
 {"device", "without networking: refused, a device is no reason", [] { devNet(false); g.bridge = false; bool r = rtpcSetDevices(true) == kIOReturnUnsupported && !g.rtpc.devices && rtpcSetDevices(false) == kIOReturnSuccess; diskUsed(); r &= !g.rtpc.device; g.rtpc.devices = true; diskOut(); live(60000); return r && pw.empty() && rtDid.empty(); }},
 {"device", "one the firmware rejected has no path: no reason", [] { devNet(true); IcmFrEventDeviceConnected e {}; e.hdr.code = ICM_EVENT_DEVICE_CONNECTED; e.link_info = 1 | 1 << 4 | ICM_LINK_INFO_REJECTED; icmFrame(PDF_ICM_EVENT, &e, sizeof(e)); run(g.evCall); live(5000); diskOut(); live(60000); return pw.empty() && rtDid.empty() && !rtpcNeedsCut(); }},
 {"device", "given up because something came and went: done later", [] { devNet(true); static bool in; in = false; gOnSleep = [] { rtTick(); if (rtCount("timer") && !in) { in = true; g.rtpc.events++; } }; diskUsed(); diskOut(); live(16000); bool r = in && pw == std::vector<std::string> {"woken"} && !g.rtpc.stopped; live(60000); return r && pwCount(kAsleep) == 1 && g.rtpc.cuts == 1; }},
 {"device", "a system sleep with nothing plugged in has done it already", [] { devNet(true); diskUsed(); diskOut(); live(2000); icmBeforeSleep(); lcReg[0x1a0] = 0x01003300; rtpcNhiAwake(); ensureIcmReady("wakeScan"); live(3000); bool clean = !rtpcNeedsCut() && !g.rtpc.device; live(60000); return clean && pw.empty() && rtDid.empty(); }},
 {"device", "USB right after it: never cut while it is there, then once", [] { devNet(true); diskUsed(); diskOut(); ub3.kids = {&disk}; tick(); bool r = state("when USB or DP is out"); ticks(300000); r &= pw.empty() && rtDid.empty(); ub3.kids.clear(); ticks(40000); return r && pw == kOneCut; }},
 {"device", "one cut is for both, the device and the computer after it", [] { devNet(true); static bool woke, left; woke = left = false; gOnSleep = [] { rtTick(); if (pwCount("woken") && !woke) { woke = true; left = g.rtpc.device; } }; diskUsed(); diskOut(); live(2000); pcIn(); live(5000); pcOut(); live(60000); bool r = woke && !left && pw == kOneCut && !rtpcNeedsCut() && !g.rtpc.device; rtpcSetDevices(false); rtpcSetDevices(true); live(60000); return r && pw == kOneCut; }},
 {"device", "with the automatic cut off: none", [] { devNet(true); rtpcSetAutomatic(false); diskUsed(); diskOut(); live(60000); return pw.empty() && rtDid.empty() && state("off"); }},
 {"fast", "as it comes: two seconds instead of Apple's ten, one without power, Apple's length is back", [] { autoNet(); static uint32_t during; during = 0; gOnSleep = [] { rtTick(); if (rtCount("timer") && !rtAsleep && !during) during = length(); }; pcIn(); pcOut(); live(60000); return pw == kOneCut && during == 2000000 && length() == 10000000 && about(ms(rtTimerAt, cutAt), 2000) && about(ms(cutAt, onAt), 1000 + goneMs) && rtAllBack() && g.rtpc.cuts == 1; }},
 {"fast", "10000 and 3000: as up to 0.4.0, Apple's length is not touched", [] { autoNet(); rtpcSetTimer(10000); rtpcSetOff(3000); static bool touched; touched = false; gOnSleep = [] { rtTick(); touched |= length() != 10000000; }; pcIn(); pcOut(); live(60000); return pw == kOneCut && !touched && about(ms(rtTimerAt, cutAt), 10000) && about(ms(cutAt, onAt), 3000 + goneMs) && rtAllBack() && g.rtpc.cuts == 1; }},
 {"fast", "timer 1 s: the cut comes nine seconds sooner, the connector was empty for five all the same", [] { autoNet(); if (rtpcSetTimer(1000)) return false; pcIn(); pcOut(); const uint64_t out = gNow; live(60000); return pw == kOneCut && about(ms(rtTimerAt, cutAt), 1000) && ms(out, cutAt) >= 6000 && ms(out, cutAt) < 9000 && g.rtpc.cuts == 1 && rtAllBack() && g.rtpc.nhiOff == 1; }},
 {"fast", "the length is ours only while the round needs it, a value from a boot-arg comes back too", [] { autoNet(); length() = 7000000; rtpcSetTimer(1000); static uint32_t during; static bool early; during = 0; early = false; gOnSleep = [] { rtTick(); if (rtAsleep && !during) during = length(); if (rtCount("timer") == 0 && length() != 7000000) early = true; }; pcIn(); pcOut(); live(60000); return pw == kOneCut && during == 1000000 && !early && length() == 7000000; }},
 {"fast", "given up while the timer runs: Apple's length is back before its driver is called", [] { autoNet(); rtpcSetTimer(2000); static bool in; static uint32_t atExit; in = false; atExit = 0; static decltype(g.fn.nhiExitPowerSavings) ex; ex = g.fn.nhiExitPowerSavings; g.fn.nhiExitPowerSavings = [](void *p, bool b) -> IOReturn { atExit = length(); return ex(p, b); }; gOnSleep = [] { rtTick(); if (rtCount("timer") && !in) { in = true; diskIn(); } }; pcIn(); pcOut(); live(8000); return in && atExit == 10000000 && length() == 10000000 && pw == std::vector<std::string> {"woken"} && !g.rtpc.cuts; }},
 {"fast", "the chip does not come back: Apple's length does", [] { autoNet(); rtpcSetTimer(1000); deadStarts = 9; pcIn(); pcOut(); live(120000); return g.rtpc.result == RtpcLost && length() == 10000000 && !pwCount("woken"); }},
 {"fast", "timer 1 s, woken as it fires: the second go is short as well, unloaded before the cut", [] { autoNet(); rtpcSetTimer(1000); rtUndone = 1; pcIn(); pcOut(); const uint64_t out = gNow; live(60000); return pw == kOneCut && ms(out, cutAt) < 10000 && g.rtpc.cuts == 1 && rtCount("nhi off, icm unloaded") == 1 && length() == 10000000; }},
 {"fast", "power off for 1 s: the round says so and the chip started afresh", [] { autoNet(); if (rtpcSetOff(1000)) return false; pcIn(); pcOut(); live(60000); return pw == kOneCut && about(ms(cutAt, onAt), 1000 + goneMs) && g.rtpc.cuts == 1 && rtSaid("1000 ms without power") && rtSaid("started afresh"); }},
 {"fast", "power off for too short: once more with three seconds, and the automatic stays on", [] { autoNet(); clearsIn = 2000; rtpcSetOff(1000); pcIn(); pcOut(); live(120000); return pw == kTwoCuts && about(ms(cutAt, onAt), 3000 + goneMs) && g.rtpc.offMs == 3000 && !g.rtpc.stopped && g.rtpc.cuts == 1 && !g.rtpc.dirty && rtSaid("are too short") && rtAllBack(); }},
 {"fast", "three seconds are not enough either: that is a failure as before", [] { autoNet(); keepsState = true; rtpcSetOff(1000); pcIn(); pcOut(); live(240000); return pw == kTwoCuts && g.rtpc.stopped && !g.rtpc.cuts; }},
 {"fast", "a second try after a dead start is always without power for three seconds", [] { autoNet(); rtpcSetOff(500); deadStarts = 1; static uint64_t first, second; static size_t ons; first = second = 0; ons = 0; gOnSleep = [] { rtTick(); if (pwCount("power on") != ons) { ons = pwCount("power on"); (ons == 1 ? first : second) = ms(cutAt, onAt); } }; pcIn(); pcOut(); live(60000); return about(first, 500 + goneMs) && about(second, 3000, 200) && g.rtpc.cuts == 1; }},
 {"fast", "times out of range, or a length that is not where we know it: refused, nothing changed", [] { autoNet(); bool r = rtpcSetTimer(499) == kIOReturnBadArgument && rtpcSetTimer(10001) == kIOReturnBadArgument && rtpcSetTimer(0) == kIOReturnBadArgument && rtpcSetOff(499) == kIOReturnBadArgument && rtpcSetOff(5001) == kIOReturnBadArgument; g.rtpc.lengthKnown = false; r &= rtpcSetTimer(1000) == kIOReturnUnsupported; return r && g.rtpc.timerMs == 2000 && g.rtpc.offMs == 1000 && g.rtpc.phase == RtpcIdle; }},
 {"fast", "a length we do not know is never written, whatever the setting", [] { autoNet(); g.rtpc.lengthKnown = false; g.rtpc.timerMs = 1000; static bool touched; touched = false; gOnSleep = [] { rtTick(); touched |= length() != 10000000; }; pcIn(); pcOut(); live(60000); return pw == kOneCut && !touched && about(ms(rtTimerAt, cutAt), 10000); }},
 {"fast", "not while a round runs: it keeps its times", [] { autoNet(); rtpcSetTimer(2000); static IOReturn a, b; static bool asked; asked = false; gOnSleep = [] { rtTick(); if (rtCount("timer") && !asked) { asked = true; a = rtpcSetTimer(500); b = rtpcSetOff(500); } }; pcIn(); pcOut(); live(60000); return asked && a == kIOReturnBusy && b == kIOReturnBusy && about(ms(rtTimerAt, cutAt), 2000) && about(ms(cutAt, onAt), 1000 + goneMs) && rtpcSetTimer(500) == kIOReturnSuccess; }},
 {"guard", "SAVE_DEVS fails: the power stays on, all is back, the cut comes when it works again", [] { return unconfirmed(NHI_MAILBOX_SAVE_DEVS); }},
 {"guard", "DRV_UNLOADS fails: the same", [] { return unconfirmed(NHI_MAILBOX_DRV_UNLOADS); }},
 {"guard", "asleep a second time without a handshake in between: it was confirmed before, that counts", [] { autoNet(); g.rtpc.entering = true; fired() = 1; rtpcNhiSleeping(&nhiDrv); const bool first = g.rtpc.unloaded && g.icmState == IcmState::Unloaded; rtpcNhiSleeping(&nhiDrv); const bool second = g.rtpc.unloaded; g.rtpc.unloaded = false; rtpcNhiSleeping(&nhiDrv); return first && second && !g.rtpc.unloaded; }},
 {"guard", "the DP output can no longer be judged when the cut is due: power stays on, cut later", [] { autoNet(); static bool odd; odd = false; gOnSleep = [] { rtTick(); if (rtCount("timer") && !odd) { odd = true; gFramebuffers.clear(); } }; pcIn(); pcOut(); live(25000); const bool r = odd && !pwCount(kAsleep) && !g.rtpc.cuts && rtSaid("cannot be judged: the power stays on") && g.rtpc.dirty && !g.rtpc.stopped && !g.rtpc.misses; gFramebuffers = {&fbPanel, &fbHdmi, &fbDp}; live(60000); return r && pwCount(kAsleep) == 1 && g.rtpc.cuts == 1; }},
 {"guard", "the answer of the last round does not count in the next one", [] { autoNet(); static bool seen, stale; seen = stale = false; pcIn(); pcOut(); live(60000); const bool first = g.rtpc.cuts == 1 && g.rtpc.unloaded; gOnSleep = [] { if (g.rtpc.phase == RtpcUsbDown && !seen) { seen = true; stale = g.rtpc.unloaded; } rtTick(); }; lcReg[0x1a0] = 0x0100b303; pcIn(); pcOut(); live(60000); return first && seen && !stale && g.rtpc.cuts == 2; }},
 {"guard", "confirmed, but the ICM runs again when the cut is due: power stays on, cut later", [] { autoNet(); static bool odd; odd = false; gOnSleep = [] { rtTick(); if (rtAsleep && !odd) { odd = true; g.icmState = IcmState::Ready; } }; pcIn(); pcOut(); live(16000); const bool r = odd && noCut() && rtSaid("not everything is off: the power stays on") && g.rtpc.dirty && !g.rtpc.stopped; live(60000); return r && pwCount(kAsleep) == 1 && g.rtpc.cuts == 1 && rtAllBack(); }},
 {"guard", "a DP display in the last moment, whichever of the five looks is the one that asks: no cut while it is in", [] { autoNet(); static bool in; bool looked = false; gOnSleep = [] { rtTick(); if (rtAsleep && !in) { in = true; fbDp.kids = {&display}; } }; for (uint32_t k = 0; k < 5; k++) { rtpcSetTimer(1000 + 100 * k); gLogLines.clear(); pw.clear(); in = false; lcReg[0x1a0] = 0x0100b303; pcIn(); pcOut(); ticks(60000); const bool r = in && !pwCount(kAsleep) && !pwCount("power on") && rtAllBack() && g.rtpc.dirty && !g.rtpc.stopped && !g.rtpc.misses && g.rtpc.cuts == k; looked |= rtSaid("a DP display is on it: the power stays on"); fbDp.kids.clear(); ticks(60000); if (!r || pwCount(kAsleep) != 1 || g.rtpc.cuts != k + 1) return false; } return looked; }},
 {"guard", "a USB device in the last moment: no cut while it is in", [] { autoNet(); static bool in; in = false; gOnSleep = [] { rtTick(); if (rtAsleep && !in) { in = true; ub3.kids = {&disk}; } }; pcIn(); pcOut(); ticks(60000); const bool r = in && noCut() && rtSaid("a USB device is on it: the power stays on") && g.rtpc.dirty && !g.rtpc.stopped && !g.rtpc.misses; ub3.kids.clear(); ticks(60000); return r && pwCount(kAsleep) == 1 && g.rtpc.cuts == 1; }},
 {"guard", "a partner that came and went while the timer ran: not now, five seconds later", [] { autoNet(); static bool in; in = false; gOnSleep = [] { rtTick(); if (rtCount("timer") && !in) { in = true; g.rtpc.events++; } }; pcIn(); pcOut(); live(16000); const bool r = in && !pwCount(kAsleep) && rtSaid("was there meanwhile: the power stays on") && g.rtpc.dirty && !g.rtpc.stopped; live(60000); return r && pwCount(kAsleep) == 1 && g.rtpc.cuts == 1; }},
 {"fast", "the length's code: known bytes only, close behind the check", [] { std::vector<uint8_t> c(0x200, 0x90); const uint8_t k[] {0xf6, 0x83, 0xf8, 0, 0, 0, 1, 0x74, 0x41, 0xf6, 0x83, 0x0a, 1, 0, 0, 1, 0x75}, l[] {0x8b, 0xb3, 0xf4, 0, 0, 0}; memcpy(c.data() + 0x40, k, sizeof(k)); bool none = !rtpcLengthKnown(c.data()); memcpy(c.data() + 0x40 + 59, l, sizeof(l)); bool yes = rtpcLengthKnown(c.data()); c[0x40 + 59 + 2] = 0xf0; bool other = !rtpcLengthKnown(c.data()); std::vector<uint8_t> far(0x200, 0x90); memcpy(far.data() + 0x40, k, sizeof(k)); memcpy(far.data() + 0x120, l, sizeof(l)); return none && yes && other && !rtpcLengthKnown(far.data()) && !rtpcLengthKnown(nullptr); }},
 {"rtpc", "the timer's code: known bytes only", [] { std::vector<uint8_t> c(0x200, 0x90); const uint8_t k[] {0xf6, 0x83, 0xf8, 0, 0, 0, 1, 0x74, 0x41, 0xf6, 0x83, 0x0a, 1, 0, 0, 1, 0x75}; memcpy(&c[0xfe], k, sizeof(k)); bool good = rtpcTimerKnown(c.data()); c[0xfe + 2] = 0xf9; bool moved = rtpcTimerKnown(c.data()); c[0xfe + 2] = 0xf8; c[0xfe + 11] = 0x0b; return good && !moved && !rtpcTimerKnown(c.data()) && !rtpcTimerKnown(nullptr); }},
#endif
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

 // ---- 0.3.0: Thunderbolt networking
 {"net0", "off: peer event, reads, requests and paths change nothing", [] { ready(); evPeer(); run(g.evCall); auto q = rd(1, ad(2, 0, 0, 1, 1)); auto q0 = q; onTransmit(cp, &A, &q); auto u = disc<TxCommand>(6, XDP_UUID_REQUEST, 1); auto u0 = u; onTransmit(cp, &A, &u);
	auto c = disc<RxCommand>(6, XDP_LINK_CHANGE_REQUEST, 2); auto c0 = c; bool k = onReceive(cp, &c); run(g.rescanCall);
	return !k && !memcmp(q.md.b, q0.md.b, 256) && !memcmp(u.md.b, u0.md.b, 256) && !memcmp(c.md.b, c0.md.b, 256) && rescans == 1 && icmSent.size() == 1; }},
 {"net1", "read of the peer's router ends with 'loop', nobody has to answer it", [] { net(); evPeer(); auto q = rd(1, ad(2, 0, 0, 5, 1)); onTransmit(cp, &A, &q); auto r = hostReply(q); return pktRoute(q.md.b) == 0 && q.eof == PDF_READ && sealed(q) && onReceive(cp, &r) && completions == 1 && lastStatus == kStatusLoop; }},
 {"net1", "other routes and the next command are untouched", [] { net(); evPeer(); auto q = rd(1, ad(2, 0, 0, 1, 1)); onTransmit(cp, &A, &q); auto r = hostReply(q); onReceive(cp, &r); auto q2 = rd(3, ad(2, 0, 0, 1, 1)); onTransmit(cp, &A, &q2);
	auto w = wr(0, ad(2, 0, 0x100, 1, 1), 5); onTransmit(cp, &A, &w); auto r2 = resp(1, 0, ad(2, 5, 0x100, 1, 1), 0); onReceive(cp, &r2); return pktRoute(q2.md.b) == 3 && completions == 2 && lastStatus == 0; }},
 {"net1", "peer gone: its route is read for real again", [] { net(); evPeer(); evPeerGone(); auto q = rd(1, ad(2, 0, 0, 1, 1)); onTransmit(cp, &A, &q); return pktRoute(q.md.b) == 1; }},
 {"net1", "a device plugged in instead is read for real", [] { net(); evPeer(); evConnected(true); auto q = rd(1, ad(2, 0, 0, 1, 1)); onTransmit(cp, &A, &q); return pktRoute(q.md.b) == 1; }},
 {"net1", "a device in front of the peer does not hide the peer", [] { net(); evPeer(kPeer, 0x0011, 0x301); evConnected(true); auto q = rd(0x301, ad(2, 0, 0, 1, 1)); onTransmit(cp, &A, &q); auto d = rd(1, ad(2, 0, 0, 1, 2)); bool far = pktRoute(q.md.b) == 0; onTransmit(cp, &B, &d); return far && pktRoute(d.md.b) == 1; }},
 {"net1", "short or empty peer event is ignored", [] { net(); IcmFrEventXDomainConnected e {}; e.hdr.code = ICM_EVENT_XDOMAIN_CONNECTED; e.link_info = 1; e.local_route_lo = 1; icmFrame(PDF_ICM_EVENT, &e, sizeof(e)); icmFrame(PDF_ICM_EVENT, &e, 8); auto q = rd(1, ad(2, 0, 0, 1, 1)); onTransmit(cp, &A, &q); return pktRoute(q.md.b) == 1; }},
 {"net2", "UUID request gets the peer's UUID in a frame Apple accepts", [] { net(); evPeer(); auto q = disc<TxCommand>(6, XDP_UUID_REQUEST, 1); wrBE(q.md.b, 0x80000000); sealX(q); onTransmit(cp, &A, &q); auto r = hostReply(q); bool handed = !onReceive(cp, &r);
	return handed && completions == 0 && r.eof == 7 && r.len == 52 && sealed(r) && rdBE(r.md.b) == 0x80000000 && rdBE(r.md.b + 4) == 1 && rdBE(r.md.b + 8) == (9u | 2u << 27) && rdBE(r.md.b + 12) == rdRaw(kXdpUuid) && rdBE(r.md.b + 28) == 2 && hasUuid(r.md.b, 8, kPeer); }},
 {"net2", "peer leaves before the answer: the request fails, no invented UUID", [] { net(); evPeer(); auto q = disc<TxCommand>(6, XDP_UUID_REQUEST, 1); onTransmit(cp, &A, &q); evPeerGone(); auto r = hostReply(q); return onReceive(cp, &r) && completions == 1 && lastStatus == kIOReturnNotResponding; }},
 {"net2", "retry of the UUID request after a timeout is answered once", [] { net(); evPeer(); for (int i = 0; i < 3; i++) { auto q = disc<TxCommand>(6, XDP_UUID_REQUEST, 1); onTransmit(cp, &A, &q); gNow += 500000000; } auto q = disc<TxCommand>(6, XDP_UUID_REQUEST, 1); onTransmit(cp, &A, &q); auto r = hostReply(q), r2 = hostReply(q); return !onReceive(cp, &r) && r.eof == 7 && !onReceive(cp, &r2) && r2.eof == 1; }},
 {"net3", "our login leaves with the ICM's UUID", [] { net(); evPeer(); auto q = xd<TxCommand>(7, 1, kIpProto, 12); putUuid(q.md.b, 7, kApple); putUuid(q.md.b, 11, kPeer); sealX(q); onTransmit(cp, &A, &q); return hasUuid(q.md.b, 7, kIcm) && hasUuid(q.md.b, 11, kPeer) && sealed(q) && q.eof == 7; }},
 {"net3", "the peer's login arrives with Apple's UUID", [] { net(); evPeer(); auto r = xd<RxCommand>(7, 1, kIpProto, 12); putUuid(r.md.b, 7, kPeer); putUuid(r.md.b, 11, kIcm); sealX(r); return !onReceive(cp, &r) && hasUuid(r.md.b, 7, kPeer) && hasUuid(r.md.b, 11, kApple) && sealed(r); }},
 {"net3", "discovery frames: source and destination translated, property data never", [] { net(); evPeer(); auto q = disc<TxCommand>(7, 4, 40); putUuid(q.md.b, 8, kApple); putUuid(q.md.b, 12, kPeer); putUuid(q.md.b, 20, kApple); sealX(q); onTransmit(cp, &A, &q);
	auto r = disc<RxCommand>(6, 3, 10); putUuid(r.md.b, 8, kPeer); putUuid(r.md.b, 12, kIcm); sealX(r); onReceive(cp, &r); return hasUuid(q.md.b, 8, kIcm) && hasUuid(q.md.b, 12, kPeer) && hasUuid(q.md.b, 20, kApple) && sealed(q) && hasUuid(r.md.b, 12, kApple) && sealed(r); }},
 {"net3", "damaged frame is not repaired", [] { net(); evPeer(); auto r = xd<RxCommand>(7, 1, kIpProto, 12); putUuid(r.md.b, 11, kIcm); sealX(r); r.md.b[60] ^= 1; onReceive(cp, &r); return !sealed(r) && hasUuid(r.md.b, 11, kIcm); }},
 {"net3", "identical UUIDs: frames stay byte for byte", [] { domainBase = kIcm; net(); evPeer(); auto q = xd<TxCommand>(7, 1, kIpProto, 12); putUuid(q.md.b, 7, kIcm); sealX(q); auto q0 = q; onTransmit(cp, &A, &q); return !memcmp(q.md.b, q0.md.b, 256) && g.stats.xdUuidSwaps == 0; }},
 {"net4", "our bonding request ends in a final error, not a retry loop", [] { net(); evPeer(); auto q = disc<TxCommand>(6, XDP_LINK_CHANGE_REQUEST, 2); onTransmit(cp, &A, &q); auto r = hostReply(q); return pktRoute(q.md.b) == 0 && !onReceive(cp, &r) && r.eof == 7 && r.len == 40 && sealed(r) && (rdBE(r.md.b + 8) & 0x3f) == 6 && rdBE(r.md.b + 28) == 7 && rdBE(r.md.b + 32) == 1; }},
 {"net4", "the peer's bonding request reaches Apple as an unknown type", [] { net(); evPeer(); auto r = disc<RxCommand>(6, XDP_LINK_CHANGE_REQUEST, 2); return !onReceive(cp, &r) && rdBE(r.md.b + 28) == XDP_TYPE_UNKNOWN && sealed(r); }},
 {"net4", "link status requests pass both ways", [] { net(); evPeer(); auto q = disc<TxCommand>(6, 15, 1); auto q0 = q; onTransmit(cp, &A, &q); auto r = disc<RxCommand>(6, 15, 1); auto r0 = r; onReceive(cp, &r); return !memcmp(q.md.b, q0.md.b, 256) && !memcmp(r.md.b, r0.md.b, 256); }},
 {"net5", "both paths up: one APPROVE with Apple's numbers, link and depth only", [] { net(); evPeer(); bridgePathActivated(&rx1); bridgePathActivated(&tx1); bool early = sent(ICM_APPROVE_XDOMAIN) != 0; runBridge(); bool up; bridgeSummary(&up); return !early && up && sent(ICM_APPROVE_XDOMAIN) == 1 && approvedWith(8, 1, 9, 2) && approveSent().link_info == 1 && !runBridge(); }},
 {"net5", "TX first works the same", [] { net(); evPeer(); bridgePathActivated(&tx1); bridgePathActivated(&rx1); runBridge(); return sent(ICM_APPROVE_XDOMAIN) == 1 && approvedWith(8, 1, 9, 2); }},
 {"net5", "one direction alone sends nothing", [] { net(); evPeer(); bridgePathActivated(&rx1); runBridge(); return sent(ICM_APPROVE_XDOMAIN) == 0; }},
 {"net5", "paths before the ICM event: approved when it arrives", [] { net(); bridgePathActivated(&rx1); bridgePathActivated(&tx1); runBridge(); bool none = sent(ICM_APPROVE_XDOMAIN) == 0; evPeer(); runBridge(); return none && approvedWith(8, 1, 9, 2); }},
 {"net5", "repeated peer event does not approve twice", [] { net(); bothUp(); evPeer(); runBridge(); return sent(ICM_APPROVE_XDOMAIN) == 1 && boxes(0x10) == 0; }},
 {"net5", "paths that do not join a ring and the cable are ignored", [] { net(); evPeer(); Path a {&lane1, &lane3, 8, 8}, b {&nhiPort, &nhiPort, 1, 1}; bridgePathActivated(&a); bridgePathActivated(&b); bridgePathActivated(nullptr); return !runBridge(); }},
 {"net5", "peer on the second connector", [] { net(); evPeer(kPeer, 3, 3); Path t {&nhiPort, &lane3, 4, 8}, r {&lane3, &nhiPort, 8, 4}; bridgePathActivated(&t); bridgePathActivated(&r); runBridge(); bool ok = approvedWith(8, 4, 8, 4) && approveSent().link_info == 3; bridgePathDeactivating(&r); return ok && boxes(0x11) == 2 && boxes(0x10) == 0; }},
 {"net5", "approval waits longer than normal commands, then the timeout is restored", [] { reg26(); cmdTimeout = 100000; static uint64_t during; net(); gDuringSubmit = [] { during = cmdTimeout; }; bothUp(); return during == 1000000 && cmdTimeout == 100000; }},
 {"net6", "taking a path down: firmware first, steps 1 and 2, once per pair", [] { net(); bothUp(); mailboxCmds.clear(); mailboxData.clear(); bridgePathDeactivating(&rx1); bridgePathDeactivating(&tx1); runBridge(); bool up; bridgeSummary(&up); return !up && mailboxCmds == std::vector<uint32_t>({0x10, 0x10}) && mailboxData == std::vector<uint32_t>({1, 2}); }},
 {"net6", "never approved: nothing to take down", [] { net(); evPeer(); bridgePathActivated(&rx1); size_t n = mailboxCmds.size(); bridgePathDeactivating(&rx1); bridgePathDeactivating(&tx1); return mailboxCmds.size() == n; }},
 {"net6", "with the hook Apple's poll ends at once, without it it times out", [] { net(); bothUp(); auto fw = [](bool on) { hopHw[5][2] = on ? 0x80000000u | 1 << 11 | 8 : 0; hopHw[5][3] = 0; }; hopWrite(5, 2, 0x80000000u | 1 << 11 | 8, 0x101); bool swallowed = hopHw[5][2] == 0; fw(true); hopWrite(5, 2, 1 << 11 | 8, 0x101); int without = pollForQNE(5, 2);
	bridgePathDeactivating(&tx1); if (boxes(0x10) == 2) fw(false); return swallowed && without == -1 && pollForQNE(5, 2) == 0; }},
 {"net6", "peer logs in again with another path number", [] { net(); bothUp(); bridgePathDeactivating(&rx1); Path rx2 {&lane1, &nhiPort, 11, 2}; bridgePathActivated(&rx2); runBridge(); return sent(ICM_APPROVE_XDOMAIN) == 2 && approvedWith(8, 1, 11, 2) && boxes(0x10) == 2; }},
 {"net6", "path taken down while the firmware approves it: undone afterwards", [] { net(); evPeer(); bridgePathActivated(&rx1); bridgePathActivated(&tx1); gDuringSubmit = [] { gDuringSubmit = nullptr; bridgePathDeactivating(&rx1); }; runBridge(); bool up; bridgeSummary(&up); return !up && sent(ICM_APPROVE_XDOMAIN) == 1 && boxes(0x10) == 2; }},
 {"net6", "path replaced while the firmware approves it: old one down, new one up", [] { net(); evPeer(); bridgePathActivated(&rx1); bridgePathActivated(&tx1); static Path rx2 {&lane1, &nhiPort, 12, 2}; gDuringSubmit = [] { gDuringSubmit = nullptr; bridgePathDeactivating(&rx1); bridgePathActivated(&rx2); }; runBridge(); bool up; bridgeSummary(&up); return up && sent(ICM_APPROVE_XDOMAIN) == 2 && approvedWith(8, 1, 12, 2) && boxes(0x10) == 2; }},
 {"net7", "cable out and in, same peer, Apple keeps its paths: approved again", [] { net(); bothUp(); evPeerGone(); runBridge(); evPeer(); runBridge(); bool up; bridgeSummary(&up); return up && sent(ICM_APPROVE_XDOMAIN) == 2 && boxes(0x10) == 2; }},
 {"net7", "cable out and in before the thread ran: old path removed first", [] { net(); bothUp(); evPeerGone(); evPeer(); runBridge(); bool up; bridgeSummary(&up); return up && sent(ICM_APPROVE_XDOMAIN) == 2 && boxes(0x10) == 2; }},
 {"net7", "another computer: nothing approved for it with the old numbers", [] { net(); bothUp(); evPeerGone(); evPeer(kPeer2); runBridge(); bool none = sent(ICM_APPROVE_XDOMAIN) == 1; Path t {&nhiPort, &lane1, 3, 8}, r {&lane1, &nhiPort, 8, 3}; bridgePathActivated(&t); bridgePathActivated(&r); runBridge(); return none && approvedWith(8, 3, 8, 3, kPeer2); }},
 {"net7", "late news that the previous computer left does not touch the new one", [] { net(); evPeer(kPeer2); Path t {&nhiPort, &lane1, 3, 8}, r {&lane1, &nhiPort, 8, 3}; bridgePathActivated(&t); bridgePathActivated(&r); runBridge(); evPeerGone(kPeer); runBridge(); bool up; return bridgeSummary(&up) == 1 && up && boxes(0x10) == 0; }},
 {"net7", "disconnect event without a UUID still counts for its link", [] { net(); evPeer(); evPeerGone(kPeer, 8); bool up; return bridgeSummary(&up) == 0; }},
 {"net7", "same computer moved to the other connector: gone from the first", [] { net(); bothUp(); evPeer(kPeer, 3, 3); runBridge(); auto q = rd(1, ad(2, 0, 0, 1, 1)); onTransmit(cp, &A, &q); bool up; return bridgeSummary(&up) == 1 && !up && boxes(0x10) == 2 && pktRoute(q.md.b) == 1; }},
 {"net7", "late news from the connector it was moved away from does not touch the new one", [] { net(); bothUp(); evPeer(kPeer, 3, 3); Path t {&nhiPort, &lane3, 3, 8}, r {&lane3, &nhiPort, 9, 4}; bridgePathActivated(&r); bridgePathActivated(&t); runBridge(); bool up; bool there = bridgeSummary(&up) == 1 && up; evPeerGone(); runBridge(); return there && bridgeSummary(&up) == 1 && up && !boxes(0x11); }},
 {"net7", "disconnect event without a usable link goes by the UUID", [] { net(); bothUp(); IcmFrEventXDomainDisconnected e {}; e.hdr.code = ICM_EVENT_XDOMAIN_DISCONNECTED; for (int i = 0; i < 16; i++) e.remote_uuid[i] = U(kPeer, i); icmFrame(PDF_ICM_EVENT, &e, sizeof(e)); runBridge(); bool up; return bridgeSummary(&up) == 0 && !up && boxes(0x10) == 2; }},
 {"net7", "disconnect event that names nobody takes nobody down", [] { net(); bothUp(); evPeer(kPeer2, 3, 3); evPeerGone(kPeer, 4); uint32_t e[2] {ICM_EVENT_XDOMAIN_DISCONNECTED, 0}; icmFrame(PDF_ICM_EVENT, e, sizeof(e)); runBridge(); bool up; return bridgeSummary(&up) == 2 && up && !boxes(0x10); }},
 {"net8", "firmware refuses: three tries, then quiet", [] { net(); gFirmware = [](uint8_t c) { if (c == ICM_APPROVE_XDOMAIN) answerXd(ICM_FLAGS_ERROR); }; bothUp(); while (runBridge()) {} bool up; bridgeSummary(&up); return !up && sent(ICM_APPROVE_XDOMAIN) == 3 && g.stats.xdApproveFailures == 3 && boxes(0x10) == 0; }},
 {"net8", "a new login gets new tries", [] { net(); gFirmware = [](uint8_t c) { if (c == ICM_APPROVE_XDOMAIN) answerXd(ICM_FLAGS_ERROR); }; bothUp(); while (runBridge()) {} gFirmware = [](uint8_t c) { if (c == ICM_APPROVE_XDOMAIN) answerXd(); }; bridgePathDeactivating(&rx1); bridgePathActivated(&rx1); runBridge(); bool up; bridgeSummary(&up); return up; }},
 // ---- a peer that was connected before the boot (link_info with approved / rejected right after DRIVER_READY)
 {"boot", "lanes off and on once, other bits kept, peer used only afterwards", [] { netBoot(); evPeer(); auto q = rd(1, ad(2, 0, 0, 1, 1)); onTransmit(cp, &A, &q); bool held = pktRoute(q.md.b) == 1; runBridge(); uint32_t on = 0x0824003c, off = on | 0x4000;
	bool seq = laneWrites.size() == 4 && laneWrites[0].port == 1 && laneWrites[0].v == off && laneWrites[1].port == 2 && laneWrites[1].v == off && laneWrites[2].port == 1 && laneWrites[2].v == on && laneWrites[3].port == 2 && laneWrites[3].v == on;
	evPeerGone(); evPeer(); auto q2 = rd(1, ad(2, 0, 0, 1, 1)); onTransmit(cp, &A, &q2); runBridge(); bridgePathActivated(&rx1); bridgePathActivated(&tx1); runBridge(); return held && seq && pktRoute(q2.md.b) == 0 && laneWrites.size() == 4 && approvedWith(8, 1, 9, 2); }},
 {"boot", "peer reported again before the thread is done", [] { netBoot(); evPeer(); gAfterLane = [] { if (laneWrites.size() == 4) { gAfterLane = nullptr; evPeerGone(); evPeer(); } }; runBridge(); bool up; bool one = bridgeSummary(&up) == 1; gNow += 6000000000ULL; run(bridgeTimer); return one && laneWrites.size() == 4 && sent(ICM_DRIVER_READY) == 1; }},
 {"boot", "hot-plug later, flags set or not: lanes are not touched", [] { net(); evPeer(); runBridge(); bool up; return laneReads == 0 && laneWrites.empty() && bridgeSummary(&up) == 1; }},
 {"boot", "restart: reported without the flags, lanes off and on once all the same", [] { netBoot(); evPeer(kPeer, 1); bool up; bool held = bridgeSummary(&up) == 0; runBridge(); bool four = laneWrites.size() == 4 && !((laneReg[1] | laneReg[2]) & 0x4000);
	evPeerGone(); evPeer(kPeer, 1); runBridge(); return held && four && laneWrites.size() == 4 && bridgeSummary(&up) == 1; }},
 {"boot", "restart as on the NUC: reset, reported again, both logins, approved", [] { netBoot(); evPeer(kPeer, 1); gAfterLane = [] { if (laneWrites.size() == 2) { gAfterLane = nullptr; evPeerGone(); } }; runBridge(); evPeer(kPeer, 1); bridgePathActivated(&tx1); runBridge(); bool wait = sent(ICM_APPROVE_XDOMAIN) == 0; bridgePathActivated(&rx1); runBridge(); bool up; bridgeSummary(&up); return wait && up && laneWrites.size() == 4 && sent(ICM_APPROVE_XDOMAIN) == 1; }},
 {"boot", "without the flags and not at once: plugged in by hand, not touched", [] { netBoot(); gNow += 11000000000ULL; evPeer(kPeer, 1); runBridge(); bool up; return laneReads == 0 && bridgeSummary(&up) == 1; }},
 {"boot", "a disk attached at boot is never touched", [] { netBoot(); evConnected(true); runBridge(); run(g.evCall); return laneReads == 0 && laneWrites.empty(); }},
 {"boot", "peer behind another device: not touched, the device would go down too", [] { netBoot(); evPeer(kPeer, 0x0311, 0x301); runBridge(); bool up; return laneReads == 0 && bridgeSummary(&up) == 1; }},
 {"boot", "peer on the second connector: lanes 3 and 4 only", [] { netBoot(); laneReg[3] = laneReg[4] = 0x0824003c; evPeer(kPeer, 0x0303, 3); runBridge(); bool ok = laneWrites.size() == 4; for (auto &w : laneWrites) ok &= w.port >= 3; return ok; }},
 {"boot", "one lane down: nothing written, connection used as it is", [] { netBoot(); laneReg[2] = 0x1c14001c; evPeer(); runBridge(); bool up; bool one = bridgeSummary(&up) == 1; run(g.rescanCall); return one && laneWrites.empty() && rescans == 1; }},
 {"boot", "lanes cannot be read: nothing written, connection used as it is", [] { netBoot(); gLaneAnswer = [](bool, uint32_t, uint32_t) { return 2; }; evPeer(); runBridge(); bool up; return bridgeSummary(&up) == 1 && laneWrites.empty(); }},
 {"boot", "firmware refuses the write: used as it is, no lane left off", [] { netBoot(); gLaneAnswer = [](bool w, uint32_t, uint32_t v) { return w && (v & 0x4000) ? 1 : 0; }; evPeer(); runBridge(); bool up; return bridgeSummary(&up) == 1 && !((laneReg[1] | laneReg[2]) & 0x4000); }},
 {"boot", "second lane refuses to go off: the first one comes back", [] { netBoot(); gLaneAnswer = [](bool w, uint32_t p, uint32_t v) { return w && p == 2 && (v & 0x4000) ? 1 : 0; }; evPeer(); runBridge(); return laneWrites.size() >= 2 && laneWrites[0].v & 0x4000 && !((laneReg[1] | laneReg[2]) & 0x4000); }},
 {"boot", "switching on fails for a while: tried until it works", [] { netBoot(); static int n = 0; gLaneAnswer = [](bool w, uint32_t, uint32_t v) { return w && !(v & 0x4000) && n++ < 7 ? 2 : 0; }; evPeer(); runBridge(); return n > 7 && !((laneReg[1] | laneReg[2]) & 0x4000); }},
 {"boot", "lanes unreadable once they are off: switched on with the old value", [] { netBoot(); gLaneAnswer = [](bool w, uint32_t, uint32_t) { return !w && !laneWrites.empty() ? 1 : 0; }; evPeer(); runBridge(); return laneReg[1] == 0x0824003c && laneReg[2] == 0x0824003c && laneWrites.size() == 4; }},
 {"boot", "sleep in the middle: lanes are on afterwards", [] { netBoot(); evPeer(); gAfterLane = [] { if (laneWrites.size() == 2) { gAfterLane = nullptr; icmBeforeSleep(); } }; runBridge(); return !((laneReg[1] | laneReg[2]) & 0x4000); }},
 {"boot", "damaged frames and old ICM answers do not finish a config access", [] { netBoot(); gLaneAnswer = [](bool, uint32_t, uint32_t) { return 3; }; evPeer(); runBridge(); return laneWrites.size() == 4 && laneReg[1] == 0x0824003c; }},
 {"boot", "no news after the lanes came back: the ICM is asked once", [] { netBoot(); evPeer(); runBridge(); evPeerGone(); bridgeTimer->fn(nullptr, nullptr); bool early = bridgeTimer->pending && sent(ICM_DRIVER_READY) == 1; gNow += 6000000000ULL; run(bridgeTimer); run(bridgeTimer); runBridge(); return early && sent(ICM_DRIVER_READY) == 2; }},
 {"boot", "peer leaves while it is on hold: not brought back", [] { netBoot(); gLaneAnswer = [](bool, uint32_t, uint32_t) { return 2; }; evPeer(); evPeerGone(); runBridge(); bool up; return bridgeSummary(&up) == 0; }},
 {"boot", "unplugged before the reset: it is not made up for on what is plugged in later", [] { netBoot(); evPeer(); evPeerGone(); runBridge(); gNow += 60000000000ULL; evConnected(true); evPeer(kPeer2, 0x0311, 0x301); runBridge(); bool up; bool behind = bridgeSummary(&up) == 1; evPeerGone(kPeer2); evPeer(); runBridge(); return behind && bridgeSummary(&up) == 1 && laneReads == 0 && laneWrites.empty(); }},
 {"boot", "peer behind a device instead, nobody said the first one left: not touched", [] { netBoot(); evPeer(); evPeer(kPeer2, 0x0311, 0x301); runBridge(); bool up; return laneReads == 0 && laneWrites.empty() && bridgeSummary(&up) == 1; }},
 {"boot", "a disk in its place while the lanes are read: nothing written, nobody asked", [] { netBoot(); evPeer(); gAfterLane = [] { if (laneReads == 2) { gAfterLane = nullptr; evConnected(true); } }; runBridge(); gNow += 6000000000ULL; run(bridgeTimer); bool up; return laneReads == 2 && laneWrites.empty() && bridgeSummary(&up) == 0 && sent(ICM_DRIVER_READY) == 1; }},
 {"boot", "sleep while the lanes are read: nothing written", [] { netBoot(); evPeer(); gAfterLane = [] { if (laneReads == 2) { gAfterLane = nullptr; icmBeforeSleep(); } }; runBridge(); return laneReads == 2 && laneWrites.empty() && g.icmState == IcmState::Unloaded; }},
 {"boot", "sleep and wake while the lanes are read: only the reset of the wake is made", [] { netBoot(); evPeer(); static bool slept = false; gLaneAnswer = [](bool, uint32_t, uint32_t) { return slept ? 0 : 1; }; gOnSleep = [] { mailboxModel(); if (!slept) { slept = true; sleepWake(); evPeer(); } }; runBridge(); return slept && laneWrites.size() == 4 && !((laneReg[1] | laneReg[2]) & 0x4000); }},
 {"boot", "reported twice while the lanes are read: the reset goes on", [] { netBoot(); evPeer(); gAfterLane = [] { if (laneReads == 1) { gAfterLane = nullptr; evPeer(); } }; runBridge(); bool up; bool waits = bridgeSummary(&up) == 0; evPeer(); return waits && laneWrites.size() == 4 && bridgeSummary(&up) == 1; }},
 {"boot", "lanes stay off: the connection is not used, the ICM is asked once", [] { netBoot(); gLaneAnswer = [](bool w, uint32_t, uint32_t v) { return w && !(v & 0x4000) ? 1 : 0; }; evPeer(); bridgePathActivated(&rx1); bridgePathActivated(&tx1); runBridge(); bool up; bool none = (laneReg[1] & laneReg[2] & 0x4000) && bridgeSummary(&up) == 0 && !up; gNow += 6000000000ULL; run(bridgeTimer); runBridge(); return none && bridgeSummary(&up) == 0 && !sent(ICM_APPROVE_XDOMAIN) && sent(ICM_DRIVER_READY) == 2; }},
 // ---- the same through a sleep: the ICM was unloaded and on its own, as before a boot
 {"wake", "flagged peer after a wake: lanes off and on once, used afterwards, then approved", [] { net(); sleepWake(); evPeer(); auto q = rd(1, ad(2, 0, 0, 1, 1)); onTransmit(cp, &A, &q); bool held = pktRoute(q.md.b) == 1; runBridge(); bool four = laneWrites.size() == 4 && !((laneReg[1] | laneReg[2]) & 0x4000);
	peerBack(); runBridge(); bridgePathActivated(&rx1); bridgePathActivated(&tx1); runBridge(); return held && four && laneWrites.size() == 4 && approvedWith(8, 1, 9, 2); }},
 {"wake", "every wake counts, not only the first; and after a reset at boot too", [] { netBoot(); evPeer(); runBridge(); peerBack(); for (int i = 0; i < 3; i++) { sleepWake(); evPeer(); runBridge(); peerBack(); runBridge(); } return laneWrites.size() == 16; }},
 {"wake", "a disk that stayed attached is never touched", [] { net(); sleepWake(); evConnected(true); runBridge(); run(g.evCall); return laneReads == 0 && laneWrites.empty(); }},
 {"wake", "a disk and nothing else to do: the timer finds no work either", [] { net(); sleepWake(); evConnected(true); gNow += 6000000000ULL; run(bridgeTimer); runBridge(); return laneReads == 0 && sent(ICM_DRIVER_READY) == 2; }},
 {"wake", "plugged in later: not touched", [] { net(); sleepWake(); gNow += 20000000000ULL; evPeer(); runBridge(); bool up; return laneReads == 0 && bridgeSummary(&up) == 1; }},
 {"wake", "no flags: not touched", [] { net(); sleepWake(); evPeer(kPeer, 1); runBridge(); bool up; return laneReads == 0 && bridgeSummary(&up) == 1; }},
 {"wake", "-tbxnoretrain holds for a wake too", [] { net(); g.bridgeRetrain = false; sleepWake(); evPeer(); runBridge(); bool up; return laneReads == 0 && bridgeSummary(&up) == 1; }},
 {"wake", "report that comes in while the ICM is unloaded is dropped", [] { net(); icmBeforeSleep(); evPeer(); bool up; bool none = bridgeSummary(&up) == 0 && !runBridge() && laneReads == 0; ensureIcmReady("wakeScan"); evPeer(); runBridge(); return none && laneWrites.size() == 4; }},
 {"wake", "sleep overtakes the reset at boot: the wake does its own, the old result is ignored", [] { netBoot(); evPeer(); static bool heldAfter; gAfterLane = [] { if (laneWrites.size() == 2) { gAfterLane = nullptr; icmBeforeSleep(); g.icmState = IcmState::Ready; g.announcedAbs = gNow; evPeer(); bool up; heldAfter = bridgeSummary(&up) == 0; } }; runBridge(); runBridge(); return heldAfter && laneWrites.size() == 8 && !((laneReg[1] | laneReg[2]) & 0x4000); }},
 {"wake", "without -tbxbridge nothing of this happens", [] { net(); g.bridge = false; sleepWake(); evPeer(); return !runBridge() && laneReads == 0 && laneWrites.empty(); }},
 {"boot", "-tbxnoretrain and no -tbxbridge: lanes are not touched", [] { netBoot(); g.bridgeRetrain = false; evPeer(); runBridge(); bool up; bool a = laneReads == 0 && bridgeSummary(&up) == 1; g.bridge = false; g.bridgeRetrain = true; evPeerGone(); evPeer(); runBridge(); return a && laneReads == 0; }},
 {"net9", "sleep forgets the approval; after wake the same paths are approved again", [] { net(); bothUp(); icmBeforeSleep(); size_t pa = boxes(0x10); bridgePathDeactivating(&tx1); bool quiet = boxes(0x10) == pa; bridgePathActivated(&tx1); ensureIcmReady("wakeScan"); evPeer(); runBridge(); peerBack(); runBridge(); bool up; bridgeSummary(&up); return quiet && pa == 0 && up && sent(ICM_APPROVE_XDOMAIN) == 2; }},
 {"net8", "a second run while the firmware is busy sends nothing more", [] { net(); evPeer(); bridgePathActivated(&rx1); bridgePathActivated(&tx1); gDuringSubmit = [] { gDuringSubmit = nullptr; bridgeCall->fn(nullptr, nullptr); }; runBridge(); bool up; bridgeSummary(&up); return up && sent(ICM_APPROVE_XDOMAIN) == 1; }},
 {"net8", "after three refusals a repeated peer event does not start over", [] { net(); gFirmware = [](uint8_t c) { if (c == ICM_APPROVE_XDOMAIN) answerXd(ICM_FLAGS_ERROR); }; bothUp(); while (runBridge()) {} for (int i = 0; i < 5; i++) { evPeer(); runBridge(); } return sent(ICM_APPROVE_XDOMAIN) == 3; }},
 {"net9", "sleep and wake with untouched paths: approved again, nothing taken down", [] { net(); bothUp(); icmBeforeSleep(); bool up; bridgeSummary(&up); bool forgot = !up; ensureIcmReady("wakeScan"); evPeer(); runBridge(); bool wait = sent(ICM_APPROVE_XDOMAIN) == 1; peerBack(); runBridge(); bridgeSummary(&up); return forgot && wait && up && sent(ICM_APPROVE_XDOMAIN) == 2 && boxes(0x10) == 0; }},
 // ---- the NHI port has no HopID limit, because the DROM of the NUC marks its adapter as disabled
 {"ring", "peer appears: the ring Apple picked is allowed, up to the last one", [] { net(); bool before = ringAllowed(6); evPeer(); return !before && ringAllowed(6) && ringAllowed(11) && !ringAllowed(12) && nhiPort.sets == 1; }},
 {"ring", "in place before Apple is told to rescan", [] { net(); static bool ok; ok = false; g.fn.cmStartRescan = [](ConnManager *) { ok = ringAllowed(6); }; evPeer(); run(g.evCall); run(g.rescanCall); return ok; }},
 {"ring", "peer that was there at boot, lanes off and on: allowed as well", [] { netBoot(); evPeer(); return ringAllowed(6); }},
 {"ring", "a limit Apple knows is left alone", [] { net(); nhiPort.maxIn = 7; evPeer(); return nhiPort.maxIn == 7 && nhiPort.sets == 0; }},
 {"ring", "set once, not again for every event, nor after a wake", [] { net(); evPeer(); evPeer(); peerBack(); sleepWake(); evPeer(); return nhiPort.sets == 1; }},
 {"ring", "register without a usable number: nothing set, the next event tries again", [] { net(); for (uint32_t bad : {0xffffffffu, 0u, 0x00010001u}) { reg(REG_CAPS) = bad; evPeer(); if (nhiPort.sets) return false; } reg(REG_CAPS) = 0x0001000c; evPeer(); return nhiPort.maxIn == 11; }},
 {"ring", "no NHI port, no controller, no mapping: no crash", [] { net(); g.fn.ctrlGetNHIPort = [](Controller *) -> Port * { return nullptr; }; evPeer(); g.fn.ctrlGetNHIPort = [](Controller *) { return &nhiPort; }; auto map = g.nhi; g.nhi = nullptr; evPeer(); g.nhi = map; return nhiPort.sets == 0; }},
 {"ring", "a disk does not change it", [] { net(); evConnected(true); run(g.evCall); return nhiPort.sets == 0; }},
 {"ring", "without -tbxbridge it stays as it was", [] { net(); g.bridge = false; evPeer(); return nhiPort.sets == 0; }},
 {"ring", "the firmware's 0x08 keeps the counters fresh, logged or not", [] { net(); uint32_t lines = g.gen; for (int i = 0; i < 20; i++) { IcmHdr h {}; h.code = ICM_XDOMAIN_PACKET_SENT; icmFrame(PDF_ICM_RESP, &h, sizeof(h)); if (i % 10 == 0) answerApprove(); }
	return g.gen - lines == 22 && g.stats.icmStrayResponses == 22; }},   // gen moves every time: counters are published
 // ---- for the same reason the NHI port has no number: Apple addresses it as port 0
 {"port", "hop entry of our transmit path goes to adapter 5, is shadowed and succeeds", [] { net(); hostAnswers(); evPeer(); auto w = hopEntry(0, 0); onTransmit(cp, &A, &w); Addr a = sentTo(w); int c = completions;
	RxCommand r; hdr(r.md.b, 0, ad(CFG_HOPS, 5, 12, 2, a.seq)); wrBE(r.md.b + 20, crc(r.md.b, 20)); r.len = 24; r.eof = PDF_READ; bool done = onReceive(cp, &r);
	return a.port == 5 && a.space == CFG_HOPS && a.offset == 12 && a.length == 2 && w.eof == PDF_READ && sealed(w) && done && completions == c + 1 && lastStatus == 0 && g.stats.xdPortFixes == 1; }},
 {"port", "Apple reads its entry back from there and accepts the answer", [] { net(); hostAnswers(); auto o = [] { return askRouter(0, ad(CFG_HOPS, 0, 12, 2, 2), {0, 0}); }; bool w = writeShadowed(CFG_HOPS, 0, 12, {0x80000808, 0x01800301}, {0, 0}); auto a = o();
	return w && a.taken && a.data[0] == 0x80000808 && a.data[1] == 0x01800301 && Addr::decode(rdBE(a.r.md.b + 8)).port == 0; }},
 {"port", "credits, the first step of a path, stay at port 0: that worked on the hardware", [] { net(); hostAnswers(); evPeer(); auto o = [](uint32_t seq) { return askRouter(0, ad(CFG_PORT, 0, 4, 1, seq), {0}); }; auto before = o(1); bool w = writeShadowed(CFG_PORT, 0, 4, {7}, {0}); auto after = o(2);
	return before.taken && before.data[0] == 0 && w && after.taken && after.data[0] == 7 && g.stats.xdPortFixes == 0; }},
 {"port", "counters of the NHI like its hop entries", [] { net(); hostAnswers(); bool w = writeShadowed(CFG_COUNTERS, 0, 3, {0, 0, 0}, {5, 6, 7}); auto a = askRouter(0, ad(CFG_COUNTERS, 0, 3, 3, 2), {5, 6, 7}); return w && a.taken && a.data[0] == 0 && a.data[2] == 0 && g.stats.xdPortFixes == 2; }},
 {"port", "answers to all other reads keep what the router wrote", [] { net(); hostAnswers(); evPeer(); askRouter(0, ad(CFG_HOPS, 0, 12, 2, 1), {1, 1}); for (uint32_t p = 1; p < 12; p++) { auto a = askRouter(0, ad(CFG_HOPS, p, 12, 2, p & 3), {p, p}); if (!a.taken || Addr::decode(rdBE(a.r.md.b + 8)).port != p) return false; }
	auto w = askRouter(0, ad(CFG_SWITCH, 0, 3, 1, 2), {7}); auto far = askRouter(3, ad(CFG_PORT, 0, 4, 1, 1), {9}); return w.taken && Addr::decode(rdBE(w.r.md.b + 8)).port == 5 && Addr::decode(rdBE(far.r.md.b + 8)).port == 0; }},
 {"port", "a damaged answer stays damaged", [] { net(); hostAnswers(); auto a = askRouter(0, ad(CFG_HOPS, 0, 12, 2, 1), {1, 1}, true); return !a.taken && !sealed(a.r) && Addr::decode(rdBE(a.r.md.b + 8)).port == 5; }},
 {"port", "whole login: both paths up, approved with Apple's numbers, taken down again", [] { net(); hostAnswers(); evPeer(); Path rx {&lane1, &nhiPort, 15, 6}, tx {&nhiPort, &lane1, 6, 8}; bool in = hopWrite(1, 30, 0x80000006, 0); bridgePathActivated(&rx); bool out = hopWrite(0, 12, 0x80000808, 0); bridgePathActivated(&tx); runBridge();
	bool ok = approvedWith(8, 6, 15, 6); bridgePathDeactivating(&tx); hopWrite(0, 12, 0, 0); return in && out && ok && pollForQNE(0, 12) == 0; }},
 {"port", "the router's own space keeps port 0", [] { net(); hostAnswers(); auto q = rd(0, ad(CFG_SWITCH, 0, 3, 1, 1)); auto q0 = q; onTransmit(cp, &A, &q); auto w = wr(0, ad(CFG_SWITCH, 0, 0x100, 1, 1), 5); onTransmit(cp, &A, &w); return !memcmp(q.md.b, q0.md.b, 64) && sentTo(w).port == 0 && g.stats.xdPortFixes == 0; }},
 {"port", "other ports, other routers and other requests are left alone", [] { net(); hostAnswers(); for (uint32_t p = 1; p < 12; p++) { auto w = hopEntry(0, p); onTransmit(cp, &A, &w); if (sentTo(w).port != p) return false; } auto w = hopEntry(3, 0); onTransmit(cp, &A, &w); bool other = sentTo(w).port == 0;
	TxCommand s; hdr(s.md.b, 0, 0); wrBE(s.md.b + 12, crc(s.md.b, 12)); s.len = 16; s.eof = PDF_PREPARE_TO_SLEEP; onTransmit(cp, &A, &s); return other && g.stats.xdPortFixes == 0; }},
 {"port", "the number comes from the router, not from a constant", [] { net(); hostAnswers(7); auto w = hopEntry(0, 0); onTransmit(cp, &A, &w); return sentTo(w).port == 7; }},
 {"port", "answers about an adapter, from another router or damaged do not teach it", [] { net(); hostAnswers(5); auto r = resp(1, 0, ad(CFG_PORT, 2, 1, 1, 1), 0); onReceive(cp, &r); auto o = resp(1, 1, ad(CFG_SWITCH, 3, 1, 1, 1), 0); onReceive(cp, &o); hostAnswers(9, true); auto w = hopEntry(0, 0); onTransmit(cp, &A, &w); return sentTo(w).port == 5; }},
 {"port", "nothing learned yet: request unchanged", [] { net(); g.hostAdapter = 0; auto w = hopEntry(0, 0); onTransmit(cp, &A, &w); return sentTo(w).port == 0 && g.stats.xdPortFixes == 0; }},
 {"port", "without -tbxbridge and in pass-through: unchanged", [] { net(); hostAnswers(); g.bridge = false; auto w = hopEntry(0, 0); onTransmit(cp, &A, &w); bool a = sentTo(w).port == 0; g.bridge = true; g.translate = false; auto v = hopEntry(0, 0); auto v0 = v; onTransmit(cp, &A, &v); return a && !memcmp(v.md.b, v0.md.b, 64); }},
 {"port", "refused requests are logged, 16 per connection, and still fail for Apple", [] { net(); hostAnswers(); evPeer(); uint32_t lines = g.gen; int c = completions; for (int i = 0; i < 30; i++) { auto w = hopEntry(0, 3); onTransmit(cp, &A, &w); auto e = errResp(0, 2); if (onReceive(cp, &e)) return false; } bool first = g.gen - lines == 16; peerBack(); lines = g.gen;
	auto w = hopEntry(0, 3); onTransmit(cp, &A, &w); auto e = errResp(0, 2); onReceive(cp, &e); return first && g.gen - lines == 1 && completions == c; }},
 // ---- end-to-end flow control on the transmit ring makes sending slow
 {"flow", "Apple wants it for a transmit queue: it stays off, and the log says so", [] { net(); uint32_t lines = g.gen; return !bridgeTxFlowControl(true) && g.gen == lines + 1; }},
 {"flow", "Apple does not want it: still off, nothing to say", [] { net(); uint32_t lines = g.gen; return !bridgeTxFlowControl(false) && g.gen == lines; }},
 {"flow", "-tbxtxe2e leaves the decision to Apple", [] { net(); g.bridgeTxE2E = true; uint32_t lines = g.gen; return bridgeTxFlowControl(true) && !bridgeTxFlowControl(false) && g.gen == lines; }},
 {"flow", "controller that is not supported: Apple decides", [] { gDevice = 0x1234; netBoot(); uint32_t lines = g.gen; return g.icmState == IcmState::NotSupported && bridgeTxFlowControl(true) && !bridgeTxFlowControl(false) && g.gen == lines; }},
 {"flow", "ICM not running: Apple decides", [] { reg(REG_FW_STS) = 0x80000120; netBoot(); return g.icmState == IcmState::NotIcm && bridgeTxFlowControl(true); }},
 // ---- other work per frame that leads to nothing without an IOMMU
 {"fast", "path down or never up: everything as Apple does it", [] { net(); dmaStub(); int c; Fifo q; auto slow = [&] { return !bridgeBound((TxCommand *)&c, nullptr) && !bridgeQueueEmpty(&q); }; auto quick = [&] { return bridgeBound((TxCommand *)&c, nullptr) && bridgeQueueEmpty(&q); }; bool before = slow(); evPeer(); bridgePathActivated(&rx1); bridgePathActivated(&tx1); before &= slow(); runBridge(); bool up = quick(); bridgePathDeactivating(&tx1); bool down = slow(); bridgePathActivated(&tx1); while (runBridge()) {} up &= quick(); evPeerGone(); return before && up && down && slow(); }},
 {"fast", "one of two paths goes: the other one stays quick; sleep ends both", [] { net(); bothUp(); evPeer(kPeer2, 3, 3); static Path tx {&nhiPort, &lane3, 3, 8}, rx {&lane3, &nhiPort, 9, 4}; bridgePathActivated(&rx); bridgePathActivated(&tx); while (runBridge()) {} Fifo q; bool two = bridgeQueueEmpty(&q); bridgePathDeactivating(&tx1); bool one = bridgeQueueEmpty(&q); icmBeforeSleep(); return two && one && !bridgeQueueEmpty(&q); }},
 {"fast", "command that has its DMA object stays, a new one is bound by Apple", [] { net(); bothUp(); dmaStub(); int c; bool has = bridgeBound((TxCommand *)&c, nullptr); dma = nullptr; return has && !bridgeBound((TxCommand *)&c, nullptr) && g.stats.xdFastBinds == 1; }},
 {"fast", "with a mapper binding is Apple's, error cases included", [] { net(); bothUp(); dmaStub(); int c, m; return !bridgeBound((TxCommand *)&c, &m) && g.stats.xdFastBinds == 0; }},
 {"fast", "function to ask for the DMA object missing: Apple binds, no crash", [] { net(); bothUp(); g.fn.txGetDMACommand = nullptr; int c; return !bridgeBound((TxCommand *)&c, nullptr); }},
 {"fast", "queue: only an empty one is skipped", [] { net(); bothUp(); Fifo q, item; bool e = bridgeQueueEmpty(&q); q.first = q.last = &item; bool f = !bridgeQueueEmpty(&q); q.first = q.last = &q.first; return e && f && bridgeQueueEmpty(&q) && !bridgeQueueEmpty(nullptr); }},
 {"fast", "each bit switches its own part", [] { net(); bothUp(); dmaStub(); int c; Fifo q; for (uint32_t bits = 0; bits <= FastAll; bits++) { g.bridgeFast = bits; if (bridgeBound((TxCommand *)&c, nullptr) != !!(bits & FastBind) || bridgeQueueEmpty(&q) != !!(bits & FastQueues) || bridgeBound((RxCommand *)&c, nullptr) != !!(bits & FastRxBind)
	|| asks(&q, false) != (bits & FastMapper ? 1 : 3) || asks(&q, true) != (bits & FastMapper ? 1 : 3)) return false; bridgePathDeactivating(&tx1); bridgePathActivated(&tx1); while (runBridge()) {} } return true; }},
 {"fast", "receiving: a buffer that has its DMA object keeps it, a new one is bound by Apple", [] { net(); bothUp(); dmaStub(); int c; bool has = bridgeBound((RxCommand *)&c, nullptr); dma = nullptr; return has && !bridgeBound((RxCommand *)&c, nullptr) && g.stats.xdFastRxBinds == 1 && g.stats.xdFastBinds == 0; }},
 {"fast", "receiving: with a mapper, without the function to ask, path down: Apple binds", [] { net(); dmaStub(); int c, m; bool down = !bridgeBound((RxCommand *)&c, nullptr); bothUp(); bool mapper = !bridgeBound((RxCommand *)&c, &m); g.fn.rxGetDMACommand = nullptr; return down && mapper && !bridgeBound((RxCommand *)&c, nullptr) && g.stats.xdFastRxBinds == 0; }},
 {"fast", "no mapper: asked once per queue and direction, then remembered", [] { net(); bothUp(); int tx, rx; bool once = asks(&tx, false) == 1 && asks(&rx, true) == 1 && asks(&tx, false) == 0 && asks(&rx, true) == 0; return once && g.stats.xdFastMapper[0] == 5 && g.stats.xdFastMapper[1] == 5; }},
 {"fast", "another queue asks for itself and gets its own answer", [] { net(); bothUp(); int a, b, m; asks(&a, true); bool own = mapperOf(&b, true, &m) == &m && mapperOf(&b, true, &m) == &m; return own && asks(&a, true) == 0 && asks(&a, false) == 1 && !bridgeNoMapper(nullptr, true) && !bridgeNoMapper(nullptr, false); }},
 {"fast", "a mapper is never remembered: every caller gets its reference from Apple", [] { net(); bothUp(); int q, m; asked = 0; for (int i = 0; i < 4; i++) if (mapperOf(&q, true, &m) != &m || mapperOf(&q, false, &m) != &m) return false; return asked == 8; }},
 {"fast", "path down: nothing remembered; a path that comes or goes makes a queue ask again", [] { net(); int q; bool down = asks(&q, true) == 3; bothUp(); bool up = asks(&q, true) == 1; bridgePathDeactivating(&tx1); down &= asks(&q, true) == 3; bridgePathActivated(&tx1); while (runBridge()) {} up &= asks(&q, true) == 1 && asks(&q, true) == 0; icmBeforeSleep(); return down && up && asks(&q, true) == 3; }},
 {"fast", "second connector comes up: the first queue asks once more, then stays quick", [] { net(); bothUp(); int q; asks(&q, true); evPeer(kPeer2, 3, 3); static Path tx {&nhiPort, &lane3, 3, 8}, rx {&lane3, &nhiPort, 9, 4}; bridgePathActivated(&rx); bridgePathActivated(&tx); while (runBridge()) {} return asks(&q, true) == 1 && asks(&q, true) == 0; }},
 {"fast", "queue code of 26.7.5 and 15.8.3 is recognised, anything else is not", [] { auto a = std::vector<uint8_t>(kDequeue26, kDequeue26 + 56); auto b = a; b[18] = 0x3a; b[19] = 0x7c; b[20] = 0xaf; b[34] = 0x53; if (!bridgeQueueLayoutKnown(a.data()) || !bridgeQueueLayoutKnown(b.data()) || bridgeQueueLayoutKnown(nullptr)) return false;
	for (int i : {10, 12, 16, 17, 22, 25, 29, 32}) { auto c = a; c[i] ^= 8; if (bridgeQueueLayoutKnown(c.data())) return false; } return true; }},
 // ---- diagnostics: the record of the two lanes
 {"lane", "a device comes: event and both lanes are noted, nothing is written", [] { net(); recordReady(); uint32_t n = lines(); evDevice(); run(g.evCall); run(g.laneCall); return lines() == n + 2 && has(n, "device connected, link 1") && has(n + 1, "lane 1 up, lane 2 up | 0824003c 0824003c") && laneWrites.empty() && !wrongFrames && g.laneCall->pending; }},
 {"lane", "same picture again: no new line; the first lane goes: one", [] { net(); recordReady(); run(g.laneCall); uint32_t n = lines(); run(g.laneCall); run(g.laneCall); bool same = lines() == n; laneReg[1] = 0x0414001c; run(g.laneCall); bool one = lines() == n + 1 && has(n, "lane 1 training, lane 2 up | 0414001c"); laneReg[1] = 0x0014401c; run(g.laneCall); return same && one && has(n + 1, "lane 1 off,") && laneWrites.empty(); }},
 {"lane", "link controller is read where Apple does, a change there is noted", [] { net(); recordReady(); run(g.laneCall); uint32_t n = lines(); lcReg[0x1a9] = 0x000301a0; run(g.laneCall); return lines() == n + 1 && has(n, "000301a0"); }},
 {"lane", "looks end half a minute after the last event and start again with the next", [] { net(); recordReady(); int k = 0; while (g.laneCall->pending && k < 50) { run(g.laneCall); k++; } evDevice(); run(g.evCall); return k == 10 && g.laneCall->pending; }},
 {"lane", "no answer: noted, the next look comes all the same", [] { net(); recordReady(); run(g.laneCall); uint32_t n = lines(); recordSilent = true; run(g.laneCall); bool said = lines() == n + 1 && has(n, "no answer") && g.laneCall->pending; recordSilent = false; run(g.laneCall); return said && lines() == n + 1; }},
 {"lane", "without -tbxbridge or once the ICM is unloaded: no read, no line", [] { ready(); uint32_t n = lines(); int reads = recordReads; evDevice(); run(g.evCall); run(g.laneCall); bool off = lines() == n && recordReads == reads; net(); recordReady(); icmBeforeSleep(); reads = recordReads; g.laneCall->pending = true; run(g.laneCall); return off && recordReads == reads && !g.laneCall->pending; }},
 {"lane", "lane reset: the same writes as before, with what the lanes said in between", [] { netBoot(); lcReg[0xff] = 0x00060500; evPeer(); uint32_t n = 0; laneWrites.clear(); runBridge(); while (laneLine(n) && !strstr(laneLine(n), "reset: lanes were")) n++; return laneWrites.size() == 4 && laneWrites[0].port == 1 && laneWrites[0].v == 0x0824403c && laneWrites[1].port == 2 && laneWrites[1].v == 0x0824403c && laneWrites[2].port == 1 && laneWrites[2].v == 0x0824003c && laneWrites[3].port == 2 && laneWrites[3].v == 0x0824003c && has(n, "reset: lanes were 0824003c 0824003c") && has(n + 1, "lane 1 was 0824403c while off, switched on with 0824003c -> 0x0") && has(n + 2, "lane 2 was") && g.stats.xdRetrains == 1; }},
 {"lane", "when the record is full the first lines stay", [] { net(); recordReady(); std::string first = laneLine(0); for (int i = 0; i < 500; i++) { laneReg[2] = 0x0824003c + (i & 1); run(g.laneCall); g.laneCall->pending = true; } return lines() == 400 && first == laneLine(0); }},
 {"review", "peer gone during pre-approval snapshot: no stale approval", [] {
    net(); recordReady(); snapModel(); g.trial = TrialSnap;
    evPeer(); bridgePathActivated(&rx1); bridgePathActivated(&tx1);
    gDuringSubmit = [] { gDuringSubmit = nullptr; evPeerGone(); };
    runBridge();
    return sent(ICM_APPROVE_XDOMAIN) == 0;
 }},
 {"review", "failed pre-approval snapshot: no unobserved approval", [] {
    net(); recordReady(); g.trial = TrialSnap; recordSilent = true;
    evPeer(); bridgePathActivated(&rx1); bridgePathActivated(&tx1); runBridge();
    return !sent(ICM_APPROVE_XDOMAIN);
 }},
 {"review", "power epoch changes invalidate in-flight snapshots", [] {
    net(); recordReady(); snapModel(); static int calls = 0;
    gDuringSubmit = [] { if (++calls == 1) g.powerEpoch++; };
    uint32_t n; return icmSnap(3) != kIOReturnSuccess && !snapSlot(0, &n) && calls == 1;
 }},
 {"review", "no switch change between peer loss and delayed disconnect", [] {
    net(); g.trial = TrialLateDrop; bothUp(); evPeerGone();
    return icmSetTrial(TrialNoDisconnect) == kIOReturnBusy && g.trial == TrialLateDrop;
 }},
 {"review", "sleep clears all trial switches", [] {
    net(); g.trial = TrialNoDisconnect | TrialSnap; icmBeforeSleep(); return g.trial == 0;
 }},
 {"review", "no switching during sleep preparation", [] {
    net(); g.goingDown = true; return icmSetTrial(TrialShortGap) != kIOReturnSuccess && g.trial == 0;
 }},
 {"review", "refused offsets inside a 16-dword block do not hide later registers", [] {
    net(); recordReady(); snapModel(); snapHoles = true;
    lcReg[0x176] = 0x11223344; lcReg[0x1a9] = 0x302201a0;
    IOReturn r = icmSnap(3); uint32_t n = 0; const uint32_t *w = snapSlot(0, &n);
    return r == kIOReturnSuccess && w && n == 1684 &&
           w[4 + 0x175] == 0xfffffffe && w[4 + 0x176] == 0x11223344 &&
           w[4 + 0x1a1] == 0xfffffffe && w[4 + 0x1a9] == 0x302201a0 &&
           w[4 + 0x400 + 0x30] == 0xfffffffe && w[4 + 0x400 + 0x37] == laneReg[1] &&
           w[4 + 0x500 + 0x30] == 0xfffffffe && w[4 + 0x500 + 0x37] == laneReg[2];
 }},
 // ---- experiments: one thing about the path done differently
 {"trial", "0 is the normal way: approved, both steps on a pull, a tick apart", [] { net(); bothUp(); evPeerGone(); uint64_t t = gNow; while (runBridge()) {} return sent(ICM_APPROVE_XDOMAIN) == 1 && boxes(0x10) == 2 && gNow - t >= 1000000; }},
 {"trial", "1: nothing approved, nothing to take down, no loop; a new login ends the same way", [] { net(); bool set = icmSetTrial(TrialNoApprove) == kIOReturnSuccess; evPeer(); bridgePathActivated(&rx1); bridgePathActivated(&tx1); int runs = 0; while (runBridge() && runs < 20) runs++; bool up = true; bridgeSummary(&up);
	bridgePathDeactivating(&rx1); bridgePathActivated(&rx1); while (runBridge() && runs < 20) runs++; evPeerGone(); while (runBridge() && runs < 20) runs++; return set && !up && runs < 5 && !sent(ICM_APPROVE_XDOMAIN) && !boxes(0x10); }},
 {"trial", "1: the same computer reported once more changes nothing, one snapshot is all", [] { net(); recordReady(); snapModel(); g.trial = TrialNoApprove | TrialSnap; evPeer(); bridgePathActivated(&rx1); bridgePathActivated(&tx1); while (runBridge()) {} evPeer(); int runs = 0; while (runBridge() && runs < 20) runs++; uint32_t w; return snapSlot(0, &w) && !snapSlot(1, &w) && !sent(ICM_APPROVE_XDOMAIN); }},
 {"trial", "2: approved, never a disconnect, neither on a pull nor on a logout, and no hop entry written", [] { net(); icmSetTrial(TrialNoDisconnect); way(8); bool up = false; bridgeSummary(&up); evPeerGone(); int runs = 0; while (runBridge() && runs < 20) runs++; bool pull = !boxes(0x10); evPeer(); while (runBridge() && runs < 20) runs++; bridgePathDeactivating(&rx8); while (runBridge() && runs < 20) runs++;
	return up && pull && runs < 8 && !boxes(0x10) && !boxes(0x11) && hopWrites.empty(); }},
 {"trial", "4: the second step follows within 50 us, data 1 then 2", [] { net(); bothUp(); g.trial = TrialShortGap; static std::vector<uint64_t> at; at.clear(); gOnDelay = [] { size_t n = mailboxCmds.size(); mailboxModel(); if (mailboxCmds.size() > n) at.push_back(gNow); }; evPeerGone(); mailboxCmds.clear(); mailboxData.clear(); while (runBridge()) {} gOnDelay = nullptr;
	return at.size() == 2 && at[1] - at[0] <= 60000 && mailboxData == std::vector<uint32_t> {1, 2} && boxes(0x10) == 2; }},
 {"trial", "4: a firmware that takes its time is still waited for", [] { net(); bothUp(); g.trial = TrialShortGap; evPeerGone(); while (runBridge()) {} return boxes(0x10) == 2; }},
 {"trial", "8: pull: nothing at once, then with the first path Apple lets go of, and only once", [] { net(); bothUp(); g.trial = TrialLateDrop; evPeerGone(); int runs = 0; while (runBridge() && runs < 20) runs++; bool wait = !boxes(0x10) && runs < 3; bridgePathDeactivating(&rx1); bool now = boxes(0x10) == 2; bridgePathDeactivating(&tx1); while (runBridge() && runs < 20) runs++; run(bridgeTimer); return wait && now && boxes(0x10) == 2; }},
 {"trial", "8: Apple keeps its paths: the timer does it after five seconds", [] { net(); bothUp(); g.trial = TrialLateDrop; evPeerGone(); while (runBridge()) {} bool timer = bridgeTimer->pending; run(bridgeTimer); bool early = boxes(0x10); gNow += 5100000000ULL; bridgeTimer->pending = true; run(bridgeTimer); return timer && !early && boxes(0x10) == 2; }},
 {"trial", "8: the computer is back before that: old path down first, then approved", [] { net(); bothUp(); g.trial = TrialLateDrop; evPeerGone(); while (runBridge()) {} evPeer(); while (runBridge()) {} bool wait = sent(ICM_APPROVE_XDOMAIN) == 1; gNow += 5100000000ULL; bridgeTimer->pending = true; run(bridgeTimer); while (runBridge()) {} bool up = false; bridgeSummary(&up); return wait && up && boxes(0x10) == 2 && sent(ICM_APPROVE_XDOMAIN) == 2; }},
 {"trial", "8: sleep in between: nothing is left over for after the wake", [] { net(); bothUp(); g.trial = TrialLateDrop; evPeerGone(); while (runBridge()) {} icmBeforeSleep(); size_t n = boxes(0x10); gNow += 6000000000ULL; bridgeTimer->pending = true; run(bridgeTimer); return !n && !boxes(0x10); }},
 {"trial", "16: Apple decides about the transmit queue", [] { net(); bool off = !bridgeTxFlowControl(true); g.trial = TrialTxE2E; return off && bridgeTxFlowControl(true) && !bridgeTxFlowControl(false); }},
 {"trial", "switches: not with a computer there, not unknown ones, not without -tbxbridge", [] { ready(); bool off = icmSetTrial(1) == kIOReturnNotReady; net(); bool bad = icmSetTrial(TrialAll + 1) == kIOReturnBadArgument; evPeer(); bool busy = icmSetTrial(1) == kIOReturnBusy; evPeerGone(); while (runBridge()) {} return off && bad && busy && !g.trial && icmSetTrial(0x22) == kIOReturnSuccess && g.trial == 0x22; }},
#ifdef TBX_HAS_CLEAN
 {"trial", "64: waits for Apple's paths, then restores NHI +0x5, switch +0x2b (RW and RW1C) and hops on empty lanes", [] {
    net(); g.hostAdapter = 5; g.trial = TrialClean; sw2bW1c = true;
    evPeer(); bridgePathActivated(&rx8); bridgePathActivated(&tx1); while (runBridge()) {}
    lcReg[0x2b] = 0xffff0020; portReg[{5, 5}] = 0x0380580b; portReg[{2, 6}] = 1;
    hopReg[{1, 16}] = 0x00182806; hopReg[{1, 17}] = 0x0180c401;
    hopReg[{5, 2}] = 0x00180808; hopReg[{5, 3}] = 0x02804401;
    empty(); evPeerGone(); while (runBridge()) {}
    const bool waited = portReg[{5, 5}] == 0x0380580b && lcReg[0x2b] == 0xffff0020;
    bridgePathDeactivating(&tx1); bridgePathDeactivating(&rx8); while (runBridge()) {}
    return waited && portReg[{5, 5}] == 0x0000580b && lcReg[0x2b] == 0xffff0000 && portReg[{2, 6}] == 0 &&
           hopReg[{1, 16}] == 0 && hopReg[{1, 17}] == 0x22000001 &&
           hopReg[{5, 2}] == 0 && hopReg[{5, 3}] == 0x22000001;
 }},
 {"trial", "64: non-empty lanes abort register restore without writing anything", [] {
    net(); g.hostAdapter = 5; g.trial = TrialClean;
    evPeer(); bridgePathActivated(&rx8); bridgePathActivated(&tx1); while (runBridge()) {}
    lcReg[0x2b] = 0xffff0020; portReg[{5, 5}] = 0x0380580b;
    evPeerGone(); bridgePathDeactivating(&tx1); bridgePathDeactivating(&rx8); while (runBridge()) {}
    return portReg[{5, 5}] == 0x0380580b && lcReg[0x2b] == 0xffff0020;
 }},
 {"trial", "192: clean + reload cycles empty lanes off/on, sends DRV_UNLOADS and re-handshakes", [] {
    net(); g.hostAdapter = 5; g.trial = TrialClean | TrialCleanReload;
    evPeer(); bridgePathActivated(&rx8); bridgePathActivated(&tx1); while (runBridge()) {}
    lcReg[0x2b] = 0xffff0020; portReg[{5, 5}] = 0x0380580b;
    empty(); laneWrites.clear(); size_t rdy = sent(ICM_DRIVER_READY);
    evPeerGone(); bridgePathDeactivating(&tx1); bridgePathDeactivating(&rx8); while (runBridge()) {}
    return portReg[{5, 5}] == 0x0000580b && lcReg[0x2b] == 0xffff0000 &&
           laneWrites.size() == 4 && mbox(NHI_MAILBOX_DRV_UNLOADS) && sent(ICM_DRIVER_READY) == rdy + 1 &&
           g.icmState == IcmState::Ready;
 }},
#endif
#ifdef TBX_HAS_CIO
 {"cio", "mode 1 probe finds VSEC 0x1234 past earlier VSEC, reads sw0/lc1a0, writes nothing", [] {
    cioModelInit(); uint32_t fw0 = reg(REG_FW_STS); size_t mb = mailboxCmds.size();
    IOReturn r = icmCioReset(CioProbe);
    return r == kIOReturnSuccess && g.vsecOff == 0x540u && cioWrites.empty() && reg(REG_FW_STS) == fw0 && mailboxCmds.size() == mb;
 }},
 {"cio", "mode 2 sends DRV_UNLOADS and 0x50 BIT(9) without touching FW_STS, re-handshakes", [] {
    cioModelInit(); uint32_t fw0 = reg(REG_FW_STS); size_t rdy = sent(ICM_DRIVER_READY);
    gOnCioReset = [](uint32_t) { cioSw[0x1a0] = 0x01003300u; };
    IOReturn r = icmCioReset(CioOnly);
    return r == kIOReturnSuccess && mbox(NHI_MAILBOX_DRV_UNLOADS) && reg(REG_FW_STS) == fw0 &&
           cioWrites.size() == 1 && cioWrites[0].space == CFG_SWITCH && cioWrites[0].port == 0 &&
           cioWrites[0].offset == AR_CIO_RESET_REG && cioWrites[0].val == AR_CIO_RESET_BIT &&
           cioSw[0x1a0] == 0x01003300u && sent(ICM_DRIVER_READY) == rdy + 1 && g.icmState == IcmState::Ready;
 }},
 {"cio", "mode 3 sets CIO_RESET_REQ without ICM_EN_INVERT, polls ARC reboot, re-handshakes", [] {
    cioModelInit(); size_t rdy = sent(ICM_DRIVER_READY);
    static int ticks = 0; static uint32_t fwAtTrigger = 0; ticks = 0; fwAtTrigger = 0;
    gOnCioReset = [](uint32_t fw) { fwAtTrigger = fw; reg(REG_FW_STS) = 0x00000121u; cioSw[0x1a0] = 0x01003300u; };
    gOnSleep = [] { mailboxModel(); if ((reg(REG_FW_STS) & REG_FW_STS_NVM_AUTH_DONE) == 0 && ++ticks >= 3) reg(REG_FW_STS) = 0x80000121u; };
    IOReturn r = icmCioReset(CioReq);
    return r == kIOReturnSuccess && (fwAtTrigger & REG_FW_STS_CIO_RESET_REQ) &&
           !(fwAtTrigger & (REG_FW_STS_ICM_EN_INVERT | REG_FW_STS_ICM_EN_CPU)) &&
           ticks >= 3 && sent(ICM_DRIVER_READY) == rdy + 1 && g.icmState == IcmState::Ready;
 }},
 {"cio", "mode 4 polarity flip clears ICM_EN, auto-recovers by toggling INVERT back", [] {
    cioModelInit(); size_t rdy = sent(ICM_DRIVER_READY);
    static int triggers = 0; static uint32_t fw1 = 0, fw2 = 0; triggers = 0; fw1 = fw2 = 0;
    gOnCioReset = [](uint32_t fw) {
        triggers++;
        if (triggers == 1) { fw1 = fw; reg(REG_FW_STS) = (fw & ~(REG_FW_STS_NVM_AUTH_DONE | REG_FW_STS_ICM_EN)); }
        else { fw2 = fw; reg(REG_FW_STS) = 0x80000121u; reg(REG_OUTMAIL_CMD) = 0x800003f5u; cioSw[0x1a0] = 0x01003300u; }
    };
    IOReturn r = icmCioReset(CioFull);
    return r == kIOReturnSuccess && triggers == 2 &&
           (fw1 & REG_FW_STS_ICM_EN_INVERT) && (fw1 & REG_FW_STS_ICM_EN_CPU) &&
           !(fw2 & REG_FW_STS_ICM_EN_INVERT) && (fw2 & REG_FW_STS_CIO_RESET_REQ) &&
           cioWrites.size() == 2 && sent(ICM_DRIVER_READY) == rdy + 1 && g.icmState == IcmState::Ready;
 }},
 {"cio", "non-empty lane aborts reset with zero writes", [] {
    cioModelInit(); cioPort[{1, kLaneCs1}] = 0x0824003cu; size_t mb = mailboxCmds.size();
    return icmCioReset(CioOnly) == kIOReturnBusy && cioWrites.empty() && mailboxCmds.size() == mb;
 }},
 {"cio", "active DP-IN hop (p9:8 or p10:9) aborts reset with zero writes", [] {
    cioModelInit(); cioHops[{9, 16}] = kHopEnabled | 8u;
    IOReturn r1 = icmCioReset(CioReq);
    cioHops[{9, 16}] = 0u; cioHops[{10, 18}] = kHopEnabled | 9u;
    IOReturn r2 = icmCioReset(CioReq);
    return r1 == kIOReturnBusy && r2 == kIOReturnBusy && cioWrites.empty();
 }},
 {"cio", "active PCIe hop (p6:8) aborts reset with zero writes", [] {
    cioModelInit(); cioHops[{6, 16}] = 0x800e0808u;
    return icmCioReset(CioOnly) == kIOReturnBusy && cioWrites.empty();
 }},
 {"cio", "active bridge peer aborts reset with zero writes", [] {
    cioModelInit(); evPeer();
    return icmCioReset(CioOnly) == kIOReturnBusy && cioWrites.empty();
 }},
 {"cio", "wiped Ring 0 returns kIOReturnOffline and never sends DRIVER_READY", [] {
    cioModelInit(); size_t rdy = sent(ICM_DRIVER_READY);
    gOnCioReset = [](uint32_t) { reg(REG_TX_RING0_OPTIONS) = 0u; reg(REG_TX_RING0_CONS_PROD) = 0u; };
    IOReturn r = icmCioReset(CioOnly);
    return r == kIOReturnOffline && sent(ICM_DRIVER_READY) == rdy && g.icmState == IcmState::Unloaded;
 }},
 {"cio", "sleep during CIO poll aborts immediately without hanging icmBeforeSleep", [] {
    cioModelInit(); static bool slept = false; slept = false;
    gOnCioReset = [](uint32_t) { reg(REG_FW_STS) = 0x00000121u; };
    gOnSleep = [] { mailboxModel(); if (!slept && (reg(REG_FW_STS) & REG_FW_STS_NVM_AUTH_DONE) == 0) { slept = true; icmBeforeSleep(); } };
    IOReturn r = icmCioReset(CioReq);
    return slept && r == kIOReturnAborted && g.icmState == IcmState::Unloaded;
 }},
 {"cio", "invalid mode, missing VSEC, or bad sw0 vendor fails safely", [] {
    cioModelInit(0u);
    IOReturn badMode = icmCioReset(0);
    IOReturn badMode5 = icmCioReset(5);
    IOReturn noVsec = icmCioReset(CioProbe);
    cioModelInit(); cioSw[0x00] = 0x12345678u;
    IOReturn badSw = icmCioReset(CioOnly);
    return badMode == kIOReturnBadArgument && badMode5 == kIOReturnBadArgument &&
           noVsec == kIOReturnNotFound && badSw == kIOReturnNoDevice && cioWrites.empty();
 }},
#endif
 {"snap", "all registers that answer, holes marked, nothing written", [] { net(); recordReady(); snapModel(); lcReg[0x1a9] = 0x302201a0; hopReg[{1, 16}] = 0x80182806; laneWrites.clear(); hopWrites.clear(); IOReturn r = icmSnap(7); uint32_t n = 0; const uint32_t *w = snapSlot(0, &n); if (r || !w || n != 1684) return false;
	return w[1] == 7 && w[4 + 0x1a9] == 0x302201a0 && w[4 + 0x300] == 0xfffffffe && w[4 + 0x3ff] == 0xfffffffe && w[4 + 0x400 + 0x37] == laneReg[1] && w[4 + 0x600 + 0x40] == 0x80182806 && laneWrites.empty() && hopWrites.empty() && !snapSlot(1, &n); }},
 {"snap", "no answer at all: given up soon, said so, and usable again", [] { net(); recordReady(); recordSilent = true; uint64_t t = gNow; IOReturn r = icmSnap(1); bool soon = gNow - t < 5000000000ULL; recordSilent = false; snapModel(); return r == kIOReturnNotResponding && soon && icmSnap(2) == kIOReturnSuccess; }},
 {"snap", "the newest 16 are kept, oldest first", [] { net(); recordReady(); snapModel(); for (uint32_t i = 1; i <= 20; i++) icmSnap(i); uint32_t n; for (uint32_t i = 0; i < 16; i++) { const uint32_t *w = snapSlot(i, &n); if (!w || w[1] != i + 5) return false; } return !snapSlot(16, &n); }},
 {"snap", "with the ICM unloaded or without -tbxbridge: nothing is read", [] { ready(); int reads = recordReads; bool off = icmSnap(1) == kIOReturnNotReady; net(); recordReady(); icmBeforeSleep(); reads = recordReads; return off && icmSnap(1) == kIOReturnNotReady && recordReads == reads; }},
 {"snap", "32: right before the path is approved, which still goes through", [] { net(); recordReady(); snapModel(); g.trial = TrialSnap; evPeer(); bridgePathActivated(&rx1); bridgePathActivated(&tx1); static bool before; before = false; gFirmware = [](uint8_t c) { uint32_t n; if (c == ICM_APPROVE_XDOMAIN) { before = snapSlot(0, &n); answerXd(); } }; while (runBridge()) {} bool up = false; bridgeSummary(&up); return before && up; }},
 // ---- the way in of a computer that left (2026-12-29: HopID 8 of a Linux computer, the one an X5 needs)
 {"sweep", "computer pulled: its entry is still on and leads to the NHI, so it is switched off", [] { net(); way(8); evPeerGone(); while (runBridge()) {} return hopWrites.size() == 1 && hopWrites[0].first == 1 && hopWrites[0].second == 0x000e2806 && boxes(0x10) == 2 && !wrongFrames; }},
 {"sweep", "the firmware has cleared it: nothing is written", [] { net(); way(8); evPeerGone(); hopReg[{1, 16}] = 0; while (runBridge()) {} return hopWrites.empty() && !wrongFrames; }},
 {"sweep", "the entry already belongs to a disk (leads to a PCIe adapter): untouched", [] { net(); way(8); evPeerGone(); hopReg[{1, 16}] = 0x800e3008; while (runBridge()) {} return hopWrites.empty() && hopReg[{1, 16}] == 0x800e3008; }},
 {"sweep", "computer logs out: looked at by the thread, not in Apple's call", [] { net(); way(8); int before = recordReads; bridgePathDeactivating(&rx8); bool later = recordReads == before && hopWrites.empty(); while (runBridge()) {} return later && hopWrites.size() == 1; }},
 {"sweep", "back at once: the old entry goes first, the one the firmware makes for the new path stays", [] { net(); way(8); gFirmware = [](uint8_t c) { if (c == ICM_DRIVER_READY) answerReady(); if (c == ICM_APPROVE_XDOMAIN) { hopReg[{1, 16}] = 0x800e2806; answerXd(); } }; evPeerGone(); evPeer(); while (runBridge()) {} bool first = hopWrites.size() == 1 && hopReg[{1, 16}] == 0x800e2806; bridgePathActivated(&rx8); bridgePathActivated(&tx1); while (runBridge()) {} bool up = false; bridgeSummary(&up); return first && up && hopWrites.size() == 2 && hopReg[{1, 16}] == 0x800e2806; }},
 {"sweep", "the NHI's adapter is not known: nothing is written", [] { net(); way(8); g.hostAdapter = 0; uint32_t was; carrierSeq = carrierSeq; IOReturn r = icmSweepHop(1, 8, &was); return r == kIOReturnNotFound && was == 0x800e2806 && hopWrites.empty(); }},
 {"sweep", "no answer: said, no write, and the next computer is approved all the same", [] { net(); way(8); evPeerGone(); recordSilent = true; while (runBridge()) {} recordSilent = false; bool quiet = hopWrites.empty(); evPeer(); bridgePathActivated(&rx8); bridgePathActivated(&tx1); while (runBridge()) {} bool up = false; bridgeSummary(&up); return quiet && up; }},
 {"sweep", "sleep: nothing is looked at with the ICM unloaded", [] { net(); way(8); evPeerGone(); icmBeforeSleep(); int before = recordReads; while (runBridge()) {} return recordReads == before && hopWrites.empty(); }},
 // ---- which of our two UUIDs the peer uses
 {"name", "peer asked before the ICM event: from its first property request on we keep Apple's UUID", [] { net(); auto a = disc<TxCommand>(PDF_XDOMAIN_RESP, XDP_UUID_RESPONSE, 7); putUuid(a.md.b, 8, kApple); sealX(a); onTransmit(cp, &A, &a); bool told = hasUuid(a.md.b, 8, kApple); evPeer();
	auto r = peerAsks(kApple); bool passed = !onReceive(cp, &r) && hasUuid(r.md.b, 12, kApple) && sealed(r); return told && passed && weLogInAs(kApple); }},
 {"name", "a login addressed to Apple's UUID counts as well", [] { net(); evPeer(); bool before = weLogInAs(kIcm); auto r = peerLogsIn(kApple); onReceive(cp, &r); return before && hasUuid(r.md.b, 11, kApple) && weLogInAs(kApple); }},
 {"name", "the peer changes over to the ICM's UUID: so do we", [] { net(); evPeer(); auto r = peerAsks(kApple); onReceive(cp, &r); auto r2 = peerLogsIn(kIcm); onReceive(cp, &r2); return hasUuid(r2.md.b, 11, kApple) && weLogInAs(kIcm); }},
 {"name", "a peer that uses the ICM's UUID all along changes nothing", [] { net(); evPeer(); auto r = peerAsks(kIcm); onReceive(cp, &r); return hasUuid(r.md.b, 12, kApple) && sealed(r) && weLogInAs(kIcm); }},
 {"name", "an answer only repeats what we wrote: does not count", [] { net(); evPeer(); auto r = disc<RxCommand>(PDF_XDOMAIN_RESP, 4, 20); putUuid(r.md.b, 8, kPeer); putUuid(r.md.b, 12, kApple); sealX(r); onReceive(cp, &r); return weLogInAs(kIcm); }},
 {"name", "damaged, foreign or short frames do not count", [] { net(); evPeer(); auto r = peerLogsIn(kApple); r.md.b[70] ^= 1; onReceive(cp, &r); auto f = peerLogsIn(kPeer2); onReceive(cp, &f); auto h = xd<RxCommand>(PDF_XDOMAIN_RESP, 1, kIpProto, 6); sealX(h); onReceive(cp, &h); return weLogInAs(kIcm); }},
 {"name", "repeated event keeps it, a new connection starts over", [] { net(); evPeer(); auto r = peerAsks(kApple); onReceive(cp, &r); evPeer(); bool kept = weLogInAs(kApple); peerBack(); return kept && weLogInAs(kIcm); }},
 {"name", "identical UUIDs: nothing to choose, frames untouched", [] { domainBase = kIcm; net(); evPeer(); auto r = peerAsks(kIcm); auto r0 = r; onReceive(cp, &r); return !memcmp(r.md.b, r0.md.b, 256) && g.stats.xdUuidSwaps == 0; }},
 // ---- the firmware does not take a path down at the first try
 {"drop", "one failure: asked again, then quiet", [] { net(); bothUp(); static int n = 0; gMailboxFails = [](uint32_t c) { return c == 0x10 && n++ == 0; }; bridgePathDeactivating(&rx1); bool again = runBridge(); return again && boxes(0x10) == 4 && !runBridge(); }},
 {"drop", "second step fails: counts as a failure too", [] { net(); bothUp(); static int n = 0; gMailboxFails = [](uint32_t c) { return c == 0x10 && n++ == 1; }; bridgePathDeactivating(&rx1); runBridge(); return boxes(0x10) == 4; }},
 {"drop", "new login meanwhile: approved only after the old path is down", [] { net(); bothUp(); static int n = 0; static size_t approvedAt; approvedAt = 0; gMailboxFails = [](uint32_t c) { return c == 0x10 && n++ < 4; };
	bridgePathDeactivating(&rx1); static Path rx2 {&lane1, &nhiPort, 11, 2}; bridgePathActivated(&rx2); runBridge(); bool wait = sent(ICM_APPROVE_XDOMAIN) == 1; runBridge(); bool up; bridgeSummary(&up); return wait && up && sent(ICM_APPROVE_XDOMAIN) == 2 && approvedWith(8, 1, 11, 2) && boxes(0x10) == 6; }},
 {"drop", "another run of the thread between the two steps: approved only after the second", [] { net(); bothUp(); evPeerGone(); evPeer(); static bool early = false, ran = false; gOnSleep = [] { bool pending = reg(REG_INMAIL_CMD) & REG_INMAIL_OP_REQUEST; mailboxModel(); if (!pending && !ran && boxes(0x10) == 1) { ran = true; bridgeTimer->fn(nullptr, nullptr); early = sent(ICM_APPROVE_XDOMAIN) != 1; } }; runBridge(); bool up; bridgeSummary(&up); return ran && !early && up && boxes(0x10) == 2 && sent(ICM_APPROVE_XDOMAIN) == 2; }},
 {"drop", "never works: three tries, then a new login goes ahead anyway", [] { net(); bothUp(); gMailboxFails = [](uint32_t c) { return c == 0x10; }; bridgePathDeactivating(&rx1); while (runBridge()) {} bool three = boxes(0x10) == 6; bridgePathActivated(&rx1); runBridge(); bool up; bridgeSummary(&up); return three && up && sent(ICM_APPROVE_XDOMAIN) == 2 && boxes(0x10) == 6; }},
 {"drop", "peer unplugged and the firmware complains: bounded as well", [] { net(); bothUp(); gMailboxFails = [](uint32_t c) { return c == 0x10; }; evPeerGone(); int runs = 0; while (runBridge() && runs < 20) runs++; return runs == 3 && boxes(0x10) == 6; }},
 {"drop", "a new path gets its own three tries", [] { net(); bothUp(); static bool bad; bad = true; gMailboxFails = [](uint32_t c) { return c == 0x10 && bad; }; bridgePathDeactivating(&rx1); while (runBridge()) {} bridgePathActivated(&rx1); runBridge(); size_t n = boxes(0x10); bridgePathDeactivating(&rx1); while (runBridge()) {} return boxes(0x10) == n + 6; }},
 {"drop", "sleep ends the retries", [] { net(); bothUp(); gMailboxFails = [](uint32_t c) { return c == 0x10; }; bridgePathDeactivating(&rx1); icmBeforeSleep(); size_t n = boxes(0x10); while (runBridge()) {} return n == 2 && boxes(0x10) == 2; }},
 {"net9", "after shutdown nothing is sent", [] { net(); evPeer(); bridgePathActivated(&rx1); bridgePathActivated(&tx1); icmBeforeShutdown(); size_t m = mailboxCmds.size(); runBridge(); bridgePathDeactivating(&tx1); return sent(ICM_APPROVE_XDOMAIN) == 0 && mailboxCmds.size() == m; }},
 {"net9", "peer event still leads to exactly one rescan", [] { net(); evPeer(); run(g.evCall); run(g.rescanCall); return rescans == 1; }},
};
int main() {
	int ok = 0;
	for (auto &c : checks) {
		fflush(stdout); pid_t p = fork();
		if (!p) { setup(); bool r = c.f() && !wrongFrames; fflush(stdout); _exit(r ? 0 : 1); }
		int st = 0; waitpid(p, &st, 0); bool pass = WIFEXITED(st) && WEXITSTATUS(st) == 0; ok += pass;
		printf("%s  %-4s  %s%s\n", pass ? "PASS" : "FAIL", c.group, c.name, WIFSIGNALED(st) ? "  [crashed]" : "");
	}
	printf("%d of %zu passed\n", ok, checks.size()); return ok != (int)checks.size();
}
