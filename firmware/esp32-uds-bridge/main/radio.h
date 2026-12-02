/* Copyright 2026 Gr3nSkyDragon. Licensed under GPLv3 or any later version.
 *
 * The 802.11 side: a station interface that is never connected, started with the MAC of the
 * emulated 3DS so the hardware acknowledges unicast frames addressed to it, plus promiscuous
 * capture and raw injection. Everything above the MPDU (CCMP, the UDS handshake) is Azahar's job.
 */
#ifndef UDS_RADIO_H
#define UDS_RADIO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

typedef struct {
    uint32_t rx_seen;      /* frames the radio delivered to the capture callback */
    uint32_t rx_forwarded; /* frames queued for the host */
    uint32_t rx_dropped;   /* frames that passed the filter but did not fit the queue */
    uint32_t tx_ok;
    uint32_t tx_failed;
    uint32_t beacons_sent;
    uint32_t usb_dropped;
    uint32_t tx_unicast;   /* unicast frames sent (each expects a link-layer ACK) */
    uint32_t acks_rx;      /* link-layer ACKs heard that were addressed to our MAC */
} uds_stats_t;

/* Called from the Wi-Fi task with a device-to-host event (UDS_EVT_RX, UDS_EVT_TXDONE): it must
 * only queue. */
typedef bool (*uds_event_sink_t)(uint8_t type, const uint8_t *payload, size_t length);

esp_err_t radio_init(uds_event_sink_t sink);
/* `mac` is the emulated 3DS address. With `decoy_hw_mac` the radio hardware owns a different
 * address instead, so frames sent to `mac` are treated as sniffed traffic (experiment: the
 * hardware then does not acknowledge them). */
esp_err_t radio_start(uint8_t channel, const uint8_t mac[6], bool decoy_hw_mac);
/* NiFi mode (nifi.h): no beacon timer, captured frames go to the sink as UDS_EVT_NIFI_RX. `flags`: UDS_NIFI_START_*. */
esp_err_t radio_start_nifi(uint8_t channel, const uint8_t mac[6], uint8_t flags);
/* The DS host mode (nifi_host.h): NiFi mode, plus SET_BEACON's template every beacon_interval_tu. `flags`: UDS_NIFI_START_* and
 * UDS_NIFI_HOST_DECOY. */
esp_err_t radio_start_nifi_host(uint8_t channel, const uint8_t mac[6], uint8_t flags, uint16_t beacon_interval_tu, uint8_t beacon_mode,
                                uint16_t cmd_offset_us);
/* TSF mode (uds_wire.h, NIFI_HOST's beacon_mode): the radio's TSF counter (the chosen one, or `index`), whether TSF mode is on,
 * and a wait until the CMD point of its next vblank (at once when already within the window after it; nothing outside TSF
 * mode). */
uint64_t radio_tsf(void);
uint64_t radio_tsf_counter(uint8_t index);
bool radio_tsf_mode(void);
void radio_wait_vblank(void);
/* NiFi mode: one frame at 2 Mbps, short preamble. */
esp_err_t radio_tx_nifi(const uint8_t *mpdu, size_t length);
/* The MAC the radio was started with (the board's own, or the DS host's). */
void radio_own_mac(uint8_t out[6]);
esp_err_t radio_stop(void);
esp_err_t radio_set_channel(uint8_t channel);
/* rate500k: 0 = the default (1 Mbit/s), otherwise the rate in 500 kbit/s units (22 = 11 Mbit/s). */
esp_err_t radio_tx(const uint8_t *mpdu, size_t length, uint8_t rate500k);
/* Installs the periodic beacon template (an empty one clears it). */
esp_err_t radio_set_beacon(const uint8_t *mpdu, size_t length);
void radio_set_watch(const uint8_t mac[6]);
void radio_get_stats(uds_stats_t *stats);
void radio_note_usb_dropped(void);
/* For the screen: started (by the host or the wrapper) and on which channel. */
bool radio_running(void);
uint8_t radio_channel(void);

#endif
