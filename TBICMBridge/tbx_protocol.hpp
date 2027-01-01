//
//  tbx_protocol.hpp
//  TBICMBridge
//
//  Thunderbolt 3 control-packet and Intel ICM definitions.
//
//  Sources:
//   * USB4 spec / Thunderbolt 3 control packet layout (public).
//   * Linux drivers/thunderbolt/tb_msgs.h, nhi_regs.h, nhi.h, include/linux/thunderbolt.h.
//   * Apple IOThunderboltFamily 9.3.3 (macOS 15.8.3 24H241), reverse engineered with REA/Ghidra:
//       IOThunderboltConfigReadCommand::prepareForExecution   -> setEOF/setSOF(1)
//       IOThunderboltConfigWriteCommand::prepareForExecution  -> setEOF/setSOF(2)
//       IOThunderboltConfigNotifyAckCommand                   -> 4
//       IOThunderboltConfigXDomain*Command                    -> 6 / 7
//       IOThunderboltConfigCMOverrideCommand                  -> 8
//       IOThunderboltConfigResetCommand                       -> 9
//       IOThunderboltConfigPrepareToSleepCommand              -> 0xd
//     Packet body: dword0 = route_hi (22 bits), dword1 = route_lo, dword2 = address,
//     then data, then CRC32C; every dword big-endian on the wire. CRC via _IOThunderboltCRC32.
//

#ifndef tbx_protocol_hpp
#define tbx_protocol_hpp

#include <stdint.h>
#include <stddef.h>

namespace tbx {

// Frame type (PDF). Apple stores it with IOThunderbolt{Transmit,Receive}Command::{set,get}EOF/SOF.
enum : uint8_t {
	PDF_READ             = 1,
	PDF_WRITE            = 2,
	PDF_ERROR            = 3,
	PDF_NOTIFY_ACK       = 4,
	PDF_EVENT            = 5,
	PDF_XDOMAIN_REQ      = 6,
	PDF_XDOMAIN_RESP     = 7,
	PDF_OVERRIDE         = 8,
	PDF_RESET            = 9,
	PDF_ICM_EVENT        = 10,
	PDF_ICM_CMD          = 11,
	PDF_ICM_RESP         = 12,
	PDF_PREPARE_TO_SLEEP = 13,
};

enum : uint32_t {
	CFG_HOPS     = 0,
	CFG_PORT     = 1,
	CFG_SWITCH   = 2,
	CFG_COUNTERS = 3,
};

static constexpr uint32_t kMaxPacket      = 256;          // IOThunderboltControlPath rx frame size (0x100)
static constexpr uint32_t kHdrBytes       = 12;           // route_hi, route_lo, address
static constexpr uint32_t kMaxReadDwords  = (kMaxPacket - kHdrBytes - 4) / 4; // 60

// Lane adapter status and control (Linux PHY_PORT_CS1), port space. Seen on this NUC: 0x0824003c on both
// lanes with a device attached (state 2), 0x1c14001c with nothing attached (state 7).
static constexpr uint32_t kLaneCs1         = 0x37;
static constexpr uint32_t kLaneCs1Disable  = 1U << 14;
static inline uint32_t laneState(uint32_t cs1) { return (cs1 >> 26) & 0xf; }
static constexpr uint32_t kLaneUp          = 2;
static constexpr uint32_t kLaneEmpty       = 7;

// First dword of a hop entry (Linux struct tb_regs_hop), at 2 * HopID in the hop space of the port where the
// packets come in: next HopID [10:0], port they leave by [16:11], enabled [31]. The ICM's own entry for an X5
// on this NUC, port 6 HopID 8: 0x800e0808, i.e. to port 1, HopID 8.
static constexpr uint32_t kHopEnabled      = 1U << 31;
static inline uint32_t hopOutPort(uint32_t entry) { return (entry >> 11) & 0x3f; }

// Address dword (CPU order). Matches Apple's packing in prepareForExecution:
//   offset[12:0] | length[18:13] | port[24:19] | space[26:25] | seq[28:27]
struct Addr {
	uint32_t offset, length, port, space, seq;
	static Addr decode(uint32_t v) {
		return Addr {v & 0x1fff, (v >> 13) & 0x3f, (v >> 19) & 0x3f, (v >> 25) & 3, (v >> 27) & 3};
	}
	uint32_t encode() const {
		return (offset & 0x1fff) | (length & 0x3f) << 13 | (port & 0x3f) << 19 |
		       (space & 3) << 25 | (seq & 3) << 27;
	}
};

// A response does not echo the port of the request: its port field names the responder's
// upstream adapter (Linux ctl.c check_config_address: "We cannot check addr->port as it is set to
// the upstream port of the sender"). Observed on this NUC: route-0 requests sent with port 0 come
// back with port 5, the Alpine Ridge NHI adapter. Responses are therefore matched on route, space,
// offset, length and seq only.
static constexpr uint32_t kAddrPortMask = 0x3fU << 19;
static inline bool sameRequestAddr(uint32_t a, uint32_t b) {
	return (a & ~kAddrPortMask) == (b & ~kAddrPortMask);
}

static inline uint32_t bswap32(uint32_t v) { return __builtin_bswap32(v); }
static inline uint32_t rdBE(const uint8_t *p) { uint32_t v; __builtin_memcpy(&v, p, 4); return bswap32(v); }
static inline void wrBE(uint8_t *p, uint32_t v) { v = bswap32(v); __builtin_memcpy(p, &v, 4); }
static inline uint32_t rdRaw(const uint8_t *p) { uint32_t v; __builtin_memcpy(&v, p, 4); return v; }
static inline void wrRaw(uint8_t *p, uint32_t v) { __builtin_memcpy(p, &v, 4); }

// Apple compares route strings masked with 0x3fffffffffffff (54 bits).
static constexpr uint64_t kRouteMask = 0x3fffffffffffffULL;
static inline uint64_t pktRoute(const uint8_t *pkt) {
	return (((uint64_t)(rdBE(pkt) & 0x3fffff)) << 32 | rdBE(pkt + 4)) & kRouteMask;
}

// ---------------------------------------------------------------------------------------------
// Intel ICM (firmware connection manager). Layout identical to Linux tb_msgs.h.
// The struct is built in host (little-endian) order; on the wire every dword is byte-swapped
// (Linux: cpu_to_be32_array over the whole packet). There is no route header.
// ---------------------------------------------------------------------------------------------
enum : uint8_t {
	ICM_GET_TOPOLOGY       = 0x01,
	ICM_DRIVER_READY       = 0x03,
	ICM_APPROVE_DEVICE     = 0x04,
	ICM_CHALLENGE_DEVICE   = 0x05,
	ICM_ADD_DEVICE_KEY     = 0x06,
	ICM_XDOMAIN_PACKET_SENT = 0x08,     // response only, unasked; not in Linux, name from what it follows
	ICM_GET_ROUTE          = 0x0a,
	ICM_APPROVE_XDOMAIN    = 0x10,
	ICM_DISCONNECT_XDOMAIN = 0x11,
	ICM_PREBOOT_ACL        = 0x18,
};

enum : uint8_t {
	ICM_EVENT_DEVICE_CONNECTED     = 0x03,
	ICM_EVENT_DEVICE_DISCONNECTED  = 0x04,
	ICM_EVENT_XDOMAIN_CONNECTED    = 0x06,
	ICM_EVENT_XDOMAIN_DISCONNECTED = 0x07,
	ICM_EVENT_DP_CONFIG_CHANGED    = 0x08,
	ICM_EVENT_RTD3_VETO            = 0x0a,
};

enum : uint8_t {
	ICM_FLAGS_ERROR  = 1 << 0,
	ICM_FLAGS_NO_KEY = 1 << 1,
};

struct __attribute__((packed)) IcmHdr {
	uint8_t code;
	uint8_t flags;
	uint8_t packet_id;
	uint8_t total_packets;
};

struct __attribute__((packed)) IcmDriverReady {
	IcmHdr hdr;
};

struct __attribute__((packed)) IcmArDriverReadyResp {
	IcmHdr   hdr;
	uint8_t  romver;
	uint8_t  ramver;
	uint16_t info;
};

enum : uint16_t {
	ICM_AR_INFO_SLEVEL_MASK        = 0x000f,
	ICM_AR_INFO_BOOT_ACL_SHIFT     = 7,
	ICM_AR_INFO_BOOT_ACL_MASK      = 0x0f80,
	ICM_AR_INFO_BOOT_ACL_SUPPORTED = 1 << 13,
};
enum : uint8_t { ICM_AR_FLAGS_RTD3 = 1 << 6 };

struct __attribute__((packed)) IcmFrApproveDevice {
	IcmHdr   hdr;
	uint8_t  ep_uuid[16];
	uint8_t  connection_key;
	uint8_t  connection_id;
	uint16_t reserved;
};

struct __attribute__((packed)) IcmFrEventDeviceConnected {
	IcmHdr   hdr;
	uint8_t  ep_uuid[16];
	uint8_t  connection_key;
	uint8_t  connection_id;
	uint16_t link_info;
	uint32_t ep_name[55];
};

struct __attribute__((packed)) IcmFrEventDeviceDisconnected {
	IcmHdr   hdr;
	uint16_t reserved;
	uint16_t link_info;
};

// Another host (XDomain) appeared or left. local_* is how the firmware presents this computer to the peer.
struct __attribute__((packed)) IcmFrEventXDomainConnected {
	IcmHdr   hdr;
	uint16_t reserved;
	uint16_t link_info;
	uint8_t  remote_uuid[16];
	uint8_t  local_uuid[16];
	uint32_t local_route_hi, local_route_lo;
	uint32_t remote_route_hi, remote_route_lo;
};

struct __attribute__((packed)) IcmFrEventXDomainDisconnected {
	IcmHdr   hdr;
	uint16_t reserved;
	uint16_t link_info;
	uint8_t  remote_uuid[16];
};

// Request and answer have the same layout. Path = HopID on the cable, ring = NHI ring number.
struct __attribute__((packed)) IcmFrApproveXDomain {
	IcmHdr   hdr;
	uint16_t reserved;
	uint16_t link_info;          // link and depth only
	uint8_t  remote_uuid[16];
	uint16_t transmit_path, transmit_ring;
	uint16_t receive_path, receive_ring;
};
static_assert(sizeof(IcmFrEventXDomainConnected) == 56 && sizeof(IcmFrEventXDomainDisconnected) == 24 && sizeof(IcmFrApproveXDomain) == 32, "ICM XDomain layout");

enum : uint16_t {
	ICM_LINK_INFO_LINK_MASK   = 0x0007,
	ICM_LINK_INFO_DEPTH_SHIFT = 4,
	ICM_LINK_INFO_DEPTH_MASK  = 0x00f0,
	ICM_LINK_INFO_APPROVED    = 1 << 8,
	ICM_LINK_INFO_REJECTED    = 1 << 9,
	ICM_LINK_INFO_BOOT        = 1 << 10,
};

// ---------------------------------------------------------------------------------------------
// XDomain discovery protocol (PDF 6 request / 7 response), as Linux xdomain.c and Apple's
// IOThunderboltLocalNode::listenerCallback() speak it. After the 12-byte header: protocol UUID
// (dwords 3..6), type (dword 7), body. Dword 2 holds the payload length in dwords and the sequence
// number (<< 27). UUIDs are their 16 raw bytes, dword-swapped like everything else.
// ---------------------------------------------------------------------------------------------
static constexpr uint8_t kXdpUuid[16] {0xb6, 0x38, 0xd7, 0x0e, 0x42, 0xff, 0x40, 0xbb, 0x97, 0xc2, 0x90, 0xe2, 0xc0, 0xb2, 0xff, 0x07};
static constexpr uint32_t kXdpTypeOff = 28, kXdpBodyOff = 32;

enum : uint32_t {
	XDP_UUID_REQUEST_OLD    = 1,
	XDP_UUID_RESPONSE       = 2,
	XDP_PROPERTIES_REQUEST  = 3,
	XDP_ERROR_RESPONSE      = 7,
	XDP_UUID_REQUEST        = 12,
	XDP_LINK_CHANGE_REQUEST = 17,
	XDP_TYPE_UNKNOWN        = 0x7f,   // not a protocol value: Apple answers it with "unknown packet"
	XDP_ERROR_UNKNOWN_PACKET = 1,     // 4 (not ready) would make Apple try again up to 120 times
};

// Security level reported by DRIVER_READY (Linux enum tb_security_level)
enum : uint32_t { SL_NONE = 0, SL_USER = 1, SL_SECURE = 2, SL_DPONLY = 3, SL_USBONLY = 4, SL_NOPCIE = 5 };

// ---------------------------------------------------------------------------------------------
// NHI MMIO (BAR0). Linux nhi_regs.h / nhi.h. Apple's AppleThunderboltNHI never touches these
// (verified: no access to 0x39900..0x39944 or REG_RESET 0x39898 in AppleThunderboltNHI 7.2.81).
// ---------------------------------------------------------------------------------------------
enum : uint32_t {
	REG_CAPS                     = 0x39640,     // the one register here that Apple reads as well
	REG_CAPS_RINGS_MASK          = 0x000003ff,  // rings per direction, numbered from 0

	REG_INMAIL_DATA              = 0x39900,
	REG_INMAIL_CMD               = 0x39904,
	REG_OUTMAIL_CMD              = 0x3990c,
	REG_FW_STS                   = 0x39944,

	REG_INMAIL_CMD_MASK          = 0x000000ff,
	REG_INMAIL_ERROR             = 1u << 30,
	REG_INMAIL_OP_REQUEST        = 1u << 31,
	REG_OUTMAIL_CMD_OPMODE_SHIFT = 8,
	REG_OUTMAIL_CMD_OPMODE_MASK  = 0x00000f00,

	REG_FW_STS_NVM_AUTH_DONE     = 1u << 31,
	REG_FW_STS_CIO_RESET_REQ     = 1u << 30,
	REG_FW_STS_ICM_EN_CPU        = 1u << 2,
	REG_FW_STS_ICM_EN_INVERT     = 1u << 1,
	REG_FW_STS_ICM_EN            = 1u << 0,

	// NHI Ring 0 (control path) MMIO offsets for pre/post CIO-reset integrity checks (nhi_regs.h)
	REG_TX_RING0_BASE_LO         = 0x00000,
	REG_TX_RING0_BASE_HI         = 0x00004,
	REG_TX_RING0_CONS_PROD       = 0x00008,
	REG_TX_RING0_SIZE            = 0x0000c,
	REG_RX_RING0_BASE_LO         = 0x08000,
	REG_RX_RING0_BASE_HI         = 0x08004,
	REG_RX_RING0_CONS_PROD       = 0x08008,
	REG_RX_RING0_SIZE            = 0x0800c,
	REG_TX_RING0_OPTIONS         = 0x19800,
	REG_RX_RING0_OPTIONS         = 0x29800,
	REG_RING_INTR_MASK           = 0x38200,
	REG_RING_VALID               = 1u << 31,

	kNhiBar0MinSize              = 0x40000,
};

enum : uint32_t { NHI_FW_SAFE_MODE = 0, NHI_FW_AUTH_MODE = 1, NHI_FW_EP_MODE = 2, NHI_FW_CM_MODE = 3 };

enum : uint32_t {
	NHI_MAILBOX_SAVE_DEVS             = 0x05,
	NHI_MAILBOX_DISCONNECT_PCIE_PATHS = 0x06,
	NHI_MAILBOX_DRV_UNLOADS           = 0x07,
	NHI_MAILBOX_DISCONNECT_PA         = 0x10,
	NHI_MAILBOX_DISCONNECT_PB         = 0x11,
	NHI_MAILBOX_ALLOW_ALL_DEVS        = 0x23,
};

// Alpine Ridge NHIs (ICM protocol "AR": icm_ar_* in Linux). Titan Ridge uses a different
// DRIVER_READY layout and is deliberately not accepted here.
static inline bool isAlpineRidgeNHI(uint16_t vendor, uint16_t device) {
	if (vendor != 0x8086) return false;
	switch (device) {
		case 0x1575: // AR 2C
		case 0x1577: // AR 4C
		case 0x15bf: // AR LP
		case 0x15d2: // AR C 4C
		case 0x15d9: // AR C 2C  (NUC8i5BEK)
			return true;
		default:
			return false;
	}
}

} // namespace tbx

#endif /* tbx_protocol_hpp */
