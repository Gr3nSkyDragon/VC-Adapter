/* Copyright 2026 Gr3nSkyDragon. Licensed under GPLv3 or any later version. */
#include "radio.h"

#include "diag.h"
#include "nifi.h"
#include "nifi_host.h"
#include "esp_log.h"

#include <stdlib.h>
#include <string.h>

#include "esp_event.h"
#include "esp_private/wifi.h"
#include "esp_idf_version.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_rom_sys.h"
#include "nvs_flash.h"
#include "uds_wire.h"

#define BEACON_INTERVAL_US 102400 /* 100 TU */
#define MAX_MPDU 2346
#define RX_HEADER 3               /* channel, rssi, flags */
/* RX (3DS) or NIFI_RX (DS, which keeps the FCS): the larger. */
#define EVENT_BYTES (NIFI_RX_HEADER + MAX_MPDU + 4)
#define NINTENDO_OUI_0 0x00
#define NINTENDO_OUI_1 0x1F
#define NINTENDO_OUI_2 0x32

/* The Wi-Fi driver refuses to transmit some management frame types (authentication, association,
 * beacons ...) through esp_wifi_80211_tx. The UDS handshake needs all of them, so the check is
 * overridden - see the -zmuldefs link option in main/CMakeLists.txt. */
int ieee80211_raw_frame_sanity_check(int32_t arg, int32_t arg2, int32_t arg3)
{
    (void)arg;
    (void)arg2;
    (void)arg3;
    return 0;
}

static uds_event_sink_t s_sink;
static uint32_t s_txdone_data_reports;
static bool s_wifi_initialized;
static bool s_running;
static bool s_nifi; /* NiFi mode (nifi.h): set only while the radio is stopped */
static uint32_t s_beacon_interval_us = BEACON_INTERVAL_US;
static wifi_phy_rate_t s_beacon_rate = WIFI_PHY_RATE_1M_L; /* the DS host mode beacons at 2 Mbps, short preamble */
static uint8_t s_channel = 1;
static uint8_t s_own_mac[6];
static uint8_t s_watch_mac[6];
static bool s_watch_set;
static uds_stats_t s_stats;

static SemaphoreHandle_t s_tx_lock;
static esp_timer_handle_t s_beacon_timer;
/* From the heap at radio_init, so that a board in GB-Link Switch LDN's mode (bridge_mode.h) does not carry them. */
static uint8_t *s_beacon; /* MAX_MPDU */
static uint8_t *s_event;  /* EVENT_BYTES: promiscuous_rx, on the Wi-Fi task only */
static size_t s_beacon_length;
static uint16_t s_beacon_sequence;
static wifi_phy_rate_t s_current_rate = (wifi_phy_rate_t)-1;

#define DS_VBLANK_US 16715 /* the DS's frame: 560190 cycles of its 33.51 MHz clock */

/* TSF mode (NIFI_HOST's beacon_mode, uds_wire.h): the radio writes its own TSF counter into every beacon it sends, so the beacons
 * go out just after that counter's TBTTs, as a retail DS host's do, and the CMDs on its vblanks. The counter is read through
 * libpp (IDF 6.1): esp_wifi_get_tsf_time answers 0 for a station that never connected, which this one is. */
#if CONFIG_IDF_TARGET_ESP32
extern uint64_t hal_get_tsf_time(int index); /* the classic ESP32's libpp has no tsf_hal; index 0 the station's */
#else
extern int tsf_hal_get_counter_value(int index, uint32_t *low, uint32_t *high);
#endif
#define TSF_WAKE_EARLY_US 600 /* the beacon timer fires this long before the TBTT, then waits on the counter itself */
#define TSF_AFTER_TBTT_US 60  /* the beacon handed to the radio this long after the TBTT: a retail host's TSF reads 204 us past it */
#define TSF_LATE_US 3000      /* later than this past the TBTT, the slot is skipped */
static bool s_tsf_beacons;
static uint8_t s_tsf_counter;
static uint16_t s_cmd_offset_us = 600;
static uint64_t s_next_tbtt;
static bool s_tsf_skipped;
/* Counts the radio's starts and stops. Each one sets the TSF counter back to about 0, so whatever was waiting for a value of the
 * old count would wait for good (the timer task did, and every later start sent no beacons until the board was rebooted). */
static volatile uint32_t s_tsf_generation;

static wifi_phy_rate_t map_rate(uint8_t rate500k)
{
    switch (rate500k) {
    case 2: return WIFI_PHY_RATE_1M_L;
    case 4: return WIFI_PHY_RATE_2M_L;
    case 11: return WIFI_PHY_RATE_5M_L;
    case 22: return WIFI_PHY_RATE_11M_L;
    case 12: return WIFI_PHY_RATE_6M;
    case 18: return WIFI_PHY_RATE_9M;
    case 24: return WIFI_PHY_RATE_12M;
    case 36: return WIFI_PHY_RATE_18M;
    case 48: return WIFI_PHY_RATE_24M;
    case 72: return WIFI_PHY_RATE_36M;
    case 96: return WIFI_PHY_RATE_48M;
    case 108: return WIFI_PHY_RATE_54M;
    default: return WIFI_PHY_RATE_1M_L;
    }
}

static void set_tx_rate(wifi_phy_rate_t rate)
{
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 1, 0)
    if (rate != s_current_rate) {
        if (esp_wifi_config_80211_tx_rate(WIFI_IF_STA, rate) == ESP_OK) s_current_rate = rate;
    }
#else
    (void)rate;
#endif
}

static bool mac_equal(const uint8_t *a, const uint8_t *b) { return memcmp(a, b, 6) == 0; }

/* True if the beacon body carries a Nintendo (00:1F:32) vendor element. */
static bool has_nintendo_element(const uint8_t *frame, size_t length)
{
    size_t offset = 24 + 12; /* management header + beacon fixed fields */
    while (offset + 2 <= length) {
        uint8_t tag = frame[offset];
        uint8_t len = frame[offset + 1];
        offset += 2;
        if (offset + len > length) return false;
        if (tag == 221 && len >= 4 && frame[offset] == NINTENDO_OUI_0 &&
            frame[offset + 1] == NINTENDO_OUI_1 && frame[offset + 2] == NINTENDO_OUI_2)
            return true;
        offset += len;
    }
    return false;
}

/* Which captured frames are worth the USB bandwidth. Azahar makes the final decision; this only
 * drops the neighbourhood's traffic. */
static bool wanted(const uint8_t *frame, size_t length, int type, int subtype)
{
    if (type == 0 && subtype == 8) return has_nintendo_element(frame, length); /* beacon */
    if (type == 0 && (subtype == 4 || subtype == 5)) return false;             /* probes */
    if (type == 1) return false;                                               /* control */
    const uint8_t *a1 = frame + 4, *a2 = frame + 10, *a3 = frame + 16;
    if (mac_equal(a1, s_own_mac) || mac_equal(a2, s_own_mac) || mac_equal(a3, s_own_mac))
        return true;
    if (s_watch_set &&
        (mac_equal(a1, s_watch_mac) || mac_equal(a2, s_watch_mac) || mac_equal(a3, s_watch_mac)))
        return true;
    return false;
}

static void promiscuous_rx(void *buffer, wifi_promiscuous_pkt_type_t type)
{
    const wifi_promiscuous_pkt_t *packet = buffer;
    if (s_nifi) {
        if (type != WIFI_PKT_CTRL) ++s_stats.rx_seen;
        const int result = nifi_capture_rx(packet, type, s_event, EVENT_BYTES, s_sink);
        if (result > 0) ++s_stats.rx_forwarded;
        else if (result == 0) ++s_stats.rx_dropped;
        return;
    }
    if (type == WIFI_PKT_CTRL) {
        /* Only ACKs pass the control filter. One addressed to us means the peer received a
         * unicast frame we sent, which says whether our transmissions are being heard. */
        if (packet->rx_ctrl.sig_len >= 10 && (packet->payload[0] & 0xFC) == 0xD4 &&
            mac_equal(packet->payload + 4, s_own_mac))
            ++s_stats.acks_rx;
        return;
    }
    if (type != WIFI_PKT_MGMT && type != WIFI_PKT_DATA) return;
    ++s_stats.rx_seen;

    /* sig_len counts the trailing 4-byte FCS; the host wants the MPDU without it. */
    size_t length = packet->rx_ctrl.sig_len;
    if (length < 4 + 24) return;
    length -= 4;
    if (length > MAX_MPDU) length = MAX_MPDU;

    const uint8_t *frame = packet->payload;
    const uint16_t frame_control = (uint16_t)frame[0] | ((uint16_t)frame[1] << 8);
    const int frame_type = (frame_control >> 2) & 3;
    const int subtype = (frame_control >> 4) & 0xF;
    if (!wanted(frame, length, frame_type, subtype)) return;

    uint8_t *event = s_event;
    event[0] = (uint8_t)packet->rx_ctrl.channel;
    event[1] = (uint8_t)(int8_t)packet->rx_ctrl.rssi;
    event[2] = 0;
    memcpy(event + RX_HEADER, frame, length);
    if (s_sink && s_sink(UDS_EVT_RX, event, RX_HEADER + length)) {
        ++s_stats.rx_forwarded;
    } else {
        ++s_stats.rx_dropped;
    }
}

static esp_err_t transmit_locked(const uint8_t *mpdu, size_t length)
{
    /* en_sys_seq = false: the sequence control field is Azahar's (or the beacon's own). */
    esp_err_t result = esp_wifi_80211_tx(WIFI_IF_STA, mpdu, (int)length, false);
    if (result == ESP_OK) ++s_stats.tx_ok; else ++s_stats.tx_failed;
    if (result == ESP_OK && length >= 10 && !(mpdu[4] & 1)) ++s_stats.tx_unicast;
    return result;
}

uint64_t radio_tsf_counter(uint8_t index)
{
#if CONFIG_IDF_TARGET_ESP32
    return index ? 0 : hal_get_tsf_time(0);
#else
    uint32_t low = 0, high = 0;
    tsf_hal_get_counter_value(index & 3, &low, &high);
    return ((uint64_t)high << 32) | low;
#endif
}

uint64_t radio_tsf(void) { return radio_tsf_counter(s_tsf_counter); }

bool radio_tsf_mode(void) { return s_running && s_tsf_beacons; }

/* Spinning on the counter: a short pause between reads, so that the driver's own reads of the latch are not crowded out. */
static bool wait_tsf(uint64_t target, uint32_t generation, int64_t limit_us)
{
    /* False when the radio was restarted or stopped meanwhile, or after `limit_us` whatever the counter says. */
    const int64_t deadline = esp_timer_get_time() + limit_us;
    for (;;) {
        if (generation != s_tsf_generation || esp_timer_get_time() > deadline) return false;
        const int64_t left = (int64_t)(target - radio_tsf());
        if (left <= 0) return true;
        if (left > 2500) vTaskDelay(1);
        else esp_rom_delay_us(10);
    }
}

void radio_wait_vblank(void)
{
    if (!radio_tsf_mode()) return;
    const uint64_t now = radio_tsf();
    const uint32_t offset = s_cmd_offset_us % DS_VBLANK_US;
    const uint32_t since = (uint32_t)((now % DS_VBLANK_US + DS_VBLANK_US - offset) % DS_VBLANK_US); /* time past the point */
    if (since < UDS_NIFI_VBLANK_WINDOW_US) return;
    wait_tsf(now + (DS_VBLANK_US - since), s_tsf_generation, 2 * DS_VBLANK_US);
}

/* The template's Nintendo element vtsf (its last vblank, in 64 us units) and its TIM's DTIM count, for a beacon stamped `tsf`
 * and meant for TBTT number `slot`. */
static void patch_ds_beacon(uint64_t tsf, uint64_t slot)
{
    size_t offset = 24 + 12;
    while (offset + 2 <= s_beacon_length) {
        const uint8_t tag = s_beacon[offset], length = s_beacon[offset + 1];
        if (offset + 2 + length > s_beacon_length) break;
        uint8_t *element = s_beacon + offset + 2;
        if (tag == 5 && length >= 2 && element[1]) { /* TIM: count, period, ... */
            element[0] = (uint8_t)(element[1] - 1 - slot % element[1]);
        } else if (tag == 0xDD && length >= 8 && element[0] == 0x00 && element[1] == 0x09 && element[2] == 0xBF &&
                   element[3] == 0x00) {
            const uint16_t vtsf = (uint16_t)((tsf - tsf % DS_VBLANK_US) >> 6);
            element[6] = (uint8_t)vtsf;
            element[7] = (uint8_t)(vtsf >> 8);
        }
        offset += 2 + length;
    }
}

static void schedule_tsf_beacon(void)
{
    int64_t delay = (int64_t)(s_next_tbtt - TSF_WAKE_EARLY_US) - (int64_t)radio_tsf();
    if (delay < 50) delay = 50;
    if (delay > 2 * (int64_t)s_beacon_interval_us) delay = s_beacon_interval_us; /* the tick finds its place again */
    esp_timer_stop(s_beacon_timer); /* one timer: a start while it runs is refused */
    esp_timer_start_once(s_beacon_timer, (uint64_t)delay);
}

static void put_le(uint8_t *p, uint64_t v, int bytes)
{
    for (int i = 0; i < bytes; ++i) p[i] = (uint8_t)(v >> (8 * i));
}

/* TSF mode's beacon: just after the counter's next TBTT, then the timer set for the one after. */
static void tsf_beacon_tick(void)
{
    const uint32_t generation = s_tsf_generation;
    const uint64_t interval = s_beacon_interval_us;
    uint64_t now = radio_tsf();
    const uint64_t tbtt = s_next_tbtt;
    if (!s_running) return;
    /* Fell behind (a stall), or the counter went back: the next TBTT. */
    if (now > tbtt + TSF_LATE_US || tbtt > now + interval) {
        s_next_tbtt = now - now % interval + interval;
        s_tsf_skipped = true;
        schedule_tsf_beacon();
        return;
    }
    const bool reached = wait_tsf(tbtt + TSF_AFTER_TBTT_US, generation, 20000);
    bool locked = false;
    const int64_t deadline = esp_timer_get_time() + TSF_LATE_US;
    while (reached && generation == s_tsf_generation && !(locked = xSemaphoreTake(s_tx_lock, 0) == pdTRUE) &&
           esp_timer_get_time() < deadline)
        esp_rom_delay_us(20);
    if (locked) {
        /* The same start, interval and TBTT as when this tick began: else its moment is not a TBTT any more. */
        if (s_running && s_beacon_length >= 36 && generation == s_tsf_generation && tbtt == s_next_tbtt) {
            now = radio_tsf();
            const uint64_t slot = s_next_tbtt / interval;
            patch_ds_beacon(now, slot);
            put_le(s_beacon + 24, now, 8); /* the radio writes its own; this is in case it does not */
            const uint16_t sequence = s_beacon_sequence++;
            const uint16_t sequence_control = (uint16_t)((sequence & 0x0FFF) << 4);
            s_beacon[22] = (uint8_t)sequence_control;
            s_beacon[23] = (uint8_t)(sequence_control >> 8);
            set_tx_rate(s_beacon_rate);
            const int64_t esp_us = esp_timer_get_time();
            if (transmit_locked(s_beacon, s_beacon_length) == ESP_OK) ++s_stats.beacons_sent;
            uint8_t event[2 + 1 + 1 + 8 + 8 + 4 + 16];
            put_le(event, sequence & 0x0FFF, 2);
            event[2] = s_tsf_counter;
            event[3] = (uint8_t)(1 | (s_tsf_skipped ? 2 : 0));
            put_le(event + 4, now, 8);
            put_le(event + 12, s_next_tbtt, 8);
            put_le(event + 20, (uint64_t)esp_us, 4);
            for (int i = 0; i < 4; ++i) put_le(event + 24 + 4 * i, radio_tsf_counter((uint8_t)i), 4);
            s_tsf_skipped = false;
            if (s_sink) s_sink(UDS_EVT_NIFI_BEACON, event, sizeof(event));
        }
        xSemaphoreGive(s_tx_lock);
    } else {
        s_tsf_skipped = true;
    }
    /* Restarted, or its interval changed, meanwhile: whoever did that set the next one. */
    if (generation != s_tsf_generation || tbtt != s_next_tbtt) return;
    s_next_tbtt += interval;
    if (s_running && s_tsf_beacons) schedule_tsf_beacon();
}

static void beacon_tick(void *unused)
{
    (void)unused;
    if (s_tsf_beacons) {
        tsf_beacon_tick();
        return;
    }
    if (xSemaphoreTake(s_tx_lock, 0) != pdTRUE) return; /* a frame is going out; next tick */
    if (s_running && s_beacon_length >= 36) {
        const uint64_t timestamp = (uint64_t)esp_timer_get_time();
        for (int i = 0; i < 8; ++i) s_beacon[24 + i] = (uint8_t)(timestamp >> (8 * i));
        const uint16_t sequence_control = (uint16_t)((s_beacon_sequence++ & 0x0FFF) << 4);
        s_beacon[22] = (uint8_t)sequence_control;
        s_beacon[23] = (uint8_t)(sequence_control >> 8);
        set_tx_rate(s_beacon_rate);
        if (transmit_locked(s_beacon, s_beacon_length) == ESP_OK) ++s_stats.beacons_sent;
    }
    xSemaphoreGive(s_tx_lock);
}

/* Reports what the radio did with each unicast frame we sent: whether the peer ACKed it, and the
 * first bytes as actually handed to the hardware. Management frames always; data frames only for
 * the first few (the join handshake), so game traffic does not flood the link. */
#define TXDONE_BYTES 48
static void tx_done(uint8_t ifidx, uint8_t *data, uint16_t *length, bool success)
{
    if (ifidx != WIFI_IF_STA || !s_sink || !data || !length || *length < 24) return;
    if (s_nifi) {
        nifi_host_tx_done(data, *length, esp_timer_get_time()); /* the DS host mode's CMDs and ACKs */
        /* The DS host mode's unicast management frames (authentication and association responses) are reported below as in
         * 3DS mode: whether the DS acknowledged them says whether a join failed on the air. Its data frames are not. */
        if ((data[4] & 1) || ((data[0] >> 2) & 3) != 0) return;
    }
    const uint8_t frame_type = (data[0] >> 2) & 3;
    if (data[4] & 1) return; /* group addressed: no ACK to report */
    if (frame_type == 2 && s_txdone_data_reports >= 30) return;
    if (frame_type == 2) ++s_txdone_data_reports;
    else if (frame_type != 0) return;
    uint8_t event[3 + TXDONE_BYTES];
    const size_t copy = *length < TXDONE_BYTES ? *length : TXDONE_BYTES;
    event[0] = success ? 1 : 0;
    event[1] = (uint8_t)*length;
    event[2] = (uint8_t)(*length >> 8);
    memcpy(event + 3, data, copy);
    s_sink(UDS_EVT_TXDONE, event, 3 + copy);
}

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
/* esp_wifi_80211_tx's own completion callback. tx_done above (esp_wifi_set_tx_done_cb) is not called for group-addressed frames,
 * which the DS host mode's CMDs and ACKs are: its first run saw none, so each ACK waited out the 5 ms wait for one. */
static void raw_tx_done(const esp_80211_tx_info_t *info)
{
    if (s_nifi && info && info->data) nifi_host_tx_done(info->data, 24 + (size_t)info->data_len, esp_timer_get_time());
}
#endif

esp_err_t radio_init(uds_event_sink_t sink)
{
    s_sink = sink;
    s_tx_lock = xSemaphoreCreateMutex();
    s_beacon = malloc(MAX_MPDU);
    s_event = malloc(EVENT_BYTES);
    if (!s_tx_lock || !s_beacon || !s_event) return ESP_ERR_NO_MEM;
    const esp_timer_create_args_t timer_args = {.callback = beacon_tick, .name = "beacon"};
    esp_err_t result = esp_timer_create(&timer_args, &s_beacon_timer);
    if (result != ESP_OK) return result;
    return nifi_host_init(sink);
}

static esp_err_t init_wifi_once(void)
{
    if (s_wifi_initialized) return ESP_OK;
    esp_err_t result = nvs_flash_init();
    if (result == ESP_ERR_NVS_NO_FREE_PAGES || result == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        result = nvs_flash_init();
    }
    if (result != ESP_OK) {
        ESP_LOGE("radio", "nvs_flash_init failed: %s", esp_err_to_name(result));
        return result;
    }
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_netif_init());
    result = esp_event_loop_create_default();
    if (result != ESP_OK && result != ESP_ERR_INVALID_STATE) {
        diag_report("after the failed esp_event_loop_create_default");
        return result;
    }
    wifi_init_config_t config = WIFI_INIT_CONFIG_DEFAULT();
    /* Raw capture and injection: this side's own buffer counts, and no aggregation. The sdkconfig keeps what GB-Link Switch LDN's
     * side is built and tested with; these numbers are this side's only, per chip (Kconfig.projbuild): 16/64/64 on the S3 (measured)
     * and the C6, 4/16/16 on the classic ESP32 and the C3 (upstream's numbers for those chips, not yet measured with a 3DS). */
    config.static_rx_buf_num = CONFIG_UDS_WIFI_STATIC_RX_BUFFERS;
    config.dynamic_rx_buf_num = CONFIG_UDS_WIFI_DYNAMIC_RX_BUFFERS;
    config.dynamic_tx_buf_num = CONFIG_UDS_WIFI_DYNAMIC_TX_BUFFERS;
    config.ampdu_rx_enable = 0;
    config.ampdu_tx_enable = 0;
    diag_report("before esp_wifi_init");
    if ((result = esp_wifi_init(&config)) != ESP_OK) {
        ESP_LOGE("radio", "esp_wifi_init (static rx %d, dynamic rx %d, dynamic tx %d) failed: %s", config.static_rx_buf_num,
                 config.dynamic_rx_buf_num, config.dynamic_tx_buf_num, esp_err_to_name(result));
        diag_report("after the failed esp_wifi_init");
        return result;
    }
    diag_report("after esp_wifi_init");
    if ((result = esp_wifi_set_storage(WIFI_STORAGE_RAM)) != ESP_OK) {
        ESP_LOGE("radio", "esp_wifi_set_storage failed: %s", esp_err_to_name(result));
        return result;
    }
    if ((result = esp_wifi_set_mode(WIFI_MODE_STA)) != ESP_OK) {
        ESP_LOGE("radio", "esp_wifi_set_mode failed: %s", esp_err_to_name(result));
        return result;
    }
    /* 802.11b/g only: the 3DS speaks nothing newer, and it keeps ACK rates plain. */
    if ((result = esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G)) !=
        ESP_OK) {
        ESP_LOGE("radio", "esp_wifi_set_protocol failed: %s", esp_err_to_name(result));
        return result;
    }
    s_wifi_initialized = true;
    return ESP_OK;
}

static esp_err_t start(uint8_t channel, const uint8_t mac[6], bool decoy_hw_mac, bool nifi, uint8_t nifi_flags,
                       uint32_t beacon_interval_us)
{
    if (channel < 1 || channel > 13) return ESP_ERR_INVALID_ARG;
    if (mac[0] & 1) return ESP_ERR_INVALID_ARG; /* the hardware needs an individual address */
    esp_err_t result = init_wifi_once();
    if (result != ESP_OK) return result;

    xSemaphoreTake(s_tx_lock, portMAX_DELAY);
    ++s_tsf_generation;
    esp_timer_stop(s_beacon_timer);
    if (s_running) {
        esp_wifi_set_promiscuous(false);
        esp_wifi_stop();
        s_running = false;
    }
    nifi_host_stop();
    memcpy(s_own_mac, mac, 6);
    s_nifi = nifi;
    if (nifi) nifi_capture_reset(mac, nifi_flags);
    memset(&s_stats, 0, sizeof(s_stats));
    s_txdone_data_reports = 0;
    s_current_rate = (wifi_phy_rate_t)-1;

    /* The MAC can only change while the interface is stopped. This is what makes the hardware
     * acknowledge unicast frames sent to the emulated 3DS. */
    uint8_t hw_mac[6];
    memcpy(hw_mac, mac, 6);
    if (decoy_hw_mac) hw_mac[0] ^= 0x02; /* locally administered twin: still an individual address */
    if ((result = esp_wifi_set_mac(WIFI_IF_STA, hw_mac)) == ESP_OK &&
        (result = esp_wifi_start()) == ESP_OK) {
#if CONFIG_BRIDGE_WIFI_MAX_TX_POWER
        /* The Switch side's cap (ldn/Kconfig.projbuild; set on the C3, whose boards can garble frames at full power), which the
         * driver forgets on every esp_wifi_start. 0 elsewhere: the chip's own maximum, as before. */
        esp_wifi_set_max_tx_power(CONFIG_BRIDGE_WIFI_MAX_TX_POWER);
#endif
        esp_wifi_set_ps(WIFI_PS_NONE);
        esp_wifi_set_tx_done_cb(tx_done);
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
        esp_wifi_register_80211_tx_cb(raw_tx_done);
#endif
        /* NiFi mode adds MISC (in case the DS's CF-Poll / CF-Ack data subtypes come up as that) and, on request, frames with a
         * failed FCS. */
        uint32_t mask = WIFI_PROMIS_FILTER_MASK_MGMT | WIFI_PROMIS_FILTER_MASK_DATA | WIFI_PROMIS_FILTER_MASK_CTRL;
        if (nifi) mask |= WIFI_PROMIS_FILTER_MASK_MISC;
        if (nifi && (nifi_flags & UDS_NIFI_START_FCS_FAIL)) mask |= WIFI_PROMIS_FILTER_MASK_FCSFAIL;
        const wifi_promiscuous_filter_t filter = {.filter_mask = mask};
        esp_wifi_set_promiscuous_filter(&filter);
        const wifi_promiscuous_filter_t control = {.filter_mask = WIFI_PROMIS_CTRL_FILTER_MASK_ACK};
        esp_wifi_set_promiscuous_ctrl_filter(&control);
        esp_wifi_set_promiscuous_rx_cb(promiscuous_rx);
        if ((result = esp_wifi_set_promiscuous(true)) == ESP_OK &&
            (result = esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE)) == ESP_OK) {
            s_channel = channel;
            s_running = true;
            set_tx_rate(WIFI_PHY_RATE_1M_L);
            esp_timer_stop(s_beacon_timer);
            /* NiFi capture: no beacons. The DS host mode (beacon_interval_us set): the DS's interval, 2 Mbps short preamble. */
            s_beacon_interval_us = beacon_interval_us ? beacon_interval_us : BEACON_INTERVAL_US;
            s_beacon_rate = nifi ? WIFI_PHY_RATE_2M_S : WIFI_PHY_RATE_1M_L;
            if (s_tsf_beacons) {
                /* The counter has to be running: else esp_timer's beacons, as without TSF mode. */
                const uint64_t first = radio_tsf();
                esp_rom_delay_us(2000);
                const uint64_t second = radio_tsf();
                ESP_LOGI("radio", "TSF beacons: counter %u read %llu then %llu (2 ms later)", s_tsf_counter,
                         (unsigned long long)first, (unsigned long long)second);
                if (second <= first || second - first > 10000) {
                    ESP_LOGE("radio", "TSF beacons: counter %u is not running; esp_timer beacons instead", s_tsf_counter);
                    s_tsf_beacons = false;
                }
            }
            if (s_tsf_beacons) {
                const uint64_t now = radio_tsf();
                ++s_tsf_generation; /* the counter was set back by the start */
                s_next_tbtt = now - now % s_beacon_interval_us + s_beacon_interval_us;
                s_tsf_skipped = false;
                schedule_tsf_beacon();
            } else if (!nifi || beacon_interval_us) {
                esp_timer_start_periodic(s_beacon_timer, s_beacon_interval_us);
            }
        }
    }
    xSemaphoreGive(s_tx_lock);
    if (result != ESP_OK) {
        ESP_LOGE("radio", "radio_start (set_mac, start, promiscuous or channel) failed: %s", esp_err_to_name(result));
        diag_report("after the failed radio_start");
    }
    return result;
}

esp_err_t radio_start(uint8_t channel, const uint8_t mac[6], bool decoy_hw_mac)
{
    s_tsf_beacons = false;
    return start(channel, mac, decoy_hw_mac, false, 0, 0);
}

esp_err_t radio_start_nifi(uint8_t channel, const uint8_t mac[6], uint8_t flags)
{
    s_tsf_beacons = false;
    return start(channel, mac, false, true, flags, 0);
}

esp_err_t radio_start_nifi_host(uint8_t channel, const uint8_t mac[6], uint8_t flags, uint16_t beacon_interval_tu, uint8_t beacon_mode,
                                uint16_t cmd_offset_us)
{
    if (!beacon_interval_tu) return ESP_ERR_INVALID_ARG;
    s_tsf_beacons = (beacon_mode & UDS_NIFI_BEACON_TSF) != 0;
    s_tsf_counter = (uint8_t)((beacon_mode >> UDS_NIFI_BEACON_COUNTER_SHIFT) & 3);
    s_cmd_offset_us = cmd_offset_us ? cmd_offset_us : 600;
    return start(channel, mac, (flags & UDS_NIFI_HOST_DECOY) != 0, true, flags, (uint32_t)beacon_interval_tu * 1024);
}

esp_err_t radio_stop(void)
{
    nifi_host_stop();
    xSemaphoreTake(s_tx_lock, portMAX_DELAY);
    ++s_tsf_generation;
    esp_timer_stop(s_beacon_timer);
    s_beacon_length = 0;
    if (s_running) {
        esp_wifi_set_promiscuous(false);
        esp_wifi_stop();
        s_running = false;
    }
    xSemaphoreGive(s_tx_lock);
    return ESP_OK;
}

esp_err_t radio_set_channel(uint8_t channel)
{
    if (!s_running) return ESP_ERR_INVALID_STATE;
    if (channel < 1 || channel > 13) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_tx_lock, portMAX_DELAY);
    esp_err_t result = esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE);
    if (result == ESP_OK) s_channel = channel;
    xSemaphoreGive(s_tx_lock);
    return result;
}

esp_err_t radio_tx(const uint8_t *mpdu, size_t length, uint8_t rate500k)
{
    if (!s_running) return ESP_ERR_INVALID_STATE;
    if (length < 10 || length > MAX_MPDU) return ESP_ERR_INVALID_SIZE;
    xSemaphoreTake(s_tx_lock, portMAX_DELAY);
    /* NiFi mode: 2 Mbps is the DS's, with the short preamble. */
    set_tx_rate(s_nifi && rate500k == 4 ? WIFI_PHY_RATE_2M_S : rate500k ? map_rate(rate500k) : WIFI_PHY_RATE_1M_L);
    esp_err_t result = transmit_locked(mpdu, length);
    xSemaphoreGive(s_tx_lock);
    return result;
}

esp_err_t radio_tx_nifi(const uint8_t *mpdu, size_t length)
{
    if (!s_running || !s_nifi) return ESP_ERR_INVALID_STATE;
    if (length < 10 || length > MAX_MPDU) return ESP_ERR_INVALID_SIZE;
    xSemaphoreTake(s_tx_lock, portMAX_DELAY);
    set_tx_rate(WIFI_PHY_RATE_2M_S);
    esp_err_t result = transmit_locked(mpdu, length);
    xSemaphoreGive(s_tx_lock);
    return result;
}

void radio_own_mac(uint8_t out[6]) { memcpy(out, s_own_mac, 6); }

esp_err_t radio_set_beacon(const uint8_t *mpdu, size_t length)
{
    if (length > MAX_MPDU || (length != 0 && length < 36)) return ESP_ERR_INVALID_SIZE;
    xSemaphoreTake(s_tx_lock, portMAX_DELAY);
    if (length) memcpy(s_beacon, mpdu, length);
    s_beacon_length = length;
    /* TSF mode follows the template's own interval: a Gen 5 game picks a new one each time it starts hosting, and restarting the
     * radio for that would set the clock a DS follows back to 0. */
    if (length && s_running && s_tsf_beacons) {
        const uint32_t interval = (uint32_t)(mpdu[32] | (mpdu[33] << 8)) * 1024;
        if (interval && interval != s_beacon_interval_us) {
            s_beacon_interval_us = interval;
            const uint64_t now = radio_tsf();
            s_next_tbtt = now - now % interval + interval;
            schedule_tsf_beacon();
        }
    }
    xSemaphoreGive(s_tx_lock);
    return ESP_OK;
}

void radio_set_watch(const uint8_t mac[6])
{
    static const uint8_t zero[6] = {0};
    s_watch_set = !mac_equal(mac, zero);
    memcpy(s_watch_mac, mac, 6);
}

void radio_get_stats(uds_stats_t *stats) { *stats = s_stats; }
void radio_note_usb_dropped(void) { ++s_stats.usb_dropped; }
bool radio_running(void) { return s_running; }
uint8_t radio_channel(void) { return s_channel; }
