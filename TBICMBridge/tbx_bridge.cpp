//
//  tbx_bridge.cpp
//  TBICMBridge
//
//  Thunderbolt networking ("Thunderbolt Bridge") between this computer and another host, with the ICM in
//  charge. Off unless -tbxbridge is given; everything here is reached through `if (g.bridge)`.
//
//  Apple's own stack does the networking: IOThunderboltLocalNode answers the peer, IOThunderboltXDomainLink
//  reads its properties, AppleThunderboltIP logs in and moves the packets, and its port is already a member
//  of bridge0. What does not work under the ICM, and what is done about it:
//
//   1. Finding the peer. Apple reads the router at the other end and wants error code 8 ("loop") before it
//      looks for another host. Whether the ICM passes such a read on is unknown, so it is answered here, for
//      exactly the route that the ICM reported.
//   2. The peer's UUID. Same uncertainty for the UUID request that follows. The ICM event already has the
//      UUID (Linux skips the request for that reason), so Apple gets its answer from there.
//   3. Our UUID. The peer may know us by the UUID of the ICM instead of Apple's Domain UUID, depending on who
//      answered it, and drops logins from strangers. Outgoing frames therefore carry the ICM's UUID, and
//      incoming ones are translated back. If the peer asked before the ICM reported it, Apple has already
//      given it the Domain UUID: so as soon as the peer addresses us by one of the two, that one is used.
//   4. Lane bonding. The firmware does it. Apple's writes would only change the shadow while the peer changed
//      the real link, so neither side's request gets through.
//   5. The data path. Apple writes hop entries, which stay in the shadow. ICM_APPROVE_XDOMAIN has to be sent
//      instead, with the numbers from Apple's two IOThunderboltPath objects.
//   6. A cable that was there before us, at boot or through a sleep. The firmware has made its own connection
//      by then, and according to OpenUSB4 (same NUC) no login gets through it; there the reset after a wake had
//      to be put back (commit fa1f0ae). Linux switches the lanes of such a connector off and on before it
//      starts. We do that once per boot and per wake, and only when the ICM reports another computer directly
//      at the connector: anything else that was attached, a disk for example, is left alone. A restart needs it
//      as well, although the firmware does not mark the connection then: see fromBeforeUs().
//
//   7. The rings. Apple lets a receive path end at a ring only up to the highest HopID of the NHI port, which it
//      learns when it scans the host router's adapters. The DROM of the NUC8 marks adapter 5, the NHI itself, as
//      disabled, so it is skipped, the limit stays 0 and every login of the peer fails with 0xe00002bc (seen on
//      2026-12-28). The number of rings is in the NHI's own registers; Apple's port object gets it from there.
//      For the same reason that object has no adapter number: Apple sends the hop entry of a transmit path to
//      port 0 of the host router. Nothing is there, so the router refuses it and our login never completes, although
//      the peer accepted it. Such requests get the number that the router itself uses for the NHI in its answers,
//      and the answers get port 0 back, because Apple compares it.
//
//   8. Speed. With end-to-end flow control on the transmit ring the NHI sends only what the peer has given it
//      credits for. Measured against a Windows PC on 2026-12-28: about 20000 frames/s whatever their size, 75 MB/s;
//      without it 1320 MB/s. Linux took it off its transmit ring in July 2026 because some controllers never get a
//      credit. The receive ring keeps it: that is what stops the peer from sending more than we have buffers for.
//
//   9. Speed again: one thread of Apple's sends everything, frame by frame, and is busy all the time (samples of
//      2026-12-28, Windows peer: 2.5 us per frame, a quarter of that for copying the data). Another one receives, busy
//      85 % of the time at 12.3 Gb/s (2026-12-29, Linux peer). Some of what they do for every frame leads to nothing
//      here and is left out while a path is up; each has its bit in boot-arg tbxfast. Measured with a Linux peer by
//      switching them while data was flowing (2026-12-29): sending 10.9 Gb/s without, 14.7 with all three that
//      concern it, 13.3 to 13.6 with any one missing; receiving stays at 12 Gb/s, with 99 % of a core in the kernel
//      instead of 141 %.
//      FastBind: a command is bound to the IOMMU mapper once, but "not bound yet" and "no mapper" look the same to
//      Apple, so without an IOMMU each frame gets a new IODMACommand. The one it has is as good: it is made nowhere
//      else, and with an IOMMU, as in every Mac, it is kept as well.
//      FastQueues: a transmit queue consists of 16 queues by priority, each looked at under its own lock, all of
//      them twice per frame. An empty one is now seen without the lock.
//      FastRxBind: the same as FastBind for the buffers that are given back to the receive ring, 22 % of the
//      receiving thread's work.
//      FastMapper: before binding, the queue asks for the mapper, a search through the registry (16 % of the work
//      when receiving, 12 % when sending). If there is none, that is remembered until a path comes or goes. An
//      earlier try hooked IOThunderboltController::copyMapper(), which nobody calls for this: no gain, no wonder.
//      Tried and dropped, no gain: writing the producer index without the register read that Apple adds to every
//      register write.
//
//  Layouts and order follow Linux icm.c / xdomain.c / net/thunderbolt; OpenUSB4 (github.com/yuanshuai2017)
//  reports the same sequence working on this controller. No code was taken from either.
//
//  Threads. AppleThunderboltIP runs under the controller's command gate, also while it activates a path. An
//  ICM command needs that gate to finish and is serialised by a lock that another thread may hold while it
//  waits for the gate, so sending one from there could deadlock. bridgePathActivated() only takes notes and
//  bridgeThread() sends the command shortly after. That is also the order Linux uses: rings first, path last.
//  Taking a path down needs only the mailbox and is done on the spot, before Apple polls the hop entry.
//  When the peer logs out, Apple stops its receive ring first and only then deactivates the path, the other way
//  round than Linux and OpenUSB4. Should the firmware fail to take the path down because of that, it is asked
//  again, and nothing new is approved before that is settled.
//

#include "tbx.hpp"
#include <kern/clock.h>

namespace tbx {

static constexpr uint32_t kConnectors = 2;         // host lanes 1/2 and 3/4, ICM links numbered alike
static constexpr uint32_t kApproveDelayMs = 50;    // lets Apple start its ring after activateSynchronous()
static constexpr uint32_t kApproveRetryMs = 500;
static constexpr uint8_t  kApproveTries = 3;
static constexpr uint32_t kDropRetryMs = 500;
static constexpr uint32_t kLateDropMs       = 5000;   // trial: how long Apple may keep its paths after a pull
static constexpr uint32_t kCleanWaitMs      = 3500;   // trial: wait for Apple to stop TX/RX rings before cleaning regs
static constexpr uint8_t  kDropTries = 3;          // Linux does not even look at the result: give up quietly
static constexpr uint64_t kReportWindowNs = 10000000000ULL; // peers from before us are reported at once (disks: 0.8 s)
static constexpr uint32_t kReportAgainMs = 5000;            // no news after the lanes came back: ask

struct Lane {                                      // one direction, as Apple set it up
	Path    *path;                                 // identity only, never dereferenced
	uint16_t srcHop, dstHop;
};

struct Peer {
	bool     up;                                   // reported by the ICM and not gone since
	uint64_t route;
	uint16_t linkInfo;
	uint32_t remote[4], icm[4], apple[4];          // UUIDs as they are on the wire
	bool     swap;                                 // apple[] known and different from icm[]
	bool     byApple;                              // the peer addresses us by apple[], so that stays as it is
	Lane     tx, rx;
	uint32_t gen;                                  // moves whenever a path or the peer changes
	bool     busy;                                 // a run of bridgeThread() waits for the firmware: the others keep off
	bool     approved;
	bool     drop;                                 // the firmware may still have a path nobody wants
	uint8_t  dropTries;                            // failed attempts to take it down
	uint64_t dropAt;                               // ns; TrialLateDrop: Apple is given until then to let go of a path
	bool     sweep;                                // taken down: look whether the way in is really gone
	bool     clean;                                // TrialClean: restore host-router regs once Apple lets go of paths
	uint64_t cleanAt;                              // ns; fallback deadline if Apple keeps a path
	uint16_t wayPort, wayHop, wayRing;             // of the last approved path: ingress port/HopID and NHI TX ring
	uint8_t  tries;
	enum : uint8_t { NotNeeded, Wanted, Done } retrain;     // once per boot and per wake
	bool     held;                                 // reported, but not used before the lanes were off and on
	uint64_t askAt;                                // ns; the peer should be reported again until then
};

static Peer gPeer[kConnectors];                    // under g.lock
static thread_call_t gBridgeCall = nullptr;
static thread_call_t gBridgeTimer = nullptr;       // same work, for askAt: must not push gBridgeCall back

// Item 9: connectors whose path is up. Written under g.lock, read without it for every frame.
static volatile uint32_t gPathsUp = 0;

// Item 9: the queue that was told last that there is no mapper, [1] for receiving. Forgotten with every change of
// a path, so a new queue at the same address asks again.
static const void *volatile gNoMapper[2];

static bool fast(uint32_t bit) { return (g.bridgeFast & bit) && gPathsUp; }

// Caller holds g.lock.
static void setApproved(Peer &p, bool yes) {
	const uint32_t bit = 1U << (&p - gPeer);
	p.approved = yes;
	gNoMapper[0] = gNoMapper[1] = nullptr;
	gPathsUp = yes ? gPathsUp | bit : gPathsUp & ~bit;
}

static uint64_t nowNs() {
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns;
}

static int connectorOf(uint32_t hostPort) {
	return hostPort >= 1 && hostPort <= 2 * kConnectors ? (int)((hostPort - 1) / 2) : -1;
}

static void arm(uint32_t delayMs, thread_call_t call) {
	if (!call)
		return;
	uint64_t deadline;
	clock_interval_to_deadline(delayMs, kMillisecondScale, &deadline);
	thread_call_enter_delayed(call, deadline);
}
static void arm(uint32_t delayMs) { arm(delayMs, gBridgeCall); }

// ---------------------------------------------------------------------------------------------
// Who is at the other end
// ---------------------------------------------------------------------------------------------

// Caller holds g.lock. Path entries stay: Apple may keep its paths across a short disconnect.
static bool peerLeaves(Peer &p) {
	bool hot = p.approved;
	p.up = p.held = false;
	p.drop |= hot;
	p.dropAt = hot && (g.trial & TrialLateDrop) ? nowNs() + kLateDropMs * 1000000ULL : 0;
	setApproved(p, false);
	if (p.retrain == Peer::Wanted)                 // meant for this connection, not for what is plugged in next
		p.retrain = Peer::NotNeeded;
	p.tries = 0;
	p.gen++;
	return hot;
}

// The firmware was asked to take a path down. True: it did not, try again in a while. Caller holds g.lock.
static bool dropFailed(Peer &p, IOReturn r) {
	const bool again = r != kIOReturnSuccess && r != kIOReturnNotReady && ++p.dropTries < kDropTries;
	if (again)
		p.drop = true;
	else
		p.dropTries = 0;                           // done, unloaded, or no use
	return again;
}

static bool appleDomainUuid(uint32_t out[4]) {
	void *node = g.ctrl ? g.fn.ctrlGetLocalNode(g.ctrl) : nullptr;
	if (!node)
		return false;
	uint8_t u[16] {};
	g.fn.nodeGetDomainUUID(node, u);
	uint32_t any = 0;
	for (int i = 0; i < 4; i++) {
		out[i] = bswap32(rdRaw(u + 4 * i));
		any |= out[i];
	}
	return any != 0;
}

// Item 7. On Apple's control-path work loop, like Apple's own call of setMaxInHopID() after a port scan.
static void nhiPortLimit() {
	Port *nhi = g.ctrl ? g.fn.ctrlGetNHIPort(g.ctrl) : nullptr;
	if (!nhi || g.fn.portGetMaxInHop(nhi))
		return;                                    // Apple knows it
	const uint32_t caps = nhiCaps(), rings = caps & REG_CAPS_RINGS_MASK;
	if (caps == 0xffffffffU || rings < 2) {        // ring 0 is the control channel
		logLine("bridge: NHI port without a HopID limit, and no use in REG_CAPS 0x%08x", caps);
		return;
	}
	g.fn.portSetMaxInHop(nhi, (uint16_t)(rings - 1));
	logLine("bridge: NHI port had no HopID limit, set to %u, now %u", rings - 1, g.fn.portGetMaxInHop(nhi));
}

// Item 7 again. Hop entries only. Apple also reads and writes the credits of "port 0" (port space, dword 4): the
// router answers that with 0, Apple is content, and the write is shadowed anyway, so it stays as it is.
uint32_t bridgeNhiAddress(uint8_t *buf, uint32_t len, uint32_t addr) {
	const Addr a = Addr::decode(addr);
	if (a.port || (a.space != CFG_HOPS && a.space != CFG_COUNTERS) || !g.hostAdapter || len < kHdrBytes + 4)
		return addr;
	addr |= g.hostAdapter << 19;
	wrBE(buf + 8, addr);
	sealPacket(buf, (len - 4) & ~3U);
	if (__atomic_fetch_add(&g.stats.xdPortFixes, 1, __ATOMIC_RELAXED) == 0)
		logLine("bridge: Apple's hop entries for port 0 go to adapter %u, the NHI", g.hostAdapter);
	return addr;
}

static uint32_t depthOf(uint64_t route) {
	uint32_t d = 0;
	for (; route; route >>= 8)
		d++;
	return d;
}

// Was this connection there before us? Then it is reported right after the DRIVER_READY of this boot or wake.
// (The state may not say Ready yet when the event comes in.) After a wake only one that the firmware made on its
// own counts, which it reports approved / rejected: the others come back by themselves. At boot every one counts:
// after a restart, unlike after a power-off, the flags are missing, and a Windows PC answered our login but never
// sent its own, because for it the old one was still good (2026-12-28).
static bool fromBeforeUs(uint16_t linkInfo, uint64_t route) {
	const bool made = linkInfo & (ICM_LINK_INFO_APPROVED | ICM_LINK_INFO_REJECTED);
	if (!g.bridgeRetrain || depthOf(route) != 1 || (!made && g.powerEpoch))
		return false;
	uint64_t announced = 0;
	absolutetime_to_nanoseconds(g.announcedAbs, &announced);
	return nowNs() - announced < kReportWindowNs;
}

static void peerConnected(const uint8_t *wire) {
	const uint16_t li = (uint16_t)(rdBE(wire + offsetof(IcmFrEventXDomainConnected, reserved)) >> 16);
	const uint32_t link = li & ICM_LINK_INFO_LINK_MASK;
	uint64_t route = ((uint64_t)rdBE(wire + offsetof(IcmFrEventXDomainConnected, local_route_hi)) << 32 |
	                  rdBE(wire + offsetof(IcmFrEventXDomainConnected, local_route_lo))) & kRouteMask;
	if (!route)
		route = link;
	const int c = connectorOf(route & 0x3f);
	Peer n {};
	uint32_t any = 0;
	for (uint32_t i = 0; i < 4; i++) {
		n.remote[i] = rdRaw(wire + offsetof(IcmFrEventXDomainConnected, remote_uuid) + 4 * i);
		n.icm[i] = rdRaw(wire + offsetof(IcmFrEventXDomainConnected, local_uuid) + 4 * i);
		any |= n.remote[i];
	}
	if (c < 0 || !any) {
		logLine("bridge: peer on route 0x%llx link %u not usable", (unsigned long long)route, link);
		return;
	}
	nhiPortLimit();
	n.swap = appleDomainUuid(n.apple) && memcmp(n.apple, n.icm, sizeof(n.icm)) != 0;
	const bool old = fromBeforeUs(li, route);

	IOSimpleLockLock(g.lock);
	Peer &p = gPeer[c];
	bool moved = false;
	for (Peer &o : gPeer)                          // moved to the other connector: it is no longer there
		if (&o != &p && o.up && memcmp(o.remote, n.remote, sizeof(n.remote)) == 0)
			moved |= peerLeaves(o);
	const bool same = memcmp(p.remote, n.remote, sizeof(n.remote)) == 0;
	const bool first = !(p.remote[0] | p.remote[1] | p.remote[2] | p.remote[3]);
	const bool here = p.up || p.held, again = same && here && p.route == route;
	if (!again) {
		if (here)
			peerLeaves(p);
		if (!same && !first)
			p.tx = p.rx = Lane {};             // paths to somebody else
		p.gen++;
		p.tries = 0;
		p.byApple = false;                     // a new connection: it may have asked again
		g.errorsToLog = 16;
	}
	if (old && p.retrain == Peer::NotNeeded)
		p.retrain = Peer::Wanted;
	p.held = p.retrain == Peer::Wanted || (again && p.held);    // reported twice: a reset under way goes on
	p.up = !p.held;
	p.clean = false;
	p.cleanAt = 0;
	p.askAt = 0;
	p.route = route;
	p.linkInfo = li;
	p.swap = n.swap;
	memcpy(p.remote, n.remote, sizeof(p.remote));
	memcpy(p.icm, n.icm, sizeof(p.icm));
	memcpy(p.apple, n.apple, sizeof(p.apple));
	const bool work = moved || p.held || p.drop || (p.tx.path && p.rx.path && !p.approved);
	IOSimpleLockUnlock(g.lock);
	g.stats.xdPeers++;
	if (work)
		arm(kApproveDelayMs);
}

// deviceDepth: a device appeared there (1 = right at the connector). 0 = the peer itself left; the event
// names it, and like Linux we go by that: the news about the old peer may come after the new one is here.
// Unlike Linux also by the link, if there is one: the same computer may be at the other connector by now.
static void peerGone(uint32_t link, uint32_t deviceDepth, const uint8_t *uuid = nullptr) {
	const int at = connectorOf(link);
	if (at < 0 && !uuid)
		return;                                    // could be any of them
	bool work = false;
	IOSimpleLockLock(g.lock);
	for (uint32_t c = 0; c < kConnectors; c++) {
		Peer &p = gPeer[c];
		if (deviceDepth && (at < 0 || (int)c == at)) {
			p.clean = false;
			p.cleanAt = 0;
		}
		if (!(p.up || p.held) || (deviceDepth && deviceDepth < depthOf(p.route)))
			continue;
		if ((uuid && memcmp(p.remote, uuid, sizeof(p.remote)) != 0) || (at >= 0 && (int)c != at))
			continue;
		work |= peerLeaves(p);
	}
	IOSimpleLockUnlock(g.lock);
	if (work)
		arm(1);
	if (work && (g.trial & TrialLateDrop))
		arm(kLateDropMs + 10, gBridgeTimer);
}

void bridgeNoteEvent(const uint8_t *wire, uint32_t len) {
	if (!g.lock || !g.announcedAbs)                // unloaded: everything is reported again after the wake
		return;
	auto linkOf = [](uint32_t li) { return li & ICM_LINK_INFO_LINK_MASK; };
	switch ((uint8_t)rdBE(wire)) {
		case ICM_EVENT_XDOMAIN_CONNECTED:
			if (len >= sizeof(IcmFrEventXDomainConnected))
				peerConnected(wire);
			break;
		case ICM_EVENT_XDOMAIN_DISCONNECTED:
			if (len >= sizeof(IcmFrEventXDomainDisconnected))
				peerGone(linkOf(rdBE(wire + 4) >> 16), 0, wire + offsetof(IcmFrEventXDomainDisconnected, remote_uuid));
			else if (len >= 8)                     // without the CRC: a header alone names nobody
				peerGone(linkOf(rdBE(wire + 4) >> 16), 0);
			break;
		case ICM_EVENT_DEVICE_CONNECTED:
			// A device where the peer was: its router must be read for real again.
			if (len >= offsetof(IcmFrEventDeviceConnected, ep_name)) {
				uint32_t li = rdBE(wire + offsetof(IcmFrEventDeviceConnected, connection_key)) >> 16;
				uint32_t depth = (li & ICM_LINK_INFO_DEPTH_MASK) >> ICM_LINK_INFO_DEPTH_SHIFT;
				if (linkOf(li))
					peerGone(linkOf(li), depth ? depth : 1);
			}
			break;
		default:
			break;
	}
}

// Is the peer whose lanes are about to be switched off still the one that was put on hold?
bool bridgeHolds(uint32_t connector, uint32_t epoch) {
	IOSimpleLockLock(g.lock);
	const bool yes = gPeer[connector].held && g.powerEpoch == epoch;
	IOSimpleLockUnlock(g.lock);
	return yes;
}

static bool peerAt(uint64_t route, Peer *out) {
	const int c = connectorOf(route & 0x3f);
	if (c < 0)
		return false;
	IOSimpleLockLock(g.lock);
	const bool hit = gPeer[c].up && gPeer[c].route == route;
	if (hit)
		*out = gPeer[c];
	IOSimpleLockUnlock(g.lock);
	return hit;
}

// ---------------------------------------------------------------------------------------------
// Frames (Apple's control-path work loop)
// ---------------------------------------------------------------------------------------------

static bool isDiscovery(const uint8_t *buf, uint32_t body) {
	if (body < kXdpBodyOff)
		return false;
	for (uint32_t i = 0; i < 16; i += 4)
		if (rdBE(buf + kHdrBytes + i) != rdRaw(kXdpUuid + i))
			return false;
	return true;
}

// Source and destination UUID are the 4-dword groups right behind the type (discovery protocol, dwords
// 8 and 12) or behind the protocol UUID (ThunderboltIP, dwords 7 and 11). Property data starts at dword 18
// and is never looked at.
static bool exchangeUuid(uint8_t *buf, uint32_t body, const uint32_t from[4], const uint32_t to[4]) {
	bool changed = false;
	for (uint32_t i = 7; i <= 12 && 4 * (i + 4) <= body; i++) {
		if (memcmp(buf + 4 * i, from, 16) != 0)
			continue;
		memcpy(buf + 4 * i, to, 16);
		changed = true;
		i += 3;
	}
	if (changed)
		__atomic_fetch_add(&g.stats.xdUuidSwaps, 1, __ATOMIC_RELAXED);
	return changed;
}

// Which of our two UUIDs does the peer use for us? Only frames that carry the peer's own idea of it count:
// property requests (destination, dword 12) and ThunderboltIP (target, dword 11). Its property responses
// just repeat what we wrote into the request.
static void noteOurName(const Peer &p, const uint8_t *buf, uint32_t body, uint8_t pdf, uint64_t route) {
	uint32_t at = 11;
	if (isDiscovery(buf, body)) {
		if (pdf != PDF_XDOMAIN_REQ || rdBE(buf + kXdpTypeOff) != XDP_PROPERTIES_REQUEST)
			return;
		at = 12;
	}
	if (4 * (at + 4) > body)
		return;
	const bool byApple = memcmp(buf + 4 * at, p.apple, 16) == 0;
	if (byApple == p.byApple || (!byApple && memcmp(buf + 4 * at, p.icm, 16) != 0))
		return;
	IOSimpleLockLock(g.lock);
	Peer &now = gPeer[connectorOf(route & 0x3f)];
	if (now.up && now.route == route)
		now.byApple = byApple;
	IOSimpleLockUnlock(g.lock);
	logLine("bridge: the peer knows us by the UUID of %s", byApple ? "macOS" : "the ICM");
}

bool bridgeTransmit(ConfigCommand *cmd, TxCommand *tx, uint8_t *buf, uint32_t len, uint8_t pdf, uint64_t route) {
	if ((pdf != PDF_READ && pdf != PDF_XDOMAIN_REQ && pdf != PDF_XDOMAIN_RESP) || !route || len < kHdrBytes + 4)
		return false;
	Peer p;
	if (!peerAt(route, &p))
		return false;
	const uint32_t body = (len - 4) & ~3U;

	if (pdf == PDF_READ) {
		swallowRequest(cmd, tx, buf, len, route, pdf, PkLoop);
		g.stats.xdReadsAnswered++;
		return true;
	}
	if (pdf == PDF_XDOMAIN_REQ && isDiscovery(buf, body)) {
		const uint32_t type = rdBE(buf + kXdpTypeOff);
		if (type == XDP_UUID_REQUEST || type == XDP_UUID_REQUEST_OLD) {
			swallowRequest(cmd, tx, buf, len, route, pdf, PkUuid);
			g.stats.xdUuidsAnswered++;
			return true;
		}
		if (type == XDP_LINK_CHANGE_REQUEST) {
			swallowRequest(cmd, tx, buf, len, route, pdf, PkRefuse);
			g.stats.xdBondingRefused++;
			return true;
		}
	}
	if (p.swap && !p.byApple && exchangeUuid(buf, body, p.apple, p.icm))
		sealPacket(buf, body);
	return false;
}

void bridgeReceive(uint8_t *buf, uint32_t len, uint8_t pdf, uint64_t route) {
	Peer p;
	if (len < kXdpBodyOff + 4 || !peerAt(route, &p) || !rxCrcOk(buf, len))
		return;                                    // damaged frames are Apple's to reject
	const uint32_t body = (len & ~3U) - 4;
	bool changed = false;
	if (pdf == PDF_XDOMAIN_REQ && isDiscovery(buf, body) && rdBE(buf + kXdpTypeOff) == XDP_LINK_CHANGE_REQUEST) {
		wrBE(buf + kXdpTypeOff, XDP_TYPE_UNKNOWN);
		g.stats.xdBondingRefused++;
		logLine("bridge: lane bonding request of the peer refused");
		changed = true;
	}
	if (p.swap) {
		noteOurName(p, buf, body, pdf, route);
		changed |= exchangeUuid(buf, body, p.icm, p.apple);
	}
	if (changed)
		sealPacket(buf, body);
}

// The host router answered the read that stood in for Apple's request. Turn that frame into the answer
// Apple's command expects. p.data holds Apple's own route and sequence number.
bool bridgeAnswer(RxCommand *rx, uint8_t *buf, const Pending &p) {
	const uint64_t route = (((uint64_t)(bswap32(p.data[0]) & 0x3fffff)) << 32 | bswap32(p.data[1])) & kRouteMask;
	Peer peer;
	if (!peerAt(route, &peer))
		return false;
	uint32_t body = kXdpBodyOff;
	if (p.kind == PkUuid) {
		memcpy(buf + kXdpBodyOff, peer.remote, 16);
		body += 16;
	} else {
		wrBE(buf + kXdpBodyOff, XDP_ERROR_UNKNOWN_PACKET);
		body += 4;
	}
	wrRaw(buf, p.data[0]);
	wrRaw(buf + 4, p.data[1]);
	wrBE(buf + 8, (bswap32(p.data[2]) & 3U << 27) | (body - kHdrBytes) / 4);
	for (uint32_t i = 0; i < 16; i += 4)
		wrBE(buf + kHdrBytes + i, rdRaw(kXdpUuid + i));
	wrBE(buf + kXdpTypeOff, p.kind == PkUuid ? XDP_UUID_RESPONSE : XDP_ERROR_RESPONSE);
	sealPacket(buf, body);
	g.fn.rxSetRecvLength(rx, body + 4);
	g.fn.rxSetEOF(rx, PDF_XDOMAIN_RESP);
	return true;
}

// ---------------------------------------------------------------------------------------------
// Data path
// ---------------------------------------------------------------------------------------------

// Right after a successful IOThunderboltPath::activateSynchronous(), usually with the controller gate held.
void bridgePathActivated(Path *path) {
	if (!path || !g.ctrl || !g.translate || !g.mode)
		return;
	Port *nhi = g.fn.ctrlGetNHIPort(g.ctrl), *src = g.fn.pathGetSrcPort(path), *dst = g.fn.pathGetDstPort(path);
	if (!nhi || !src || !dst || (src == nhi) == (dst == nhi))
		return;                                    // not between a ring and the cable
	const bool isTx = src == nhi;
	Port *lane = isTx ? dst : src;
	const uint64_t route = g.fn.portGetRoute(lane) & kRouteMask;
	const uint32_t hostPort = route ? (uint32_t)(route & 0x3f) : g.fn.portGetNumber(lane);
	const int c = connectorOf(hostPort);
	if (c < 0)
		return;
	const Lane n {path, (uint16_t)g.fn.pathGetSrcHop(path), (uint16_t)g.fn.pathGetDstHop(path)};

	IOSimpleLockLock(g.lock);
	Peer &p = gPeer[c];
	(isTx ? p.tx : p.rx) = n;                      // the newest one counts
	p.drop |= p.approved;
	setApproved(p, false);
	p.tries = 0;
	p.gen++;
	const bool up = p.up, work = p.drop || (up && p.tx.path && p.rx.path);
	IOSimpleLockUnlock(g.lock);
	TBXLOG("bridge: Apple activated %s on port %u, hop %u -> %u%s", isTx ? "TX" : "RX", hostPort, n.srcHop, n.dstHop,
	       up ? "" : " (no peer reported by the ICM)");
	if (work)
		arm(kApproveDelayMs);
}

// Right before IOThunderboltPath::deactivateSynchronous(): Apple clears the hop entry and then polls until
// no packet is pending, which never ends in time while the firmware's path still carries traffic.
void bridgePathDeactivating(Path *path) {
	int hit = -1;
	bool hot = false, isTx = false, readyToClean = false;
	IOSimpleLockLock(g.lock);
	for (uint32_t c = 0; path && c < kConnectors; c++) {
		Peer &p = gPeer[c];
		if (p.tx.path != path && p.rx.path != path)
			continue;
		isTx = p.tx.path == path;
		(p.tx.path == path ? p.tx : p.rx) = Lane {};
		hot = p.approved || p.drop;
		setApproved(p, false);
		p.drop = false;
		if (p.clean && !p.tx.path && !p.rx.path) {
			p.cleanAt = 0;
			readyToClean = true;
		}
		p.gen++;                                   // an approval in flight is undone by bridgeThread()
		hit = (int)c;
		break;
	}
	IOSimpleLockUnlock(g.lock);
	if (hit >= 0)
		logLine("trial: Apple lets go of the %s path on connector %d%s", isTx ? "TX" : "RX", hit, hot ? ", still approved" : "");
	if (hit < 0 || !hot) {
		if (readyToClean)
			arm(kApproveDelayMs);
		return;
	}
	const uint32_t epoch = g.powerEpoch;
	IOReturn r = icmDisconnectXDomain((uint32_t)hit);
	g.stats.xdDisconnects++;
	IOSimpleLockLock(g.lock);
	const bool again = g.powerEpoch == epoch && dropFailed(gPeer[hit], r);
	const bool look = gPeer[hit].sweep = r == kIOReturnSuccess;
	IOSimpleLockUnlock(g.lock);
	TBXLOG("bridge: path on connector %d taken down -> 0x%x%s", hit, r, again ? ", trying again" : "");
	if (again)
		arm(kDropRetryMs);
	else if (look)
		arm(kApproveDelayMs);                  // not here: Apple may hold the gate that a config command needs
}

// Item 8. Without the ICM in charge the network is Apple's alone.
bool bridgeTxFlowControl(bool wanted) {
	if (!wanted || g.bridgeTxE2E || (g.trial & TrialTxE2E) || !g.translate)
		return wanted;
	logLine("bridge: end-to-end flow control left off for the transmit ring");
	return false;
}

// Item 9. True: a command that is to be bound to `mapper` can stay as it is.
bool bridgeBound(TxCommand *cmd, const void *mapper) {
	if (mapper || !fast(FastBind) || !g.fn.txGetDMACommand || !g.fn.txGetDMACommand(cmd))
		return false;
	g.stats.xdFastBinds++;
	return true;
}

bool bridgeBound(RxCommand *cmd, const void *mapper) {
	if (mapper || !fast(FastRxBind) || !g.fn.rxGetDMACommand || !g.fn.rxGetDMACommand(cmd))
		return false;
	g.stats.xdFastRxBinds++;
	return true;
}

// Item 9. Before a queue looks for its mapper. True: it has none.
bool bridgeNoMapper(const void *queue, bool receive) {
	if (!queue || queue != gNoMapper[receive] || !fast(FastMapper))
		return false;
	g.stats.xdFastMapper[receive]++;
	return true;
}

void bridgeMapperSeen(const void *queue, bool receive, const void *mapper) {
	if (!mapper && fast(FastMapper))
		gNoMapper[receive] = queue;
}

// Item 9. IOThunderboltCommandQueue::dequeueCommand() takes the lock (+0x20) and then the first entry of the list
// (+0x10), which points to itself when it is empty. A command is put in before the thread that did it looks here.
static constexpr uint32_t kQueueHead = 0x10;

// The machine code says whether the list is where it was in 15.8.3 and 26.7.5.
bool bridgeQueueLayoutKnown(const uint8_t *code) {
	static const uint8_t lock[] {0x49, 0x89, 0xfe, 0x48, 0x8b, 0x7f, 0x20, 0xe8};                   // rdi -> r14, [rdi+20h]
	static const uint8_t head[] {0x49, 0x8d, 0x7e, 0x10, 0x49, 0x8b, 0x5e, 0x10, 0x48, 0x39, 0xdf}; // [r14+10h] == r14+10h
	return code && !memcmp(code + 10, lock, sizeof(lock)) && !memcmp(code + 22, head, sizeof(head));
}

bool bridgeQueueEmpty(const void *queue) {
	if (!queue || !fast(FastQueues))
		return false;
	const uint8_t *head = static_cast<const uint8_t *>(queue) + kQueueHead;
	return *reinterpret_cast<const uint8_t *const volatile *>(head) == head;
}

void bridgeReset() {
	if (!g.lock)
		return;
	IOSimpleLockLock(g.lock);
	for (auto &p : gPeer) {
		peerLeaves(p);
		p.drop = false;                            // went with the firmware
		p.dropTries = 0;
		p.sweep = false;
		p.clean = false;
		p.cleanAt = 0;
		p.askAt = 0;
		p.retrain = Peer::NotNeeded;               // decided again after the wake
	}
	g.trial = 0; // no trial carries over into the next wake
	IOSimpleLockUnlock(g.lock);
}

// Changing the test while the previous disconnect is queued would change the treatment mid-round.
bool bridgeSetTrialIfIdle(uint32_t bits) {
	if (!g.lock)
		return false;
	IOSimpleLockLock(g.lock);
	bool busy = g.goingDown || g.shutdown;
	for (const auto &p : gPeer)
		busy |= p.up || p.held || p.approved || p.drop || p.busy || p.sweep || p.clean;
	if (!busy)
		g.trial = bits;
	IOSimpleLockUnlock(g.lock);
	return !busy;
}

bool bridgeIsIdle() {
	if (!g.lock)
		return false;
	IOSimpleLockLock(g.lock);
	bool busy = g.goingDown || g.shutdown;
	for (const auto &p : gPeer)
		busy |= p.up || p.held || p.approved || p.drop || p.busy || p.sweep || p.clean || p.tx.path || p.rx.path;
	IOSimpleLockUnlock(g.lock);
	return !busy;
}

uint32_t bridgeSummary(bool *approved) {
	uint32_t n = 0;
	*approved = false;
	IOSimpleLockLock(g.lock);
	for (auto &p : gPeer) {
		n += p.up;
		*approved |= p.approved;
	}
	IOSimpleLockUnlock(g.lock);
	return n;
}

static void bridgeThread(thread_call_param_t, thread_call_param_t) {
	for (uint32_t c = 0; c < kConnectors && !g.shutdown; c++) {
		for (bool more = true; more && !g.shutdown;) {
			enum { None, Disconnect, Sweep, Clean, Approve, Retrain, AskAgain } act = None;
			uint32_t wayPort = 0, wayHop = 0, wayRing = 0;
			bool reload = false;
			IcmFrApproveXDomain rq {};
			uint32_t gen = 0;
			const uint32_t epoch = g.powerEpoch;
			IOSimpleLockLock(g.lock);
			Peer &p = gPeer[c];
			if (p.busy) {
				// another run of this thread is waiting for the firmware and looks again afterwards
			} else if (p.drop && p.dropAt && nowNs() < p.dropAt && (p.tx.path || p.rx.path)) {
				// TrialLateDrop: bridgePathDeactivating() does it, or the timer if Apple keeps its paths
			} else if (p.drop) {
				if (p.dropAt && (g.trial & TrialLateDrop))
					logLine("trial: delayed disconnect without Apple callback");
				p.drop = false;
				p.busy = true;                     // two steps: an approval in between would be undone by the second
				act = Disconnect;
			} else if (p.sweep) {
				p.sweep = false;
				p.busy = true;                     // before anything new is approved, it may use the same entry
				act = Sweep;
				wayPort = p.wayPort;
				wayHop = p.wayHop;
			} else if (p.clean && p.cleanAt && nowNs() < p.cleanAt && (p.tx.path || p.rx.path)) {
				// TrialClean: let Apple stop its TX/RX rings before restoring registers
			} else if (p.clean) {
				p.clean = false;
				p.cleanAt = 0;
				if (!p.up && !p.held && !p.approved) {
					p.busy = true;
					act = Clean;
					wayPort = p.wayPort;
					wayHop = p.wayHop;
					wayRing = p.wayRing;
					reload = (g.trial & TrialCleanReload) != 0;
				}
			} else if (p.held && p.retrain == Peer::Wanted) {
				p.retrain = Peer::Done;
				act = Retrain;
			} else if (p.askAt && nowNs() >= p.askAt) {
				p.askAt = 0;
				act = AskAgain;
			} else if (p.up && p.tx.path && p.rx.path && !p.approved && p.tries < kApproveTries) {
				act = Approve;
				p.busy = true;
				p.tries++;
				gen = p.gen;
				rq.hdr.code = ICM_APPROVE_XDOMAIN;
				rq.link_info = p.linkInfo & (ICM_LINK_INFO_LINK_MASK | ICM_LINK_INFO_DEPTH_MASK);
				for (uint32_t i = 0; i < 4; i++)
					wrRaw(rq.remote_uuid + 4 * i, bswap32(p.remote[i]));
				rq.transmit_path = p.tx.dstHop;
				rq.transmit_ring = p.tx.srcHop;
				rq.receive_path = p.rx.srcHop;
				rq.receive_ring = p.rx.dstHop;
			}
			IOSimpleLockUnlock(g.lock);

			if (act == None)
				break;
			if (act == Disconnect) {
				IOReturn r = icmDisconnectXDomain(c);
				g.stats.xdDisconnects++;
				IOSimpleLockLock(g.lock);
				p.busy = false;
				const bool again = g.powerEpoch == epoch && dropFailed(p, r);
				p.sweep = r == kIOReturnSuccess && g.powerEpoch == epoch;
				IOSimpleLockUnlock(g.lock);
				TBXLOG("bridge: stale path on connector %u taken down -> 0x%x%s", c, r, again ? ", trying again" : "");
				if (again) {
					arm(kDropRetryMs);
					break;                         // nothing new is approved on this connector until then
				}
				continue;
			}
			if (act == Sweep) {
				uint32_t was = 0;
				IOReturn r = wayHop ? icmSweepHop(wayPort, wayHop, &was) : kIOReturnNotFound;
				bool waitClean = false;
				IOSimpleLockLock(g.lock);
				p.busy = false;
				if ((g.trial & (TrialClean | TrialCleanReload)) && !p.up && !p.held && !p.approved &&
				    g.powerEpoch == epoch && !g.goingDown && !g.shutdown) {
					p.clean = true;
					p.cleanAt = (p.tx.path || p.rx.path) ? nowNs() + kCleanWaitMs * 1000000ULL : 0;
					waitClean = p.cleanAt != 0;
				}
				IOSimpleLockUnlock(g.lock);
				if (r == kIOReturnNotFound)
					logLine("bridge: port %u HopID %u after that: 0x%08x, nothing left of the computer", wayPort, wayHop, was);
				else
					TBXLOG("bridge: port %u HopID %u still led to the NHI (0x%08x), switched off -> 0x%x", wayPort, wayHop, was, r);
				if (waitClean)
					arm(kCleanWaitMs + 10, gBridgeTimer);
				continue;
			}
			if (act == Clean) {
				IOReturn r = icmCleanAfterXDomain(c, wayPort, wayHop, wayRing, reload, epoch);
				IOSimpleLockLock(g.lock);
				p.busy = false;
				IOSimpleLockUnlock(g.lock);
				TBXLOG("bridge: clean on connector %u (reload %u) -> 0x%x", c, (unsigned)reload, r);
				continue;
			}
			if (act == AskAgain) {
				IOReturn r = icmAnnounceAgain();
				TBXLOG("bridge: peer on connector %u not reported again, asked the ICM -> 0x%x", c, r);
				continue;
			}
			if (act == Retrain) {
				IOReturn r = icmRetrainConnector(c, epoch);
				IOSimpleLockLock(g.lock);
				if (g.powerEpoch != epoch) {       // slept meanwhile: what is noted now belongs to the wake
					IOSimpleLockUnlock(g.lock);
					TBXLOG("bridge: lanes of connector %u off and on overtaken by sleep -> 0x%x", c, r);
					continue;
				}
				// The lanes are on and the peer never left: use the connection as it is.
				const bool asIs = r != kIOReturnSuccess && r != kIOReturnOffline && p.held;
				if (asIs)
					p.up = true;
				else if (!p.up && r != kIOReturnAborted)
					p.askAt = nowNs() + kReportAgainMs * 1000000ULL;
				p.held = false;
				IOSimpleLockUnlock(g.lock);
				g.stats.xdRetrains += r == kIOReturnSuccess;
				TBXLOG("bridge: peer on connector %u was there before us, lanes off and on -> 0x%x%s", c, r,
				       asIs ? ", used as it is" : "");
				if (asIs)
					scheduleRescan(250);
				else
					arm(kReportAgainMs + 10, gBridgeTimer);
				continue;
			}

			if (g.trial & TrialSnap) {
				// A long series of reads may outlive the peer, the selected path or this power epoch.
				const IOReturn snapStatus = icmSnap(1);
				IOSimpleLockLock(g.lock);
				const bool stale = p.gen != gen || !p.up || g.powerEpoch != epoch;
				const bool cancel = snapStatus != kIOReturnSuccess || stale || g.goingDown || g.shutdown;
				if (cancel) {
					p.busy = false;
					if (!stale)
						p.tries = kApproveTries;
					more = stale && p.up && g.powerEpoch == epoch && !g.goingDown && !g.shutdown;
				}
				IOSimpleLockUnlock(g.lock);
				if (cancel) {
					TBXLOG("trial: cancelled pre-approval snapshot 0x%x stale %u", snapStatus, (unsigned)stale);
					continue;
				}
			}
			if (g.trial & TrialNoApprove) {
				IOSimpleLockLock(g.lock);
				p.busy = false;
				p.tries = kApproveTries;           // nor later; a new path or peer starts over and ends here again
				more = p.gen != gen;
				if (more)
					p.tries = 0;
				IOSimpleLockUnlock(g.lock);
				TBXLOG("trial: APPROVE_XDOMAIN not sent (tx path %u ring %u, rx path %u ring %u)", rq.transmit_path,
				       rq.transmit_ring, rq.receive_path, rq.receive_ring);
				continue;
			}
			IOReturn r = icmApproveXDomain(&rq);
			IOSimpleLockLock(g.lock);
			p.busy = false;
			const bool current = p.gen == gen;
			if (r == kIOReturnSuccess) {
				setApproved(p, current);
				p.wayPort = rq.link_info & ICM_LINK_INFO_LINK_MASK;
				p.wayHop = rq.receive_path;
				p.wayRing = rq.transmit_ring;
				p.drop |= !current;                // Apple changed its mind while the firmware was at it
			}
			const bool retry = r != kIOReturnSuccess && current && p.tries < kApproveTries;
			more = !current;                       // something new to look at
			IOSimpleLockUnlock(g.lock);
			(r == kIOReturnSuccess ? g.stats.xdApproved : g.stats.xdApproveFailures)++;
			if (r == kIOReturnSuccess)
				rtpcPathApproved();
			TBXLOG("bridge: APPROVE_XDOMAIN link_info 0x%04x tx path %u ring %u, rx path %u ring %u -> 0x%x%s", rq.link_info,
			       rq.transmit_path, rq.transmit_ring, rq.receive_path, rq.receive_ring, r,
			       !current ? " (outdated)" : retry ? ", trying again" : "");
			if (retry)
				arm(kApproveRetryMs);
		}
	}
	schedulePublish();
}

bool initBridge() {
	if (!gBridgeCall)
		gBridgeCall = thread_call_allocate(bridgeThread, nullptr);
	if (!gBridgeTimer)
		gBridgeTimer = thread_call_allocate(bridgeThread, nullptr);
	return gBridgeCall && gBridgeTimer;
}

} // namespace tbx
