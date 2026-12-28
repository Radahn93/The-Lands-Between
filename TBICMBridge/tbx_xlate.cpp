//
//  tbx_xlate.cpp
//  TBICMBridge
//
//  Packet-level translation. Runs inside Apple's control-path work loop:
//
//    TX: IOThunderboltControlPath::checkPacketUnderSizeLimit(cmd, tx)
//        Called by submitRequestQueueWorkToTransmitter() and
//        submitResponseQueueWorkToTransmitter() right after cmd->prepareForExecution(tx)
//        and right before the transmit queue gets the frame (verified in 9.3.3).
//
//    RX: IOThunderboltControlPath::rxCommandCallback(ctx, status, rx)
//        Every received control frame passes here before listeners
//        (IOThunderboltSwitch::listenerCallback etc.) and before the outstanding request's
//        processResponse(). Calling the original with kIOReturnAborted only recycles the frame.
//
//  Write handling ("the write is swallowed and the shadow copy answers read-backs"):
//    A WRITE frame is rewritten in place into a READ of the very same address/length. The
//    hardware answers with the current value, which gives us the bits Apple tried to change
//    (mask = hw ^ apple). The write command is then completed with success through Apple's own
//    IOThunderboltControlPath::completeCommand(), exactly like a matching write response would.
//    Later READ responses that cover a shadowed dword are patched: (hw & ~mask) | (apple & mask).
//

#include "tbx.hpp"
#include <kern/clock.h>

namespace tbx {

// ---------------------------------------------------------------------------------------------
// Shadow store
// ---------------------------------------------------------------------------------------------

struct ShadowEntry {
	uint64_t route;
	uint32_t sub;      // space << 19 | port << 13 | offset
	uint32_t val;      // Apple's value, wire order
	uint32_t mask;     // pinned bits, wire order
	uint16_t reads;    // read-backs since last write (auto-unpin heuristic)
	uint8_t  state;    // 0 empty, 1 used, 2 tombstone
	uint8_t  pad;
	uint32_t lastReadMs;  // ms since boot of the last overlaid read (auto-unpin counts bursts only)
	uint32_t pad2;
};

static inline uint32_t nowMs() {
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return (uint32_t)(ns / 1000000ULL);
}

// Auto-unpin is meant for Apple polling a self-clearing bit it wrote (an IECS doorbell, a
// command word): many reads in a short burst. 0.1.0-pre.5 also unpinned switch +0x4 after 32
// routine status reads spread over 100 s. Reads further apart than this restart the count.
static constexpr uint32_t kUnpinBurstMs = 2000;

static constexpr uint32_t kShadowCap = 4096;   // power of two
static ShadowEntry *gShadow = nullptr;
static ShadowEntry *gScratch = nullptr;        // preallocated, used to compact under the spinlock
static uint32_t gShadowUsed = 0;
static uint32_t gShadowTomb = 0;

static inline uint32_t subKey(uint32_t space, uint32_t port, uint32_t offset) {
	if (space == CFG_SWITCH)
		port = 0;              // router space has no port; Apple sends 0, responses carry the upstream port
	return (space & 3) << 19 | (port & 0x3f) << 13 | (offset & 0x1fff);
}

static inline uint32_t shadowHash(uint64_t route, uint32_t sub) {
	uint64_t h = route * 0x9E3779B97F4A7C15ULL ^ (uint64_t)sub * 0xC2B2AE3D27D4EB4FULL;
	h ^= h >> 29;
	return (uint32_t)h & (kShadowCap - 1);
}

// caller holds g.lock
static ShadowEntry *shadowLookup(uint64_t route, uint32_t sub, bool create) {
	if (!gShadow)
		return nullptr;
	uint32_t i = shadowHash(route, sub);
	ShadowEntry *tomb = nullptr;
	for (uint32_t n = 0; n < kShadowCap; n++, i = (i + 1) & (kShadowCap - 1)) {
		ShadowEntry *e = &gShadow[i];
		if (e->state == 0) {
			if (!create)
				return nullptr;
			ShadowEntry *slot = tomb ? tomb : e;
			if (tomb && gShadowTomb) gShadowTomb--;
			slot->route = route;
			slot->sub = sub;
			slot->val = slot->mask = 0;
			slot->reads = 0;
			slot->lastReadMs = 0;          // a recycled tombstone keeps the old entry's timestamp
			slot->state = 1;
			gShadowUsed++;
			return slot;
		}
		if (e->state == 2) {
			if (!tomb) tomb = e;
			continue;
		}
		if (e->route == route && e->sub == sub)
			return e;
	}
	if (create && tomb) {
		if (gShadowTomb) gShadowTomb--;
		tomb->route = route;
		tomb->sub = sub;
		tomb->val = tomb->mask = 0;
		tomb->reads = 0;
		tomb->lastReadMs = 0;
		tomb->state = 1;
		gShadowUsed++;
		return tomb;
	}
	return nullptr;
}

static inline void shadowRemove(ShadowEntry *e) {
	e->state = 2;
	if (gShadowUsed) gShadowUsed--;
	gShadowTomb++;
}

// caller holds g.lock. Tombstones make misses probe further and further; rebuild the table
// once a quarter of it is tombstones (rare: only after unpins and disconnect clears).
static void shadowMaybeCompact() {
	if (!gShadow || gShadowTomb < kShadowCap / 4)
		return;
	if (gShadowUsed == 0 || !gScratch) {
		if (gShadowUsed == 0) {
			bzero(gShadow, sizeof(ShadowEntry) * kShadowCap);
			gShadowTomb = 0;
		}
		return;
	}
	memcpy(gScratch, gShadow, sizeof(ShadowEntry) * kShadowCap);
	bzero(gShadow, sizeof(ShadowEntry) * kShadowCap);
	gShadowUsed = gShadowTomb = 0;
	for (uint32_t i = 0; i < kShadowCap; i++) {
		const ShadowEntry &o = gScratch[i];
		if (o.state != 1)
			continue;
		if (ShadowEntry *n = shadowLookup(o.route, o.sub, true)) {
			n->val = o.val;
			n->mask = o.mask;
			n->reads = o.reads;
			n->lastReadMs = o.lastReadMs;
		}
	}
}

void shadowClear(bool keepRoot) {
	if (!gShadow || !g.lock)
		return;
	IOSimpleLockLock(g.lock);
	if (!keepRoot) {
		bzero(gShadow, sizeof(ShadowEntry) * kShadowCap);
		gShadowUsed = gShadowTomb = 0;
	} else {
		for (uint32_t i = 0; i < kShadowCap; i++)
			if (gShadow[i].state == 1 && gShadow[i].route != 0)
				shadowRemove(&gShadow[i]);
		shadowMaybeCompact();
	}
	IOSimpleLockUnlock(g.lock);
}

// ---------------------------------------------------------------------------------------------
// Pending (converted) requests
// ---------------------------------------------------------------------------------------------

void pendingClear() {
	if (!g.lock)
		return;
	IOSimpleLockLock(g.lock);
	bzero(g.pending, sizeof(g.pending));
	IOSimpleLockUnlock(g.lock);
}

// caller holds g.lock
static Pending *pendingSlotFor(ConfigCommand *cmd) {
	Pending *freeSlot = nullptr, *oldest = &g.pending[0];
	for (size_t i = 0; i < kMaxPending; i++) {
		Pending *p = &g.pending[i];
		if (p->cmd == cmd)
			return p;              // retry of the same command (timeout -> resubmitCommand)
		if (!p->cmd && !freeSlot)
			freeSlot = p;
		if (p->stamp < oldest->stamp)
			oldest = p;
	}
	return freeSlot ? freeSlot : oldest;
}

static uint64_t pendingMaxAge() {
	static uint64_t age = 0;
	if (!age)
		nanoseconds_to_absolutetime(2000ULL * 1000 * 1000, &age);   // 2 s
	return age;
}

static bool pendingTake(uint64_t route, uint32_t addr, Pending *out) {
	bool hit = false;
	uint64_t now = mach_absolute_time(), maxAge = pendingMaxAge();
	IOSimpleLockLock(g.lock);
	for (size_t i = 0; i < kMaxPending; i++) {
		Pending *p = &g.pending[i];
		if (p->cmd && now - p->stamp > maxAge) {
			// abandoned (Apple gave up on it); never let it swallow a later identical read
			bzero(p, sizeof(*p));
			continue;
		}
		// Only the request that is on the wire can be answered (Apple keeps one outstanding), and
		// the response's port field is the responder's upstream adapter, not ours.
		if (p->cmd && p->cmd == g.inflight && p->route == route && sameRequestAddr(p->sentAddr, addr)) {
			*out = *p;
			bzero(p, sizeof(*p));
			hit = true;
			break;
		}
	}
	IOSimpleLockUnlock(g.lock);
	return hit;
}

static void pendingDropInflight(uint64_t route) {
	IOSimpleLockLock(g.lock);
	for (size_t i = 0; i < kMaxPending; i++)
		if (g.pending[i].cmd && g.pending[i].cmd == g.inflight && g.pending[i].route == route)
			bzero(&g.pending[i], sizeof(g.pending[i]));
	IOSimpleLockUnlock(g.lock);
}

// ---------------------------------------------------------------------------------------------
// EEPROM bit-bang window (IOThunderboltEEPROM::setRouteString / setCapabilityOffset)
// Linux reads device DROMs the same way in ICM mode, so these writes are harmless to ICM.
//
// The capability is VSC 1, "plug events", and holds more than the EEPROM: +1 is the plug-event mask
// that IOThunderboltSwitchType{2,3,4}::enablePlugEvents() writes on every scan and before sleep.
// Up to 0.1.0 the whole range [cap, cap + 8) passed, so that write reached the hardware although
// Linux never touches the register in ICM mode (tb_plug_events_active() returns at once). Apple's
// IOThunderboltEEPROM only ever writes one dword at +4, so exactly that passes now.
// ---------------------------------------------------------------------------------------------

static constexpr uint32_t kEepromCtl = 4;

static inline int windowRank(const EepromWindow &w) { return !w.obj ? 0 : !w.haveCap ? 1 : 2; }

// caller holds g.lock. Own slot, else an empty one, else the oldest disarmed one, else the oldest.
static EepromWindow *eepromSlot(Eeprom *e) {
	EepromWindow *best = &g.eeprom[0];
	for (size_t i = 0; i < kMaxEeprom; i++) {
		EepromWindow *w = &g.eeprom[i];
		if (w->obj == e)
			return w;
		int rw = windowRank(*w), rb = windowRank(*best);
		if (rw < rb || (rw == rb && w->stamp < best->stamp))
			best = w;
	}
	return best;
}

void eepromNoteRoute(Eeprom *e, uint64_t route) {
	if (!g.lock) return;
	IOSimpleLockLock(g.lock);
	EepromWindow *w = eepromSlot(e);
	if (w->obj != e) bzero(w, sizeof(*w));
	w->obj = e;
	w->route = route & kRouteMask;
	w->haveRoute = true;
	w->haveCap = false;            // the old cap belonged to whatever this object read before
	w->stamp = mach_absolute_time();
	IOSimpleLockUnlock(g.lock);
	TBXDBG("eeprom route 0x%llx", route);
}

void eepromNoteCap(Eeprom *e, uint32_t cap) {
	if (!g.lock) return;
	IOSimpleLockLock(g.lock);
	EepromWindow *w = eepromSlot(e);
	if (w->obj != e) bzero(w, sizeof(*w));
	w->obj = e;
	w->cap = cap;
	w->haveCap = true;
	w->stamp = mach_absolute_time();
	IOSimpleLockUnlock(g.lock);
	TBXDBG("eeprom cap 0x%x", cap);
}

static uint32_t routeDepth(uint64_t route) {
	uint32_t d = 0;
	for (; route; route >>= 8)
		d++;
	return d;
}

// A device left (ICM event, called from the RX path so that it is ordered before anything a
// replacement on the same route can do). Host lanes 1/2 are one connector, 3/4 the other, and ICM links
// are numbered like the lanes (Linux phy_port_from_route(); seen here: link 1 depth 1 = route 1).
// Unknown link or depth: every device window goes.
void eepromDisarm(uint32_t link, uint32_t depth) {
	if (!g.lock) return;
	IOSimpleLockLock(g.lock);
	for (size_t i = 0; i < kMaxEeprom; i++) {
		EepromWindow &w = g.eeprom[i];
		if (!w.obj || !w.route)
			continue;
		uint32_t hostPort = w.route & 0x3f;
		if (link && depth && hostPort &&
		    (routeDepth(w.route) < depth || (hostPort - 1) / 2 != (link - 1) / 2))
			continue;
		w.haveCap = false;
	}
	IOSimpleLockUnlock(g.lock);
}

void eepromDisarmAll() {
	if (!g.lock) return;
	IOSimpleLockLock(g.lock);
	for (size_t i = 0; i < kMaxEeprom; i++)
		g.eeprom[i].haveCap = false;
	IOSimpleLockUnlock(g.lock);
}

// The EEPROM control register lives in router (switch) space at the cap IOThunderboltEEPROM was
// given. 0.1.0-pre.4 and earlier did not check the space, so a port-space write at the same offsets
// on that route would have reached the hardware too.
static bool inEepromWindow(uint64_t route, const Addr &a) {
	if (a.space != CFG_SWITCH || a.length != 1)
		return false;
	bool ok = false;
	IOSimpleLockLock(g.lock);
	for (size_t i = 0; i < kMaxEeprom; i++) {
		const EepromWindow &w = g.eeprom[i];
		if (w.obj && w.haveRoute && w.haveCap && w.route == route && a.offset == w.cap + kEepromCtl) {
			ok = true;
			break;
		}
	}
	IOSimpleLockUnlock(g.lock);
	return ok;
}

static bool writeMayPass(uint64_t route, const Addr &a) {
	if (g.writePolicy == WritePassAll)
		return true;
	if (g.writePolicy != WritePassEeprom)
		return false;
	return inEepromWindow(route, a);
}

static const char *spaceName(uint32_t sp) {
	static const char *n[4] = {"hops", "port", "switch", "counters"};
	return n[sp & 3];
}

// ---------------------------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------------------------

uint8_t *packetBytes(IOMemoryDescriptor *md) {
	auto bmd = OSDynamicCast(IOBufferMemoryDescriptor, md);
	if (!bmd || bmd->getCapacity() < kMaxPacket)
		return nullptr;
	return static_cast<uint8_t *>(bmd->getBytesNoCopy());
}

void traceAdd(uint8_t flags, uint8_t pdf, uint64_t route, uint32_t addr, uint32_t len) {
	if (!g.diag && !g.verbose)
		return;              // 0.1.0-pre.9: the packet trace is a diagnostic (-tbxdiag); counters stay on
	uint32_t i = __atomic_fetch_add(&g.traceNext, 1, __ATOMIC_RELAXED) % kTraceSize;
	TraceEntry &t = g.trace[i];
	t.time = mach_absolute_time();
	t.route = route;
	t.addr = addr;
	t.length = (uint16_t)len;
	t.pdf = pdf;
	t.flags = flags;
	__atomic_fetch_add(&g.gen, 1, __ATOMIC_RELAXED);
	if (g.verbose) {
		// per-packet lines go to IOLog only; the trace ring already holds them for ioreg
		Addr a = Addr::decode(addr);
		SYSLOG(TBX_MODULE, "%s pdf %2u route 0x%llx sp %u port %2u off 0x%04x len %2u seq %u bytes %u%s%s%s%s%s",
		       (flags & TrTx) ? "TX" : "RX", pdf, route, a.space, a.port, a.offset, a.length, a.seq, len,
		       (flags & TrShadowed) ? " [shadowed]" : "", (flags & TrSwallowed) ? " [swallowed]" : "",
		       (flags & TrOverlay) ? " [overlay]" : "", (flags & TrIcm) ? " [icm]" : "",
		       (flags & TrConsumed) ? " [consumed]" : "");
	}
}

void sealPacket(uint8_t *buf, uint32_t bodyBytes) {
	wrBE(buf + bodyBytes, g.fn.crc32(buf, bodyBytes));
}

static void turnIntoRead(TxCommand *tx, uint8_t *buf, uint32_t addr) {
	wrBE(buf + 8, addr);
	sealPacket(buf, kHdrBytes);
	g.fn.txSetLength(tx, kHdrBytes + 4);
	g.fn.txSetEOF(tx, PDF_READ);
	g.fn.txSetSOF(tx, PDF_READ);
}

// ---------------------------------------------------------------------------------------------
// TX
// ---------------------------------------------------------------------------------------------

static void txIcm(TxCommand *tx, uint8_t *buf) {
	uint32_t n = g.icmReqLen;                       // multiple of 4, <= 252
	for (uint32_t i = 0; i < n; i += 4)
		wrBE(buf + i, rdRaw(g.icmReq + i));         // host-order struct dword -> big endian
	sealPacket(buf, n);
	g.fn.txSetLength(tx, n + 4);
	g.fn.txSetEOF(tx, PDF_ICM_CMD);
	g.fn.txSetSOF(tx, PDF_ICM_CMD);
	g.carrierInFlight = true;
	traceAdd(TrTx | TrIcm, PDF_ICM_CMD, 0, rdRaw(g.icmReq), n + 4);
}

// The carrier's own frame is a one-dword read of the host router: keep its route and sequence number.
static void txConfig(TxCommand *tx, uint8_t *buf) {
	static constexpr uint32_t kSeq = 3U << 27;
	g.carrierAddr = (g.carrierAddr & ~kSeq) | (rdBE(buf + 8) & kSeq);
	wrBE(buf + 8, g.carrierAddr);
	uint32_t body = kHdrBytes;
	if (g.carrierPdf == PDF_WRITE) {
		wrBE(buf + body, g.carrierValue);
		body += 4;
	}
	sealPacket(buf, body);
	g.fn.txSetLength(tx, body + 4);
	g.fn.txSetEOF(tx, g.carrierPdf);
	g.fn.txSetSOF(tx, g.carrierPdf);
	g.carrierInFlight = true;
	traceAdd(TrTx, g.carrierPdf, 0, g.carrierAddr, body + 4);
}

static void txWrite(ConfigCommand *cmd, TxCommand *tx, uint8_t *buf, uint32_t len, uint64_t route, uint32_t addr) {
	Addr a = Addr::decode(addr);
	if (a.length == 0 || len < kHdrBytes + 4 * a.length + 4) {
		// Unknown layout: never let it reach the hardware, complete it as a 1-dword read-back.
		a.length = 0;
	}

	if (a.length && writeMayPass(route, a)) {
		g.stats.writesPassed++;
		if (g.writePolicy == WritePassEeprom)
			g.stats.eepromOps++;                  // DROM bit-bang: thousands of frames, not traced
		else
			traceAdd(TrTx, PDF_WRITE, route, addr, len);
		return;
	}

	Addr r = a;
	r.length = a.length ? (a.length < kMaxReadDwords ? a.length : kMaxReadDwords) : 1;
	uint32_t sent = r.encode();

	IOSimpleLockLock(g.lock);
	Pending *p = pendingSlotFor(cmd);
	bzero(p, sizeof(*p));
	p->cmd = cmd;
	p->route = route;
	p->sentAddr = sent;
	p->space = a.space;
	p->port = a.port;
	p->offset = a.offset;
	p->length = a.length;
	p->kind = PkWrite;
	p->stamp = mach_absolute_time();
	for (uint32_t i = 0; i < a.length && i < 64; i++)
		p->data[i] = rdRaw(buf + kHdrBytes + 4 * i);
	IOSimpleLockUnlock(g.lock);

	turnIntoRead(tx, buf, sent);
	g.stats.writesShadowed++;
	traceAdd(TrTx | TrShadowed, PDF_WRITE, route, addr, len);
}

void swallowRequest(ConfigCommand *cmd, TxCommand *tx, uint8_t *buf, uint32_t len, uint64_t route, uint8_t pdf, PendingKind kind) {
	// Round-trip through the host router (route 0 always answers) so Apple's timers and
	// queueing behave normally; the command is finished according to `kind` when the read returns.
	Addr r {0, 1, 0, CFG_SWITCH, 0};
	uint32_t sent = r.encode();

	IOSimpleLockLock(g.lock);
	Pending *p = pendingSlotFor(cmd);
	bzero(p, sizeof(*p));
	p->cmd = cmd;
	p->route = 0;
	p->sentAddr = sent;
	p->kind = kind;
	p->stamp = mach_absolute_time();
	for (uint32_t i = 0; i < 3; i++)          // Apple's own header, for an answer built from it
		p->data[i] = rdRaw(buf + 4 * i);
	IOSimpleLockUnlock(g.lock);
	g.inflight = cmd;                         // PDF 6 requests are not tracked by onTransmit()
	g.inflightIsRead = false;

	wrBE(buf, 0);
	wrBE(buf + 4, 0);
	turnIntoRead(tx, buf, sent);
	g.stats.requestsSwallowed++;
	if (kind != PkLoop)                       // Apple reads a peer's router several times per scan
		logLine("swallowed pdf %u for route 0x%llx", pdf, (unsigned long long)route);
	traceAdd(TrTx | TrSwallowed, pdf, route, 0, len);
}

bool onTransmit(ControlPath *cp, ConfigCommand *cmd, TxCommand *tx) {
	if (!g.cp)
		g.cp = cp;

	uint8_t pdf = g.fn.txGetEOF(tx);
	uint8_t *buf = packetBytes(g.fn.txGetMD(tx));
	uint32_t len = (uint32_t)g.fn.txGetLength(tx);
	g.stats.tx[pdf & 15]++;

	if (!buf || len > kMaxPacket) {
		// Apple allocates every control frame with IOBufferMemoryDescriptor::withCapacity(0x100)
		// (newTransmitCommand / newReceiveCommand), so this should never happen. If it does, the
		// frame leaves unmodified: make that loud instead of silent.
		if (g.translate && pdf == PDF_WRITE) {
			if (g.stats.txUnmapped++ == 0)
				TBXLOG("cannot access a TX write frame (len %u): it reaches the hardware unshadowed", len);
		}
		traceAdd(TrTx, pdf, 0, 0, len);
		return true;
	}

	if (cmd == g.carrier && g.carrierArmed) {
		g.inflight = cmd;
		g.inflightIsRead = false;
		if (g.carrierPdf == PDF_ICM_CMD)
			txIcm(tx, buf);
		else
			txConfig(tx, buf);
		return true;
	}

	uint64_t route = len >= 8 ? pktRoute(buf) : 0;
	uint32_t addr = len >= 16 ? rdBE(buf + 8) : 0;
	bool wasPort0 = false;

	if (g.bridge && g.translate && g.mode && route == 0 && (pdf == PDF_READ || pdf == PDF_WRITE)) {
		const uint32_t fixed = bridgeNhiAddress(buf, len, addr);
		wasPort0 = fixed != addr;
		addr = fixed;
	}

	if (pdf == PDF_READ || pdf == PDF_WRITE || pdf == PDF_RESET || pdf == PDF_OVERRIDE ||
	    pdf == PDF_PREPARE_TO_SLEEP) {
		// requests only: response-queue traffic (NotifyAck, XDomain responses) expects no answer
		g.inflight = cmd;
		g.inflightRoute = route;
		g.inflightAddr = addr;
		g.inflightIsRead = pdf == PDF_READ;
		g.inflightWasPort0 = wasPort0;
	}

	if (!g.translate || g.mode == 0) {
		traceAdd(TrTx, pdf, route, addr, len);
		return true;
	}

	if (g.bridge && bridgeTransmit(cmd, tx, buf, len, pdf, route))
		return true;                          // replaced by a round-trip to the host router

	switch (pdf) {
		case PDF_WRITE:
			txWrite(cmd, tx, buf, len, route, addr);
			break;
		case PDF_RESET:
		case PDF_OVERRIDE:
		case PDF_PREPARE_TO_SLEEP:
			swallowRequest(cmd, tx, buf, len, route, pdf, PkSwallow);
			break;
		default:
			// READ, NOTIFY_ACK, XDOMAIN_REQ/RESP, ERROR: unchanged
			if (pdf == PDF_READ && inEepromWindow(route, Addr::decode(addr)))
				g.stats.eepromOps++;
			else
				traceAdd(TrTx, pdf, route, addr, len);
			break;
	}
	return true;
}

// ---------------------------------------------------------------------------------------------
// RX
// ---------------------------------------------------------------------------------------------

static void recordShadow(const Pending &p, const uint8_t *hw, uint32_t hwDwords) {
	IOSimpleLockLock(g.lock);
	for (uint32_t i = 0; i < p.length && i < 64; i++) {
		uint32_t apple = p.data[i];
		bool haveHw = i < hwDwords;
		uint32_t cur = haveHw ? rdRaw(hw + 4 * i) : apple;
		uint32_t mask = (g.shadowMode == ShadowPure || !haveHw) ? 0xffffffffU : (cur ^ apple);
		uint32_t sub = subKey(p.space, p.port, p.offset + i);
		if (g.diag)          // one line per dword: hundreds per hot-plug, would flush the 256-line ring
			logLine("write r%llx %s p%u +0x%x: hw %08x apple %08x mask %08x", (unsigned long long)p.route,
			        spaceName(p.space), p.space == CFG_SWITCH ? 0 : p.port, p.offset + i, bswap32(cur),
			        bswap32(apple), bswap32(mask));
		if (mask == 0) {
			if (ShadowEntry *e = shadowLookup(p.route, sub, false))
				shadowRemove(e);
			continue;
		}
		ShadowEntry *e = shadowLookup(p.route, sub, true);
		if (!e) {
			g.stats.shadowFull++;
			continue;
		}
		e->val = apple;
		e->mask = mask;
		e->reads = 0;
		e->lastReadMs = 0;
	}
	shadowMaybeCompact();
	IOSimpleLockUnlock(g.lock);
}

static bool overlayRead(uint64_t route, uint32_t addr, uint8_t *buf, uint32_t len) {
	Addr a = Addr::decode(addr);
	uint32_t body = kHdrBytes + 4 * a.length;
	if (a.length == 0 || len < body + 4)
		return false;

	bool changed = false;
	uint32_t now = nowMs();
	IOSimpleLockLock(g.lock);
	if (gShadowUsed) {
		for (uint32_t i = 0; i < a.length; i++) {
			ShadowEntry *e = shadowLookup(route, subKey(a.space, a.port, a.offset + i), false);
			if (!e)
				continue;
			uint8_t *d = buf + kHdrBytes + 4 * i;
			uint32_t hw = rdRaw(d);
			uint32_t v = (hw & ~e->mask) | (e->val & e->mask);
			if (v != hw) {
				wrRaw(d, v);
				changed = true;
				if (now - e->lastReadMs > kUnpinBurstMs)
					e->reads = 0;
				e->lastReadMs = now;
				if (g.unpinReads && ++e->reads >= g.unpinReads) {
					// Apple keeps polling a value it wrote: almost certainly a self-clearing or
					// status bit the hardware (ICM) owns. Hand it back to the hardware.
					logLine("unpin r%llx %s p%u +0x%x after %u reads (apple %08x mask %08x hw %08x)",
					        (unsigned long long)route, spaceName(a.space), a.space == CFG_SWITCH ? 0 : a.port,
					        a.offset + i, e->reads, bswap32(e->val), bswap32(e->mask), bswap32(hw));
					shadowRemove(e);
					g.stats.shadowAutoUnpinned++;
				}
			} else {
				e->reads = 0;
			}
		}
		shadowMaybeCompact();
	}
	IOSimpleLockUnlock(g.lock);

	if (changed) {
		sealPacket(buf, body);
		g.stats.readsOverlaid++;
	}
	return changed;
}

// Route-0 PCIe down adapters with no PCI bridge behind them. Apple attaches an
// AppleThunderboltPCIDownAdapter to every PCIe-down adapter; that driver only becomes "activated"
// once finishPCICorrelation() finds its downstream bridge. AppleThunderboltPCIUpAdapter::
// beginPathRouting() collects every PCIe-down adapter upstream of a device as a candidate
// (findCandidatePaths: adapter type 0x100101) and waitForDownAdapters() waits until each one is
// activated. On the single-port JHL6340, adapter 7 belongs to downstream bridge 4, which does not
// exist: the device's up adapter waits forever, keeps client scan count 2 (setPCIAdapterBusyState)
// and Apple's Generation stays -1. Report such adapters as inactive (type 0) so Apple neither
// attaches a driver nor counts them as candidates. Only the type field changes.
static constexpr uint32_t kTypePcieDown = 0x100101;

static bool hideAdapter(uint64_t route, uint32_t addr, uint8_t *buf, uint32_t len) {
	if (route != 0 || !g.hidePortMask)
		return false;
	Addr a = Addr::decode(addr);
	if (a.space != CFG_PORT || !(g.hidePortMask & (1ULL << a.port)))
		return false;
	if (a.length == 0 || a.offset > 2 || a.offset + a.length <= 2)
		return false;
	uint32_t body = kHdrBytes + 4 * a.length;
	if (len < body + 4)
		return false;
	uint8_t *d = buf + kHdrBytes + 4 * (2 - a.offset);
	uint32_t v = rdBE(d);
	if ((v & 0xffffffU) != kTypePcieDown)
		return false;
	wrBE(d, v & 0xff000000U);
	sealPacket(buf, body);
	static uint64_t logged = 0;
	if (!(logged & (1ULL << a.port))) {
		logged |= 1ULL << a.port;
		logLine("hide r0 port %u: PCIe down adapter without a PCI bridge, type %06x reported as 0",
		        a.port, v & 0xffffffU);
	}
	g.stats.adaptersHidden++;
	return true;
}

// Same check as IOThunderboltConfigCommand::processResponse(): last dword against the rest.
bool rxCrcOk(const uint8_t *buf, uint32_t len) {
	uint32_t body = (len & ~3U) - 4;
	return rdBE(buf + body) == g.fn.crc32(buf, body);
}

bool onReceive(ControlPath *cp, RxCommand *rx) {
	if (!g.cp)
		g.cp = cp;

	uint8_t pdf = g.fn.rxGetEOF(rx);
	g.stats.rx[pdf & 15]++;
	uint8_t *buf = packetBytes(g.fn.rxGetMD(rx));
	uint32_t len = (uint32_t)g.fn.rxGetRecvLength(rx);
	if (!buf || len < 4 || len > kMaxPacket) {
		traceAdd(TrRx, pdf, 0, 0, len);
		return false;
	}

	if (pdf == PDF_ICM_RESP) {
		traceAdd(TrRx | TrIcm | TrConsumed, pdf, 0, rdBE(buf), len);
		// Exactly one side may finish the carrier: this response, or icmRequest() after Apple's
		// submitSynchronous() gave up. Claim it atomically, and only while it is the frame on the wire.
		// The command code is compared first (Linux icm_match() does the same): a late answer to an
		// earlier command must not use up the carrier of the current one.
		uint8_t code = (uint8_t)rdBE(buf);
		if (len >= sizeof(IcmHdr) + 4 && g.carrierPdf == PDF_ICM_CMD && code == g.icmReq[0] && g.carrier && g.inflight == g.carrier &&
		    __atomic_exchange_n(&g.carrierInFlight, false, __ATOMIC_ACQ_REL)) {
			uint32_t n = (len - 4) & ~3U;           // strip CRC
			for (uint32_t i = 0; i < n; i += 4)
				wrRaw(g.icmResp + i, rdBE(buf + i));
			g.icmRespLen = n;
			__atomic_store_n(&g.icmRespReady, true, __ATOMIC_RELEASE);
			g.fn.cpCompleteCommand(cp, g.carrier, kIOReturnSuccess);
		} else {
			// With a computer attached the firmware sends 0x08 for every XDomain frame of ours. Once is
			// enough: dozens per login would push everything else out of the log.
			static bool sentSeen = false;
			g.stats.icmStrayResponses++;
			if (code != ICM_XDOMAIN_PACKET_SENT || !sentSeen)
				logLine("stray ICM response 0x%02x (%u bytes)", code, len);
			else
				__atomic_fetch_add(&g.gen, 1, __ATOMIC_RELAXED);   // the counters still have to be published
			sentSeen |= code == ICM_XDOMAIN_PACKET_SENT;
		}
		return true;
	}

	if (pdf == PDF_ICM_EVENT) {
		traceAdd(TrRx | TrIcm | TrConsumed, pdf, 0, rdBE(buf), len);
		queueIcmEvent(buf, len);
		return true;
	}

	if (len < kHdrBytes + 4) {
		traceAdd(TrRx, pdf, 0, 0, len);
		return false;
	}

	uint64_t route = pktRoute(buf);
	uint32_t addr = rdBE(buf + 8);

	// A damaged response must neither complete a converted write nor be re-sealed with a good CRC by
	// the overlay. Leave it to Apple: its own check rejects it and the request times out and is retried.
	// ICM frames are not checked, as in Linux (tb_ctl_rx_callback).
	if ((pdf == PDF_READ || pdf == PDF_ERROR) && !rxCrcOk(buf, len)) {
		if (g.stats.rxCrcErrors++ < 16)
			logLine("bad CRC on pdf %u route 0x%llx addr %08x (%u bytes), left to Apple", pdf,
			        (unsigned long long)route, addr, len);
		traceAdd(TrRx, pdf, route, addr, len);
		return false;
	}

	// In answers about the router itself the port is the adapter they came from: on route 0 that is the NHI.
	if (pdf == PDF_READ && route == 0) {
		const Addr a = Addr::decode(addr);
		if (a.space == CFG_SWITCH && a.port)
			g.hostAdapter = a.port;
	}

	if (g.carrierPdf != PDF_ICM_CMD && g.carrier && g.inflight == g.carrier && route == 0 &&
	    (pdf == g.carrierPdf || pdf == PDF_ERROR)) {
		const uint32_t code = addr & 0xff;
		const bool answer = pdf == g.carrierPdf && sameRequestAddr(addr, g.carrierAddr) && rxCrcOk(buf, len) &&
		                    (pdf != PDF_READ || len >= kHdrBytes + 8);
		const bool refused = pdf == PDF_ERROR && code < 0x20 && code != 0x0c && code != 0x0d && code != 0x0e;
		if ((answer || refused) && __atomic_exchange_n(&g.carrierInFlight, false, __ATOMIC_ACQ_REL)) {
			if (answer && pdf == PDF_READ)
				g.carrierValue = rdBE(buf + kHdrBytes);
			__atomic_store_n(&g.icmRespReady, answer, __ATOMIC_RELEASE);
			traceAdd(TrRx | TrConsumed, pdf, route, addr, len);
			g.fn.cpCompleteCommand(cp, g.carrier, answer ? kIOReturnSuccess : kIOReturnIOError);
			return true;
		}
	}

	if (pdf == PDF_READ) {
		Pending p;
		if (pendingTake(route, addr, &p)) {
			if (p.kind == PkUuid || p.kind == PkRefuse) {
				// The frame now is the peer's answer; Apple's own processResponse() takes it from here.
				if (bridgeAnswer(rx, buf, p)) {
					traceAdd(TrRx | TrSwallowed, PDF_XDOMAIN_RESP, pktRoute(buf), rdBE(buf + 8), (uint32_t)g.fn.rxGetRecvLength(rx));
					return false;
				}
				g.fn.cpCompleteCommand(cp, p.cmd, kIOReturnNotResponding);   // the peer left meanwhile
				return true;
			}
			if (p.kind == PkWrite) {
				Addr a = Addr::decode(addr);
				uint32_t have = (len - kHdrBytes - 4) / 4;
				recordShadow(p, buf + kHdrBytes, have < a.length ? have : a.length);
			}
			g.fn.cpCompleteCommand(cp, p.cmd, p.kind == PkLoop ? kStatusLoop : kIOReturnSuccess);
			traceAdd(TrRx | TrConsumed | (p.kind == PkWrite ? TrShadowed : TrSwallowed), pdf, route, addr, len);
			return true;
		}
		bool patched = false;
		if (g.translate && g.mode) {
			// Shadow entries are keyed by the adapter Apple addressed; the response only names the
			// responder's upstream adapter, so take the port from the in-flight read.
			uint32_t reqAddr = addr;
			bool attributed = g.inflightIsRead && route == g.inflightRoute && sameRequestAddr(addr, g.inflightAddr);
			if (attributed)
				reqAddr = g.inflightAddr;
			if (attributed || Addr::decode(addr).space == CFG_SWITCH)
				patched = overlayRead(route, reqAddr, buf, len);
			else
				g.stats.readsUnattributed++;
			if (attributed && hideAdapter(route, reqAddr, buf, len))
				patched = true;
			if (attributed && g.inflightWasPort0) {
				// Outside the switch space IOThunderboltConfigReadCommand::processResponse() compares the port
				// as well, drops what does not match and waits for a timeout.
				wrBE(buf + 8, addr & ~kAddrPortMask);
				sealPacket(buf, (len - 4) & ~3U);
				patched = true;
			}
		}
		if (patched || !inEepromWindow(route, Addr::decode(addr)))
			traceAdd(TrRx | (patched ? TrOverlay : 0), pdf, route, addr, len);
		return false;
	}

	if (pdf == PDF_ERROR) {
		// Error code is the low byte of the address dword (Apple: byte 3 on the wire), port the
		// next 6 bits. 0x0c/0x0d/0x0e and >= 0x20 are unsolicited notifications (HEC, flow control,
		// DP/PCIe/link events: see IOThunderboltSwitch::listenerCallback) and must not cancel an
		// in-flight conversion. Anything else answers the outstanding request: let Apple's own
		// processResponse() turn it into the write's error completion.
		uint32_t code = addr & 0xff;
		if (code < 0x20 && code != 0x0c && code != 0x0d && code != 0x0e) {
			if (g.bridge && g.errorsToLog) {
				const Addr a = Addr::decode(g.inflightAddr);
				g.errorsToLog--;
				logLine("error %u for r%llx %s p%u +0x%x (%u)", code, (unsigned long long)g.inflightRoute,
				        spaceName(a.space), a.port, a.offset, a.length);
			}
			pendingDropInflight(route);
		}
	}

	if (g.bridge && g.translate && g.mode && (pdf == PDF_XDOMAIN_REQ || pdf == PDF_XDOMAIN_RESP))
		bridgeReceive(buf, len, pdf, route);

	if (pdf != PDF_WRITE || !inEepromWindow(route, Addr::decode(addr)))
		traceAdd(TrRx, pdf, route, addr, len);
	return false;
}

bool initTranslation() {
	if (!g.lock)
		g.lock = IOSimpleLockAlloc();
	if (!gShadow) {
		gShadow = static_cast<ShadowEntry *>(IOMallocZero(sizeof(ShadowEntry) * kShadowCap));
		gShadowUsed = gShadowTomb = 0;
	}
	if (!gScratch)
		gScratch = static_cast<ShadowEntry *>(IOMallocZero(sizeof(ShadowEntry) * kShadowCap));
	return g.lock && gShadow && gScratch;
}

} // namespace tbx
