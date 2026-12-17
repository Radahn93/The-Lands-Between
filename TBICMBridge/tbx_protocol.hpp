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

enum : uint16_t {
	ICM_LINK_INFO_LINK_MASK   = 0x0007,
	ICM_LINK_INFO_DEPTH_SHIFT = 4,
	ICM_LINK_INFO_DEPTH_MASK  = 0x00f0,
	ICM_LINK_INFO_APPROVED    = 1 << 8,
	ICM_LINK_INFO_REJECTED    = 1 << 9,
	ICM_LINK_INFO_BOOT        = 1 << 10,
};

// Security level reported by DRIVER_READY (Linux enum tb_security_level)
enum : uint32_t { SL_NONE = 0, SL_USER = 1, SL_SECURE = 2, SL_DPONLY = 3, SL_USBONLY = 4, SL_NOPCIE = 5 };

// ---------------------------------------------------------------------------------------------
// NHI MMIO (BAR0). Linux nhi_regs.h / nhi.h. Apple's AppleThunderboltNHI never touches these
// (verified: no access to 0x39900..0x39944 or REG_RESET 0x39898 in AppleThunderboltNHI 7.2.81).
// ---------------------------------------------------------------------------------------------
enum : uint32_t {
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
	REG_FW_STS_ICM_EN            = 1u << 0,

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
