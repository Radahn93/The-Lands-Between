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
static void laneModel(TxCommand &t) {
	Addr a = Addr::decode(rdBE(t.md.b + 8)); bool w = t.eof == PDF_WRITE; uint32_t v = w ? rdBE(t.md.b + 12) : 0;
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
	else if (t.eof == PDF_WRITE || Addr::decode(rdBE(t.md.b + 8)).space == CFG_PORT) { laneModel(t); if (carrierDone) return carrierStatus; }
	gNow += 800000000ULL; return carrierDone ? carrierStatus : kIOReturnTimeout; }

static IOPCIDevice pci; static IOService ctrl;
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
static const uint8_t kDequeue26[56] {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x50, 0x49, 0x89, 0xfe, 0x48, 0x8b, 0x7f, 0x20, 0xe8, 0x42, 0x88, 0x90, 0xfd, 0x49, 0x8d, 0x7e, 0x10, 0x49, 0x8b, 0x5e, 0x10, 0x48, 0x39, 0xdf, 0x74, 0x37, 0x48, 0x8b, 0x43, 0x10, 0x48, 0x8b, 0x4b, 0x18, 0x48, 0x39, 0xf8, 0x48, 0x89, 0xc2, 0x49, 0x0f, 0x44, 0xd6, 0x48, 0x39, 0xf9};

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
