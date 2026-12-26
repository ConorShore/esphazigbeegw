// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * spinel_proto.h - Spinel numbers used by this RCP. Values follow OpenThread's spinel.h at
 * fa9767c; report docs/research/04-ha-integration.md section 7 lists which host uses what.
 */
#ifndef SPINEL_PROTO_H
#define SPINEL_PROTO_H

/* Frame = header octet, packed-uint command, then (for PROP_ commands) packed-uint property id
 * and value. Header = 0b10 | IID (2 bits) | TID (4 bits). We are IID 0. */
#define SPINEL_HEADER_FLAG 0x80u
#define SPINEL_HEADER_FLAG_MASK 0xC0u
#define SPINEL_HEADER_IID(h) (((h) >> 4) & 0x03u)
#define SPINEL_HEADER_TID(h) ((h) & 0x0Fu)

#define SPINEL_CMD_NOOP 0u
#define SPINEL_CMD_RESET 1u
#define SPINEL_CMD_PROP_VALUE_GET 2u
#define SPINEL_CMD_PROP_VALUE_SET 3u
#define SPINEL_CMD_PROP_VALUE_INSERT 4u
#define SPINEL_CMD_PROP_VALUE_REMOVE 5u
#define SPINEL_CMD_PROP_VALUE_IS 6u /**< The only command we emit. */

#define SPINEL_RESET_PLATFORM 1u
#define SPINEL_RESET_STACK 2u
#define SPINEL_RESET_BOOTLOADER 3u

/* Property ids. Type letters: b bool, C u8, c i8, S u16, L u32, X u64, i packed uint,
 * E EUI-64 (big endian), U NUL-terminated string, A(x) array to the end of the frame. All
 * fixed-size integers are little endian. */
#define SPINEL_PROP_LAST_STATUS 0x00u              /* i        get, emit */
#define SPINEL_PROP_PROTOCOL_VERSION 0x01u         /* ii       get: 4, 3 */
#define SPINEL_PROP_NCP_VERSION 0x02u              /* U        get */
#define SPINEL_PROP_INTERFACE_TYPE 0x03u           /* i        get: 3 */
#define SPINEL_PROP_CAPS 0x05u                     /* A(i)     get */
#define SPINEL_PROP_HWADDR 0x08u                   /* E        get */
#define SPINEL_PROP_PHY_ENABLED 0x20u              /* b        get, set */
#define SPINEL_PROP_PHY_CHAN 0x21u                 /* C        get, set */
#define SPINEL_PROP_PHY_CCA_THRESHOLD 0x24u        /* c        get, set */
#define SPINEL_PROP_PHY_TX_POWER 0x25u             /* c        get, set */
#define SPINEL_PROP_PHY_RSSI 0x26u                 /* c        get */
#define SPINEL_PROP_PHY_RX_SENSITIVITY 0x27u       /* c        get */
#define SPINEL_PROP_MAC_SCAN_STATE 0x30u           /* C        get, set, emit */
#define SPINEL_PROP_MAC_SCAN_MASK 0x31u            /* A(C)     get, set */
#define SPINEL_PROP_MAC_SCAN_PERIOD 0x32u          /* S (ms)   get, set */
#define SPINEL_PROP_MAC_15_4_LADDR 0x34u           /* E        get, set */
#define SPINEL_PROP_MAC_15_4_SADDR 0x35u           /* S        get, set */
#define SPINEL_PROP_MAC_15_4_PANID 0x36u           /* S        get, set */
#define SPINEL_PROP_MAC_RAW_STREAM_ENABLED 0x37u   /* b        get, set */
#define SPINEL_PROP_MAC_PROMISCUOUS_MODE 0x38u     /* C        get, set */
#define SPINEL_PROP_MAC_ENERGY_SCAN_RESULT 0x39u   /* Cc       emit */
#define SPINEL_PROP_MAC_RX_ON_WHEN_IDLE_MODE 0x3Bu /* b        get, set */
#define SPINEL_PROP_STREAM_DEBUG 0x70u             /* U        emit */
#define SPINEL_PROP_STREAM_RAW 0x71u               /* see spinel_rcp.h  set, emit */
#define SPINEL_PROP_RCP_API_VERSION 0xB0u          /* i        get: 12 */
#define SPINEL_PROP_RCP_MIN_HOST_API_VERSION 0xB1u /* i        get: 4 */
#define SPINEL_PROP_MAC_SRC_MATCH_ENABLED 0x1303u  /* b        get, set */
#define SPINEL_PROP_MAC_SRC_MATCH_SHORT 0x1304u    /* A(S)     set, insert, remove */
#define SPINEL_PROP_MAC_SRC_MATCH_EXT 0x1305u      /* A(E)     set, insert, remove */
/** Project extension, for our host tools: rcp_radio_stats_t then spinel_rcp_stats_t, every
 *  field as u32 (L) in declaration order. Only ever extended at the end of each part, so the
 *  value starts with two C: number of fields in each part. */
#define SPINEL_PROP_VENDOR_STATS 0x3CF0u           /* CCA(L)   get */

#define SPINEL_PROTOCOL_MAJOR 4u
#define SPINEL_PROTOCOL_MINOR 3u
#define SPINEL_INTERFACE_TYPE 3u
#define SPINEL_RCP_API 12u
#define SPINEL_RCP_MIN_HOST_API 4u

/* CAPS reply, in this order (what an OpenThread 2.4 GHz RCP without extras reports, minus
 * COUNTERS and UNSOL_UPDATE_FILTER, which we do not implement). */
#define SPINEL_CAP_802_15_4_2450MHZ_OQPSK 24u
#define SPINEL_CAP_CONFIG_RADIO 34u
#define SPINEL_CAP_RCP_API_VERSION 64u
#define SPINEL_CAP_RCP_MIN_HOST_API_VERSION 65u
#define SPINEL_CAP_MAC_RAW 513u

#define SPINEL_SCAN_IDLE 0u
#define SPINEL_SCAN_BEACON 1u
#define SPINEL_SCAN_ENERGY 2u

typedef enum {
    SPINEL_STATUS_OK = 0,
    SPINEL_STATUS_FAILURE = 1,
    SPINEL_STATUS_UNIMPLEMENTED = 2,
    SPINEL_STATUS_INVALID_ARGUMENT = 3,
    SPINEL_STATUS_INVALID_STATE = 4,
    SPINEL_STATUS_INVALID_COMMAND = 5,
    SPINEL_STATUS_INVALID_INTERFACE = 6,
    SPINEL_STATUS_INTERNAL_ERROR = 7,
    SPINEL_STATUS_PARSE_ERROR = 9,
    SPINEL_STATUS_NOMEM = 11,
    SPINEL_STATUS_BUSY = 12,
    SPINEL_STATUS_PROP_NOT_FOUND = 13,
    SPINEL_STATUS_DROPPED = 14,
    SPINEL_STATUS_NO_ACK = 17,
    SPINEL_STATUS_CCA_FAILURE = 18,
    SPINEL_STATUS_ITEM_NOT_FOUND = 20,
    SPINEL_STATUS_RESET_POWER_ON = 112, /* 113..120: rcp_reset_reason_t */
    SPINEL_STATUS_RESET_SOFTWARE = 114
} spinel_status_t;

#endif /* SPINEL_PROTO_H */
