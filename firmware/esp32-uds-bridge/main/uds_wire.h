/* Copyright 2026 Gr3nSkyDragon. Licensed under GPLv3 or any later version.
 *
 * Serial framing between Azahar (Android) and this firmware. Mirrors
 * src/core/hle/service/nwm/uds_real/esp32_wire.{h,cpp} in the emulator - keep the two in step
 * (test/wire_test.c and src/tests/core/hle/service/nwm/esp32_wire.cpp share golden vectors).
 *
 *   raw frame = | version=1 | type | seq | flags | length:u16 LE | payload | crc32:u32 LE |
 *
 * CRC-32/ISO-HDLC (zlib) over everything before it; the raw frame is COBS encoded and terminated
 * by one 0x00 byte.
 */
#ifndef UDS_WIRE_H
#define UDS_WIRE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define UDS_WIRE_VERSION 1
#define UDS_WIRE_HEADER 6
#define UDS_WIRE_MAX_PAYLOAD 2432
#define UDS_WIRE_MAX_RAW (UDS_WIRE_HEADER + UDS_WIRE_MAX_PAYLOAD + 4)
#define UDS_WIRE_MAX_ENCODED (UDS_WIRE_MAX_RAW + UDS_WIRE_MAX_RAW / 254 + 2)

/* Host -> device. */
#define UDS_CMD_HELLO 0x01
#define UDS_CMD_START 0x02      /* {channel:u8, mac[6]} */
#define UDS_CMD_STOP 0x03       /* {} */
#define UDS_CMD_SET_CHANNEL 0x04 /* {channel:u8} */
#define UDS_CMD_TX_FRAME 0x06   /* {tx_flags:u8, rate500k:u8, mpdu...} */
#define UDS_CMD_SET_BEACON 0x07 /* {mpdu...}, empty clears */
#define UDS_CMD_SET_WATCH 0x08  /* {mac[6]}, all zero clears */
#define UDS_CMD_PING 0x09       /* {token:u32} */
/* The keys kept on the board (keys.h): the 3DS key the Game Boy wrapper needs (slot 0x2D) and, on firmware built from this tree after
 * the ESP-IDF 6.1 port, the four Switch keys for GB-Link Switch LDN's side (slots 0x80 to 0x83; older firmware answers SET_KEY for them
 * with ESP_ERR_NOT_SUPPORTED). Never sent back. */
#define UDS_CMD_SET_KEY 0x0A    /* {slot:u8 (0x2D, 0x80..0x83), key[16]} */
#define UDS_CMD_KEY_STATUS 0x0B /* {} for slot 0x2D, or {slot:u8} -> KEY_INFO */
#define UDS_CMD_ERASE_KEYS 0x0C /* {} */
/* The Game Boy wrapper mode (gbwrap.h). Azahar never sends these; the raw radio commands above are refused while it runs. */
#define UDS_CMD_GB_START 0x10   /* {flags:u8 (bit 0: log, bit 1: Pico), title[16] (cartridge header, 0x134), name[20] (UTF-16LE)} */
#define UDS_CMD_GB_XFER 0x11    /* {master:u8}: the cartridge clocked a transfer out -> GB_REPLY */
#define UDS_CMD_GB_STOP 0x12    /* {} */
/* Firmware 1.6 on: the cartridge behind a GB-Link Pico in Game Boy mode (GB_START flag bit 1), the board driving the clock. The
 * payload is one frame of the Pico's own serial protocol (| 47 42 | channel | length:u16 LE | payload |), so the host that stands in
 * for a Pico (mGBA) speaks exactly what a real one does. */
#define UDS_CMD_GB_PICO 0x13    /* {Pico frame}: from the Pico (data: the bytes it shifted in; status) */
#define UDS_GB_START_LOG 0x01
#define UDS_GB_START_PICO 0x02
#define UDS_GB_START_DETECT 0x04 /* 1.7 on, with PICO: the title is not used; the cartridge's first sync tells its generation */
#define UDS_GB_START_PORT 0x08   /* 1.9 on (VC-Adapter board build): the cartridge is on this board's own link port (CONFIG_UDS_LINK_PORT), clocked as PICO */
/* Nintendo DS local wireless (NiFi, nifi.h), firmware with UDS_HELLO_FEATURE_NIFI. NIFI_START starts the radio like START but in
 * NiFi mode: no beacon timer, and captured frames go out as NIFI_RX (picked by nifi_match.h) instead of RX. STOP stops it. The MAC
 * is what the hardware owns and ACKs; for a capture, a locally administered one that no console uses. */
#define UDS_CMD_NIFI_START 0x20  /* {channel:u8, flags:u8, mac[6]} */
#define UDS_NIFI_START_ALL 0x01     /* pass every frame, not only the DS's (NIFI_MATCH_ALL) */
#define UDS_NIFI_START_FCS_FAIL 0x02 /* also frames whose FCS failed (NIFI_RX flag ERROR): do DS frames arrive damaged? */
/* The board as a DS host (nifi_host.h), firmware with UDS_HELLO_FEATURE_NIFI_HOST. NIFI_HOST starts the radio as NIFI_START (the
 * capture goes on, so the host sees the clients' frames as NIFI_RX) and sends SET_BEACON's template every beacon_interval_tu at
 * 2 Mbps, short preamble (TX_FRAME at rate 4 is that too in this mode). NIFI_POLL then has the board send CMDs on its own schedule,
 * each followed by its MP ACK, and report both as NIFI_TX; interval_us 0 stops it. STOP stops everything. */
#define UDS_CMD_NIFI_HOST 0x21   /* {channel:u8, flags:u8 (NIFI_START's, and UDS_NIFI_HOST_DECOY), mac[6], beacon_interval_tu:u16} */
#define UDS_NIFI_HOST_DECOY 0x04 /* the radio hardware owns a twin of mac, so it acknowledges nothing sent to mac */
/* NIFI_HOST's further optional bytes (firmware with UDS_HELLO_FEATURE_NIFI_TSF): two reserved ones (0), then
 *   {beacon_mode:u8 (UDS_NIFI_BEACON_*)} or {beacon_mode:u8, cmd_offset_us:u16}.
 * The radio writes its own TSF counter into every beacon it sends (whatever the frame held), and a DS times its wake-ups from
 * that TSF: it expects the beacons, and the host's vblanks (the Nintendo element's vtsf), on that clock. TSF mode sends
 * SET_BEACON's template just after each multiple of its own beacon interval of that counter, as a retail host's beacons are (TSF
 * 204 us past it), with the vtsf, the DTIM count and the sequence number filled in, and reports each as NIFI_BEACON. A NIFI_CMD
 * with UDS_NIFI_ACK_AT_VBLANK then waits for cmd_offset_us (default 600) past a vblank of that counter (TSF multiples of
 * 16715 us), unless it is already within UDS_NIFI_VBLANK_WINDOW_US after that point. */
#define UDS_NIFI_BEACON_TSF 0x01          /* beacons timed and stamped on the radio's TSF counter */
#define UDS_NIFI_BEACON_COUNTER_SHIFT 1   /* bits 1-2: which of the radio's four TSF counters (0 = the station's) */
#define UDS_NIFI_VBLANK_WINDOW_US 6000
#define UDS_CMD_NIFI_POLL 0x22   /* {interval_us:u32, reply_time_us:u16, client_mask:u16, duration:u16, ack_mode:u8, ack_delay_us:u16,
                                  *  ack_count:u16, payload...}: CMD body = reply_time, client_mask, payload */
#define UDS_NIFI_ACK_NONE 0      /* no MP ACK */
#define UDS_NIFI_ACK_FIXED 1     /* the ACK ack_delay_us after the CMD's transmit-done callback */
#define UDS_NIFI_ACK_REPLY 2     /* as soon as a reply is heard, or ack_delay_us after the CMD's transmit-done without one */
#define UDS_NIFI_ACK_AT_VBLANK 0x10  /* NIFI_CMD in TSF mode: held until cmd_offset_us past a vblank of the radio's TSF */
#define UDS_NIFI_ACK_OPTIMISTIC 0x80 /* with FIXED or REPLY: the ACK reports every client heard, whether or not its reply was */
/* The host's own CMD (melonDS's), sent at once, then the board's MP ACK as NIFI_POLL's would be (its sequence number the CMD's
 * plus one). No STATUS when it is taken: NIFI_TX reports both frames; a refused one answers with STATUS. */
#define UDS_CMD_NIFI_CMD 0x23    /* {ack_mode:u8, ack_delay_us:u16, ack_count:u16, mpdu (no FCS)...} */

/* Device -> host. */
#define UDS_EVT_HELLO_ACK 0x81 /* {proto:u8, fw_major:u8, fw_minor:u8, factory_mac[6]}, 1.8 on + {features:u8} */
/* HELLO_ACK's features (1.8 on; older firmware sends 9 bytes, which means none): what this build was made with. The VC-Adapter
 * board profile has LINK_PORT, the GB-Link profile neither. */
#define UDS_HELLO_FEATURE_LINK_PORT 0x01 /* CONFIG_UDS_LINK_PORT: the console's link port on this board's GPIOs */
#define UDS_HELLO_FEATURE_PICO_UART 0x02 /* reserved, never set: 1.7's optional GB-Link on the UART, dropped in 1.8 */
#define UDS_HELLO_FEATURE_NO_SWITCH 0x04 /* 2.1 on: no Switch side (the uds line; aio images from before its GBA side), so it boots
                                          * in 3DS mode and HELLO never restarts it. Clear on the ldn and aio lines, and on every 2.0
                                          * and older image. */
#define UDS_HELLO_FEATURE_NIFI 0x08      /* NIFI_START and NIFI_RX: the DS capture (the uds line only: CONFIG_UDS_NIFI) */
#define UDS_HELLO_FEATURE_NIFI_HOST 0x10 /* NIFI_HOST, NIFI_POLL and NIFI_TX: the board as a DS host (an experiment) */
/* 0x20 is the Download Play firmware's (2.2, not released). */
#define UDS_HELLO_FEATURE_NIFI_TSF 0x40  /* NIFI_HOST's beacon_mode (TSF-timed beacons), NIFI_CMD's AT_VBLANK, NIFI_BEACON */
#define UDS_EVT_STATUS 0x82    /* {request_type:u8, result:s32 LE}, echoes the request seq */
#define UDS_EVT_RX 0x83        /* {channel:u8, rssi:s8, rx_flags:u8, mpdu...} */
#define UDS_EVT_LOG 0x84       /* {text...} */
#define UDS_EVT_STATS 0x85     /* 9 x u32 LE: see uds_stats_t in radio.h */
#define UDS_EVT_PONG 0x86      /* {token:u32} */
#define UDS_EVT_TXDONE 0x87    /* {acked:u8, length:u16 LE, first bytes of the frame sent} */
#define UDS_EVT_KEY_INFO 0x88  /* {slot:u8, present:u8} */
#define UDS_EVT_GB_STATE 0x90  /* {room:u8, session:u8 (0xFF none), wire phase:u8, generation:u8, channel:u8}, on change */
#define UDS_EVT_GB_REPLY 0x91  /* {slave:u8, wire phase:u8}, echoes the GB_XFER seq */
#define UDS_EVT_GB_STATS 0x92  /* 10 x u32 LE: beacons, frames sent, frames received, dropped (decrypt, replay, other), tx failed,
                                  units sent, units received, transfers; every 5 s */
#define UDS_EVT_GB_PICO 0x93   /* {Pico frame}: to the Pico (command: set the mode, the timing; data: the bytes to clock) */
/* A frame captured in NiFi mode (16-byte header, then the MPDU *with* its FCS):
 *   channel:u8, rssi:s8, rate:u8 (wifi_phy_rate_t: 0 1M, 1 2M, 2 5.5M, 3 11M long preamble; 5 2M, 6 5.5M, 7 11M short; 8..15 OFDM),
 *   flags:u8 (UDS_NIFI_RX_*), match:u8 (nifi_match.h's NIFI_MATCH_*), rx_state:u8 (the driver's; 0 = received cleanly),
 *   rx_timestamp:u32 LE (rx_ctrl.timestamp, us, the Wi-Fi clock), callback_us:u32 LE (esp_timer when the callback ran),
 *   sig_len:u16 LE (the length the radio reported, FCS included), mpdu... */
#define UDS_EVT_NIFI_RX 0xA0
/* A CMD or MP ACK the board sent in NIFI_POLL: {kind:u8 (1 CMD, 2 ACK), result:u8 (0 queued, else esp_wifi_80211_tx failed),
 * seq:u16, queued_us:u32, done_us:u32 (its transmit-done callback, 0 none within 20 ms), reply_us:u32 (the capture callback of the
 * first reply heard after the CMD, 0 none yet), client_fail:u16 (the ACK's bitmask)}. Times are the board's esp_timer, as NIFI_RX's
 * callback_us. */
#define UDS_EVT_NIFI_TX 0xA1
/* A beacon sent in TSF mode: {sequence:u16, counter:u8, flags:u8 (bit 0 TSF mode, bit 1 a slot skipped before it), tsf:u64 (the
 * counter just before it was handed to the radio), target:u64 (the TBTT it was meant for), esp_us:u32 (esp_timer then),
 * counters:4 x u32 (the low words of all four TSF counters then)}. 0xA2-0xA4 are the Download Play firmware's (2.2). */
#define UDS_EVT_NIFI_BEACON 0xA5
#define UDS_NIFI_TX_CMD 1
#define UDS_NIFI_TX_ACK 2
#define UDS_NIFI_RX_TRUNCATED 0x01
#define UDS_NIFI_RX_FCS 0x02        /* the last 4 bytes are the FCS (always, so far) */
#define UDS_NIFI_RX_ERROR 0x04      /* rx_state != 0: FCS failed or another receive error */
#define UDS_NIFI_RX_MISC 0x08       /* the driver delivered it as WIFI_PKT_MISC */
#define UDS_NIFI_RX_NOT_LEGACY 0x10 /* sig_mode != 0 (HT/VHT); never set on chips with 802.11ax (no sig_mode there) */

#define UDS_TX_NO_ACK 0x01
#define UDS_RX_TRUNCATED 0x01

uint32_t uds_crc32(const uint8_t *data, size_t length);

/* Encodes one frame including the trailing 0x00 delimiter. Returns the byte count, or 0 if the
 * payload or `capacity` is too small. */
size_t uds_wire_encode(uint8_t type, uint8_t seq, uint8_t flags, const uint8_t *payload,
                       size_t length, uint8_t *out, size_t capacity);

typedef struct {
    uint8_t type;
    uint8_t seq;
    uint8_t flags;
    uint16_t length;
    const uint8_t *payload; /* points into the decoder; valid until the next uds_wire_feed */
} uds_wire_frame_t;

typedef struct {
    uint8_t encoded[UDS_WIRE_MAX_ENCODED];
    uint8_t raw[UDS_WIRE_MAX_RAW];
    size_t length;
    bool overflowed;
    uint32_t bad_frames; /* corrupt frames dropped; decoding resynchronizes at the next 0x00 */
} uds_wire_decoder_t;

void uds_wire_decoder_init(uds_wire_decoder_t *decoder);
/* Feeds one received byte. Returns true when it completed a valid frame, which is then in *frame. */
bool uds_wire_feed(uds_wire_decoder_t *decoder, uint8_t byte, uds_wire_frame_t *frame);

#endif
