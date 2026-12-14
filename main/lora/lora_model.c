/**
 * @file lora_model.c
 * @brief ESP32-S3 LoRa Receiver, Frame Processing & TX Queue Engine using Seeed HAL.
 */

#include "esp_attr.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "lora_model.h"
#include "radio.h"
#include <stdint.h>
#include <sys/time.h>
#include <time.h>
#include "sntp_service.h"
#include "sx126x-board.h"
#include "debug_log.h"
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <math.h>
#include "rp2040.h"
#include "mbedtls/aes.h"
#include "mbedtls/cmac.h"
#include "esp_mac.h"
#include "alarm/alarm_evaluator.h"
#include "gui_header.h"

static const char *TAG = "lora_model";
static int16_t s_last_noise_floor = -100;
bool s_time_synced_via_ntp = false;

static lora_global_config_t g_rf_cfg;
/* In PSRAM (20 KB): task context only, keeps internal DRAM for Wi-Fi/lwIP */
EXT_RAM_BSS_ATTR static lora_device_config_t g_devices[MAX_LORA_DEVICES];
static uint8_t              g_device_count = 0;
static bool                 g_radio_active = false;

/* ── Device-config staging (0x3F fragment reassembly) ───────────────────────
 * Streamed device fragments land in s_cfg_staging and are committed into the live g_devices
 * only once every fragment of every announced device has arrived intact. A truncated, aborted
 * or wire-/size-mismatched stream therefore leaves the live device list untouched instead of
 * clearing it. Staged in PSRAM like g_devices. See lora_model_commit_staged_devices(). */
EXT_RAM_BSS_ATTR static lora_device_config_t s_cfg_staging[MAX_LORA_DEVICES];
static uint16_t             s_cfg_staging_bytes[MAX_LORA_DEVICES]; /* highest byte offset filled, per device */
static uint8_t              s_cfg_staging_expected = 0;            /* device count announced by the 0x35 packet */
static bool                 s_cfg_staging_active   = false;        /* a device stream is currently in progress */
static bool                 s_cfg_staging_abort    = false;        /* a fragment was rejected: keep the live set */
/* Radio (re)configuration requested by the UART task (0x35), applied by the LoRa task:
 * the SX1262 init takes ~250 ms (reset, calibration, TCXO start-up) and must neither block
 * UART reception nor touch the radio from a second task */
static volatile bool        s_rf_apply_pending = false;

static lora_dup_entry_t     s_dup_cache[DUP_CACHE_SIZE];
static uint8_t              s_dup_idx = 0;


/* ── Device & Peer Runtime Tracking Tables ──────────────────────────────── */

static lora_device_status_t s_device_status[MAX_LORA_DEVICES];

/* ── Mesh NEIGHBOUR table (who hears which sensor, how well) ────────────────
 * Keyed by (src_node, dev_addr). src_node == lora_model_own_node_id() are this node's own direct
 * receptions (fed into the outgoing NEIGHBOUR beacon); other ids come from received beacons. */
static lora_neighbour_t s_neighbour_table[MAX_LORA_NEIGHBOURS];
static size_t           s_neighbour_count = 0;

/* ── UNKNOWN sender ring (senders we cannot decode: discovery / commissioning aid) ──────────────
 * Newest on top: s_unknown[s_unknown_head] is the most recent; older entries scroll out. */
static lora_unknown_rx_t s_unknown_table[MAX_LORA_UNKNOWN_RX];
static size_t            s_unknown_count = 0;   /* number of valid entries (<= MAX_LORA_UNKNOWN_RX) */
static size_t            s_unknown_head  = 0;   /* index of the newest entry */

uint16_t lora_model_own_node_id(void);  /* forward (defined with the v2 helpers below) */

/**
 * @brief Record or refresh a (node, sensor) observation in the mesh neighbour table.
 */
static void record_neighbour(uint16_t src_node, uint32_t dev_addr, int16_t rssi, int8_t snr) {
    uint32_t now_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    uint32_t now_utc = (uint32_t)time(NULL);

    for (size_t i = 0; i < s_neighbour_count; i++) {
        if (s_neighbour_table[i].valid &&
            s_neighbour_table[i].src_node == src_node &&
            s_neighbour_table[i].dev_addr == dev_addr) {
            s_neighbour_table[i].last_seen_ms = now_ms;
            s_neighbour_table[i].last_seen_ts = now_utc;
            s_neighbour_table[i].last_rssi = rssi;
            s_neighbour_table[i].last_snr = snr;
            s_neighbour_table[i].packet_count++;
            return;
        }
    }

    size_t idx;
    if (s_neighbour_count < MAX_LORA_NEIGHBOURS) {
        idx = s_neighbour_count++;
    } else {
        /* Table full: evict the least recently seen entry */
        idx = 0;
        for (size_t i = 1; i < MAX_LORA_NEIGHBOURS; i++) {
            if (s_neighbour_table[i].last_seen_ms < s_neighbour_table[idx].last_seen_ms) idx = i;
        }
    }
    s_neighbour_table[idx].src_node = src_node;
    s_neighbour_table[idx].dev_addr = dev_addr;
    s_neighbour_table[idx].last_seen_ms = now_ms;
    s_neighbour_table[idx].last_seen_ts = now_utc;
    s_neighbour_table[idx].last_rssi = rssi;
    s_neighbour_table[idx].last_snr = snr;
    s_neighbour_table[idx].packet_count = 1;
    s_neighbour_table[idx].valid = true;
}

/**
 * @brief Record or refresh an undecodable sender in the UNKNOWN ring (newest on top).
 */
static void record_unknown(uint32_t dev_addr, bool has_dev_addr, int16_t rssi, int8_t snr,
                           lora_unknown_reason_t reason) {
    uint32_t now_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    uint32_t now_utc = (uint32_t)time(NULL);

    /* Refresh an existing entry for the same DevAddr (keeps the ring compact for repeat senders) */
    if (has_dev_addr) {
        for (size_t i = 0; i < s_unknown_count; i++) {
            if (s_unknown_table[i].valid && s_unknown_table[i].has_dev_addr &&
                s_unknown_table[i].dev_addr == dev_addr) {
                s_unknown_table[i].last_seen_ms = now_ms;
                s_unknown_table[i].last_seen_ts = now_utc;
                s_unknown_table[i].last_rssi = rssi;
                s_unknown_table[i].last_snr = snr;
                s_unknown_table[i].reason = (uint8_t)reason;
                s_unknown_table[i].count++;
                s_unknown_head = i;   /* bump to newest */
                return;
            }
        }
    }

    /* New entry: advance the head (ring), newest on top */
    s_unknown_head = (s_unknown_count == 0) ? 0 : (s_unknown_head + 1) % MAX_LORA_UNKNOWN_RX;
    lora_unknown_rx_t *e = &s_unknown_table[s_unknown_head];
    e->dev_addr = dev_addr;
    e->has_dev_addr = has_dev_addr;
    e->last_seen_ms = now_ms;
    e->last_seen_ts = now_utc;
    e->last_rssi = rssi;
    e->last_snr = snr;
    e->count = 1;
    e->reason = (uint8_t)reason;
    e->valid = true;
    if (s_unknown_count < MAX_LORA_UNKNOWN_RX) s_unknown_count++;
}

/* ── Anti-Looping Duplicate Cache Helpers ───────────────────────────────── */

static bool is_duplicate_frame(uint32_t dev_addr, uint16_t fcnt) {
    for (uint8_t i = 0; i < DUP_CACHE_SIZE; i++) {
        if (s_dup_cache[i].dev_addr == dev_addr && s_dup_cache[i].fcnt == fcnt) {
            return true;
        }
    }
    return false;
}

static void add_duplicate_frame(uint32_t dev_addr, uint16_t fcnt) {
    s_dup_cache[s_dup_idx].dev_addr = dev_addr;
    s_dup_cache[s_dup_idx].fcnt = fcnt;
    s_dup_idx = (s_dup_idx + 1) % DUP_CACHE_SIZE;
}

/* ── TX Queue & Radio State ─────────────────────────────────────────────── */

static lora_tx_frame_t g_tx_queue[MAX_TX_QUEUE_SIZE];
static bool            g_tx_in_progress = false;
static uint32_t        s_tx_start_ms = 0;        /* start of the running transmission */
static uint32_t        s_radio_recover_count = 0; /* TX / RX watchdog recoveries since boot */
/* Time broadcast requested by another task (SNTP); 0 = none. Consumed by the LoRa task, which owns
 * the TX queue and the SX1262. */
static volatile uint32_t s_pending_time_bcast_utc = 0;
/* Monotonic ms of the last time any UTC was put on, or heard from, the mesh (retransmit or TIME).
 * Used to suppress a standalone TIME broadcast while the mesh already carries UTC (§3.2 stage 5). */
static uint32_t s_last_mesh_utc_ms = 0;

/* ── Time provenance / quality (see lora_model.h) ───────────────────────────
 * s_time_synced_via_ntp (declared above) stays == (tier == NTP) for the SNTP-service helpers. */
static lora_time_tier_t s_time_tier    = TIME_TIER_NONE;
static uint8_t          s_time_hop     = 0xFF;  /* hops from the NTP origin; 0 = we are the origin */
static uint32_t         s_time_ntp_ref = 0;     /* UTC at which the chain's origin last synced to NTP */
/* A peer retransmitted with no time (UTC=0): if we hold adoptable time, offer a prompt standalone
 * TIME at this monotonic-ms instead of waiting out the ~1 h fallback (fixes the fresh-node case). */
static uint32_t         s_time_help_due_ms = 0;

#define TIME_ADOPT_MARGIN_S   60u            /* only switch NTP origin if it is fresher by this much */
#define TIME_NTP_RECENT_S     (6u * 3600u)   /* our own NTP counts as "fresh" for this long (n hours) */

static void time_quality_set(lora_time_tier_t tier, uint8_t hop, uint32_t ntp_ref) {
    s_time_tier = tier;
    s_time_hop  = hop;
    s_time_ntp_ref = ntp_ref;
    s_time_synced_via_ntp = (tier == TIME_TIER_NTP);   /* keep the legacy flag coherent */
}

void lora_time_mark_ntp(uint32_t ntp_ref_utc)   { time_quality_set(TIME_TIER_NTP, 0, ntp_ref_utc); }
void lora_time_mark_estimated(void)             { time_quality_set(TIME_TIER_ESTIMATED, 0xFF, 0); }
lora_time_tier_t lora_time_tier_get(void)       { return s_time_tier; }

/* Should we adopt an incoming standalone-TIME of this quality over our current time? */
static bool time_should_adopt(lora_time_tier_t in_tier, uint8_t in_hop, uint32_t in_ntp_ref) {
    if (in_tier < TIME_TIER_MESH) return false;         /* never adopt ESTIMATED/NONE (worst case 2) */
    switch (s_time_tier) {
        case TIME_TIER_NONE:
        case TIME_TIER_ESTIMATED:
            return true;                                /* anything rooted in NTP beats none/guess */
        case TIME_TIER_MESH:
            if (in_tier == TIME_TIER_NTP) return true;  /* a direct NTP source beats relayed */
            if (in_ntp_ref > s_time_ntp_ref + TIME_ADOPT_MARGIN_S) return true;      /* fresher origin */
            if (in_ntp_ref + TIME_ADOPT_MARGIN_S >= s_time_ntp_ref &&
                (uint16_t)in_hop + 1u < (uint16_t)s_time_hop) return true;           /* same age, closer */
            return false;
        case TIME_TIER_NTP:
            /* our own SNTP: keep it while recent; only a *fresher* NTP origin may override (user: age) */
            if (in_tier != TIME_TIER_NTP) return false;
            if ((uint32_t)time(NULL) - s_time_ntp_ref < TIME_NTP_RECENT_S) return false;
            return (in_ntp_ref > s_time_ntp_ref + TIME_ADOPT_MARGIN_S);
        default:
            return false;
    }
}

/* No driver TX timeout timer exists (TimerStart is not ported): a transmission that reports no
 * TxDone within this time is aborted (SF12 / 64 bytes need ~2.5 s on air). */
#define LORA_TX_WATCHDOG_MS     8000
/* Outside of a transmission the SX1262 must be in RX; checked with GetStatus at this period */
#define LORA_RX_CHECK_PERIOD_MS 2000
#define SX126X_CHIP_MODE_RX     5

/* ── RF diagnostics ([RF] line every 30 s) ─────────────────────────────────
 * Counts what the LoRa task does anyway (IRQ poll, frame handling, 3 s noise sample), so the
 * diagnostics add no SX1262 / IO expander traffic, except one sync word read-back per period.
 * Written by the LoRa task only. */
#define LORA_RF_DIAG_PERIOD_MS   30000
#define LORA_RF_SPIKE_DB         10     /* noise sample this far above the floor is logged at once */
#define LORA_RF_FLOOR_INIT_SAMPLES 10   /* start-up floor = minimum of the first samples (30 s) */
/* A level that stays above the floor this long is taken as the new environment (other site,
 * permanent interferer): the floor is re-learned instead of reporting one endless episode */
#define LORA_RF_FLOOR_RELEARN_MS (30UL * 60UL * 1000UL)

static struct {
    uint32_t irq_preamble, irq_hdr_ok, irq_hdr_err, irq_crc_err, irq_rx_done, irq_timeout;
    uint32_t p2p, dup, direct, unknown, mic_fail, tx;
    int16_t  noise_min, noise_max;
    int32_t  noise_sum;
    uint16_t noise_n;
    uint32_t loop_gap_max_us, loop_max_us;
} s_rfd;
/* Dynamic noise floor of this site: minimum of the first samples, then a slow average of all samples
 * below floor + LORA_RF_SPIKE_DB (frames on air excluded). 0 = not learned yet. */
static float    s_noise_floor_ema = 0.0f;
static uint8_t  s_floor_init_n = 0;
static int16_t  s_floor_init_min = 0;
/* Noise episode: consecutive samples >= floor + LORA_RF_SPIKE_DB, logged at start and end */
static bool     s_noise_ep_active = false;
static uint32_t s_noise_ep_start_ms = 0;
static int16_t  s_noise_ep_max = -200;

/* Reception in progress: from a preamble / valid header until RxDone, a header / CRC error, a timeout
 * or the longest possible frame time. Fed by the IRQ poll; noise samples taken meanwhile measure a
 * frame, not the channel. */
static bool     s_rx_busy = false;
static uint32_t s_rx_busy_since_ms = 0;

/* Uplink end time for the RX1 downlink: RxDone is seen by the IRQ poll; the event lies between the
 * previous and the current status read, the estimate is the middle (polled every 1 ms while a frame
 * is on air). Set by the LoRa task right before the IRQ is dispatched to OnRxDone. */
static int64_t  s_irq_poll_mid_us = 0;      /* middle of the last IRQ status read */
static int64_t  s_rxdone_us = 0;            /* estimated end of the frame handed to OnRxDone */
static uint32_t s_rxdone_window_us = 0;     /* uncertainty of s_rxdone_us (full poll interval) */

/* Timed RX1 transmission of a downlink job (one at a time; owned by the LoRa task) */
static struct {
    bool    armed;
    uint8_t dev_idx;
    int64_t uplink_end_us;
    int64_t target_us;
    uint32_t rxdone_window_us;
    uint8_t frame[13 + LORA_DL_MAX_PAYLOAD];
    uint8_t len;
    uint8_t preamble;
    int8_t  power_dbm;
} s_dl_tx;

/* Test frame injection (serial console): a v2 frame built with the real mesh key, fed into the RX
 * path by the LoRa task so the v2 receive pipeline can be tested without a second node. */
static uint8_t           s_test_rx_buf[256];
static volatile uint16_t s_test_rx_len = 0;   /* 0 = nothing pending */

/* ── Desensitized receiver workaround ──────────────────────────────────────
 * Observed 2026-11-29 / 30 on the user's node: the RSSI suddenly stays ~25 dB above the floor
 * (−74 vs. −99 dBm) for minutes, preambles are detected but no header decodes, chip mode RX, no
 * device error. It ended only with the node's own TX (chip falls back to STDBY_RC, oscillator
 * restart) or a reboot. This is a workaround, not a fix: it detects the state and walks through
 * increasingly deep restarts, logging which step cleared it (that also tells where the fault sits).
 * Set to 0 to remove it once the root cause is fixed. */
#ifndef LORA_DESENSE_WORKAROUND
#define LORA_DESENSE_WORKAROUND 1
#endif
#if LORA_DESENSE_WORKAROUND
#define LORA_DESENSE_STEPS 4
/* Since boot: how often each step cleared the state, and ladders that cleared nothing */
static uint32_t s_ds_cleared[LORA_DESENSE_STEPS];
static uint32_t s_ds_failed = 0;
#endif

/* SX1262 health: device errors (PLL lock, XOSC/TCXO start, calibrations; read and cleared) and
 * the chip status. A radio that reports RX mode but has lost its PLL / TCXO receives nothing. */
static void rf_diag_read_health(uint16_t *errors, uint8_t *chip_mode, uint8_t *cmd_status) {
    RadioError_t err = SX126xGetDeviceErrors();
    if (err.Value != 0) SX126xClearDeviceErrors();
    RadioStatus_t st = SX126xGetStatus();
    *errors = err.Value;
    *chip_mode = st.Fields.ChipMode;
    *cmd_status = st.Fields.CmdStatus;
}

static void rf_diag_reset(void) {
    memset(&s_rfd, 0, sizeof(s_rfd));
    s_rfd.noise_min = 0;
    s_rfd.noise_max = -200;
}

static bool noise_floor_learned(void) {
    return s_floor_init_n >= LORA_RF_FLOOR_INIT_SAMPLES;
}

/* Longest frame the configured modem can receive: 300 symbols cover 255 bytes incl. preamble and
 * header at SF12 with low data rate optimization (SF10 / BW125: 2.5 s) */
static uint32_t lora_max_frame_ms(void) {
    uint32_t bw_khz = g_rf_cfg.rf_bandwidth_khz ? g_rf_cfg.rf_bandwidth_khz : 125;
    uint32_t sf = g_rf_cfg.rf_spreading_factor ? g_rf_cfg.rf_spreading_factor : 12;
    return 300UL * (1UL << sf) / bw_khz;
}

/* rx_busy: a frame is on air, the sample only counts for the min / avg / max statistics */
static void rf_diag_noise_sample(int16_t rssi, bool rx_busy) {
    if (s_rfd.noise_n == 0 || rssi < s_rfd.noise_min) s_rfd.noise_min = rssi;
    if (s_rfd.noise_n == 0 || rssi > s_rfd.noise_max) s_rfd.noise_max = rssi;
    s_rfd.noise_sum += rssi;
    s_rfd.noise_n++;
    if (rx_busy) return;

    uint32_t now_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    if (!noise_floor_learned()) {
        if (s_floor_init_n == 0 || rssi < s_floor_init_min) s_floor_init_min = rssi;
        if (++s_floor_init_n == LORA_RF_FLOOR_INIT_SAMPLES) {
            s_noise_floor_ema = (float)s_floor_init_min;
            ESP_LOGI("lora_rf", "[RF] noise floor learned: %d dBm (minimum of %u samples)",
                     s_floor_init_min, (unsigned)LORA_RF_FLOOR_INIT_SAMPLES);
        }
    } else if ((float)rssi >= s_noise_floor_ema + LORA_RF_SPIKE_DB) {
        /* Not folded into the floor: a strong or lasting interferer must not lift it */
        if (!s_noise_ep_active) {
            s_noise_ep_active = true;
            s_noise_ep_start_ms = now_ms;
            s_noise_ep_max = rssi;
            uint16_t errors;
            uint8_t mode, cmd;
            rf_diag_read_health(&errors, &mode, &cmd);
            ESP_LOGW("lora_rf", "[RF] noise episode start: %d dBm (floor %.0f dBm) | device errors 0x%04X, "
                     "chip mode %u, cmd status %u", rssi, s_noise_floor_ema, errors, mode, cmd);
        } else {
            if (rssi > s_noise_ep_max) s_noise_ep_max = rssi;
            if (now_ms - s_noise_ep_start_ms >= LORA_RF_FLOOR_RELEARN_MS) {
                ESP_LOGW("lora_rf", "[RF] noise floor re-learned: %d dBm (was %.0f dBm, level held %lu min)",
                         rssi, s_noise_floor_ema, (unsigned long)((now_ms - s_noise_ep_start_ms) / 60000));
                s_noise_floor_ema = (float)rssi;
                s_noise_ep_active = false;
            }
        }
    } else {
        if (s_noise_ep_active) {
            s_noise_ep_active = false;
            ESP_LOGW("lora_rf", "[RF] noise episode end: %lu s, max %d dBm (floor %.0f dBm)",
                     (unsigned long)((now_ms - s_noise_ep_start_ms) / 1000), s_noise_ep_max, s_noise_floor_ema);
        }
        s_noise_floor_ema = s_noise_floor_ema * 0.9f + (float)rssi * 0.1f;
    }
}

static void rf_diag_report(bool radio_idle) {
    uint32_t nss_err = 0, busy_err = 0, busy_max_us = 0;
    SX126xBoardGetDiag(&nss_err, &busy_err, &busy_max_us, true);

    /* One register read per period: a corrupted SX1262 configuration (e.g. a lost or merged
     * command) shows up as a wrong sync word while the chip still reports RX mode */
    uint8_t sync[2] = {0, 0};
    uint16_t errors = 0;
    uint8_t mode = 0, cmd = 0;
    if (radio_idle) {
        SX126xReadRegisters(REG_LR_SYNCWORD, sync, 2);
        rf_diag_read_health(&errors, &mode, &cmd);
    }

    /* The reads above (counter reset, device-error clear) always run; only the print is
     * switchable via LORA_RF_DIAG_LOG in util/debug_log.h. */
#if LORA_RF_DIAG_LOG
    char ds[64] = "";
#if LORA_DESENSE_WORKAROUND
    snprintf(ds, sizeof(ds), " | desense cleared %lu/%lu/%lu/%lu, failed %lu",
             (unsigned long)s_ds_cleared[0], (unsigned long)s_ds_cleared[1],
             (unsigned long)s_ds_cleared[2], (unsigned long)s_ds_cleared[3], (unsigned long)s_ds_failed);
#endif

    int avg = s_rfd.noise_n ? (int)(s_rfd.noise_sum / s_rfd.noise_n) : 0;
    ESP_LOGI("lora_rf",
             "[RF] 30s: irq preamble %lu, hdr ok %lu, hdr err %lu, crc err %lu, rx done %lu, timeout %lu | "
             "p2p %lu, dup %lu, direct %lu, unknown %lu, mic fail %lu | tx %lu | noise %d/%d/%d dBm (floor %.0f) | "
             "loop gap max %lu ms, loop max %lu ms | nss err %lu, busy err %lu, busy max %lu ms | "
             "sync 0x%02X%02X, errors 0x%04X, mode %u, cmd %u | recoveries %lu%s%s",
             (unsigned long)s_rfd.irq_preamble, (unsigned long)s_rfd.irq_hdr_ok, (unsigned long)s_rfd.irq_hdr_err,
             (unsigned long)s_rfd.irq_crc_err, (unsigned long)s_rfd.irq_rx_done, (unsigned long)s_rfd.irq_timeout,
             (unsigned long)s_rfd.p2p, (unsigned long)s_rfd.dup, (unsigned long)s_rfd.direct,
             (unsigned long)s_rfd.unknown, (unsigned long)s_rfd.mic_fail, (unsigned long)s_rfd.tx,
             s_rfd.noise_n ? s_rfd.noise_min : 0, avg, s_rfd.noise_n ? s_rfd.noise_max : 0, s_noise_floor_ema,
             (unsigned long)(s_rfd.loop_gap_max_us / 1000), (unsigned long)(s_rfd.loop_max_us / 1000),
             (unsigned long)nss_err, (unsigned long)busy_err, (unsigned long)(busy_max_us / 1000),
             sync[0], sync[1], errors, mode, cmd, (unsigned long)s_radio_recover_count, ds,
             s_noise_ep_active ? " | NOISE EPISODE ACTIVE" : "");
#else
    (void)nss_err; (void)busy_err; (void)busy_max_us;
    (void)sync; (void)errors; (void)mode; (void)cmd;
#endif
    rf_diag_reset();
}

/* ── Console RF diagnostics (rssi / scan / frequency override) ──────────── */

static void lora_model_restore_rx(void);

typedef enum { RF_DIAG_IDLE = 0, RF_DIAG_RSSI, RF_DIAG_SCAN } rf_diag_mode_t;

typedef struct {
    rf_diag_mode_t mode;
    uint32_t start_hz, stop_hz, step_hz;
    uint16_t samples;
    uint32_t override_hz;      /* request: 0 = back to the configured channel */
} rf_diag_request_t;

static rf_diag_request_t s_diag_req;
static volatile bool     s_diag_req_pending = false;   /* request handed over, not yet taken */
static volatile bool     s_diag_override_pending = false;

/* Running job (LoRa task only) */
static rf_diag_mode_t s_diag_mode = RF_DIAG_IDLE;
static uint32_t s_diag_freq = 0, s_diag_stop = 0, s_diag_step = 0;
static uint16_t s_diag_samples = 0, s_diag_n = 0;
static int16_t  s_diag_min = 0, s_diag_max = 0;
static int32_t  s_diag_sum = 0;
static uint32_t s_diag_settle_until = 0;
static uint32_t s_diag_best_hz = 0;
static int16_t  s_diag_best = -200;
static uint32_t s_freq_override_hz = 0;   /* active RX frequency override, 0 = none */

static uint32_t rx_channel_hz(void) {
    return s_freq_override_hz ? s_freq_override_hz : g_rf_cfg.rf_frequency_hz;
}

static bool diag_busy(void) {
    return s_diag_req_pending || s_diag_mode != RF_DIAG_IDLE;
}

bool lora_model_request_rssi(uint16_t samples) {
    if (!g_radio_active || diag_busy() || samples == 0) return false;
    s_diag_req.mode = RF_DIAG_RSSI;
    s_diag_req.samples = samples;
    __atomic_store_n(&s_diag_req_pending, true, __ATOMIC_RELEASE);
    return true;
}

bool lora_model_request_scan(uint32_t start_hz, uint32_t stop_hz, uint32_t step_hz, uint16_t samples) {
    if (!g_radio_active || diag_busy() || step_hz == 0 || samples == 0 || stop_hz < start_hz) return false;
    if (start_hz < LORA_DIAG_FREQ_MIN_HZ || stop_hz > LORA_DIAG_FREQ_MAX_HZ) return false;
    if ((stop_hz - start_hz) / step_hz + 1 > LORA_DIAG_SCAN_MAX_STEPS) return false;
    s_diag_req.mode = RF_DIAG_SCAN;
    s_diag_req.start_hz = start_hz;
    s_diag_req.stop_hz = stop_hz;
    s_diag_req.step_hz = step_hz;
    s_diag_req.samples = samples;
    __atomic_store_n(&s_diag_req_pending, true, __ATOMIC_RELEASE);
    return true;
}

bool lora_model_request_freq_override(uint32_t freq_hz) {
    if (!g_radio_active || diag_busy() || s_diag_override_pending) return false;
    if (freq_hz != 0 && (freq_hz < LORA_DIAG_FREQ_MIN_HZ || freq_hz > LORA_DIAG_FREQ_MAX_HZ)) return false;
    s_diag_req.override_hz = freq_hz;
    __atomic_store_n(&s_diag_override_pending, true, __ATOMIC_RELEASE);
    return true;
}

static void diag_tune(uint32_t freq_hz) {
    Radio.Standby();
    Radio.SetChannel(freq_hz);
    SX126xClearIrqStatus(0xFFFF);
    lora_model_restore_rx();
}

static void diag_sample_start(void) {
    s_diag_n = 0;
    s_diag_sum = 0;
    s_diag_min = 0;
    s_diag_max = -200;
}

static void diag_sample_add(int16_t rssi) {
    if (s_diag_n == 0 || rssi < s_diag_min) s_diag_min = rssi;
    if (s_diag_n == 0 || rssi > s_diag_max) s_diag_max = rssi;
    s_diag_sum += rssi;
    s_diag_n++;
}

/* One step of the running diagnostics job; called by lora_model_update while no TX is running */
static void rf_diag_step(uint32_t now_ms) {
    if (__atomic_load_n(&s_diag_override_pending, __ATOMIC_ACQUIRE)) {
        s_freq_override_hz = s_diag_req.override_hz;
        __atomic_store_n(&s_diag_override_pending, false, __ATOMIC_RELEASE);
        diag_tune(rx_channel_hz());
        if (s_freq_override_hz) {
            ESP_LOGW("lora_rf", "[RF] RX frequency override %.3f MHz (configured %.3f MHz), TX suppressed",
                     s_freq_override_hz / 1e6, g_rf_cfg.rf_frequency_hz / 1e6);
        } else {
            ESP_LOGW("lora_rf", "[RF] RX frequency back to %.3f MHz", g_rf_cfg.rf_frequency_hz / 1e6);
        }
    }

    if (s_diag_mode == RF_DIAG_IDLE) {
        if (!__atomic_load_n(&s_diag_req_pending, __ATOMIC_ACQUIRE)) return;
        s_diag_mode = s_diag_req.mode;
        s_diag_samples = s_diag_req.samples;
        __atomic_store_n(&s_diag_req_pending, false, __ATOMIC_RELEASE);
        diag_sample_start();
        if (s_diag_mode == RF_DIAG_SCAN) {
            s_diag_freq = s_diag_req.start_hz;
            s_diag_stop = s_diag_req.stop_hz;
            s_diag_step = s_diag_req.step_hz;
            s_diag_best = -200;
            s_diag_best_hz = 0;
            ESP_LOGI("lora_rf", "[RF] scan %.3f .. %.3f MHz, step %lu kHz, %u samples/step",
                     s_diag_freq / 1e6, s_diag_stop / 1e6, (unsigned long)(s_diag_step / 1000), s_diag_samples);
            diag_tune(s_diag_freq);
            s_diag_settle_until = now_ms + 5;
        }
        return;
    }

    if (s_diag_mode == RF_DIAG_RSSI) {
        diag_sample_add(Radio.Rssi(MODEM_LORA));
        if (s_diag_n >= s_diag_samples) {
            ESP_LOGI("lora_rf", "[RF] rssi %.3f MHz: %u samples, min %d, avg %ld, max %d dBm",
                     rx_channel_hz() / 1e6, s_diag_n, s_diag_min, (long)(s_diag_sum / s_diag_n), s_diag_max);
            s_diag_mode = RF_DIAG_IDLE;
        }
        return;
    }

    /* RF_DIAG_SCAN */
    if ((int32_t)(now_ms - s_diag_settle_until) < 0) return;
    diag_sample_add(Radio.Rssi(MODEM_LORA));
    if (s_diag_n < s_diag_samples) return;

    long avg = (long)(s_diag_sum / s_diag_n);
    ESP_LOGI("lora_rf", "[RF] scan %.3f MHz: min %d, avg %ld, max %d dBm", s_diag_freq / 1e6, s_diag_min, avg, s_diag_max);
    if (s_diag_max > s_diag_best) {
        s_diag_best = s_diag_max;
        s_diag_best_hz = s_diag_freq;
    }
    if (s_diag_freq + s_diag_step > s_diag_stop) {
        diag_tune(rx_channel_hz());
        ESP_LOGI("lora_rf", "[RF] scan done: strongest %d dBm at %.3f MHz, back on %.3f MHz",
                 s_diag_best, s_diag_best_hz / 1e6, rx_channel_hz() / 1e6);
        s_diag_mode = RF_DIAG_IDLE;
        return;
    }
    s_diag_freq += s_diag_step;
    diag_tune(s_diag_freq);
    diag_sample_start();
    s_diag_settle_until = now_ms + 5;
}

/* ── Desensitized receiver workaround: detection and restart ladder ─────── */

#if LORA_DESENSE_WORKAROUND
/* A queued frame becomes due within the given time (a downlink must never wait for the ladder) */
static bool tx_due_within(uint32_t now_ms, uint32_t window_ms, bool downlink_only) {
    if (s_dl_tx.armed) return true;   /* an armed RX1 downlink is due within ~1 s */
    if (downlink_only) return false;
    for (size_t i = 0; i < MAX_TX_QUEUE_SIZE; i++) {
        if (!g_tx_queue[i].valid) continue;
        if ((int32_t)(g_tx_queue[i].target_timestamp_ms - now_ms) < (int32_t)window_ms) return true;
    }
    return false;
}

#define LORA_DESENSE_DB            15     /* sample this far above the floor counts as desensitized */
#define LORA_DESENSE_SAMPLES        3      /* consecutive 3 s samples without a frame on air */
#define LORA_DESENSE_SETTLE_MS      20     /* after a step: oscillator start (TCXO delay 7.8 ms) + PLL lock */
#define LORA_DESENSE_PROBE_N        10     /* RSSI reads per step, one per loop cycle (~100 ms) */
#define LORA_DESENSE_TX_GUARD_MS    1000   /* no ladder start while a frame is due this soon */
#define LORA_DESENSE_BACKOFF_MIN_MS 60000UL
#define LORA_DESENSE_BACKOFF_MAX_MS (30UL * 60UL * 1000UL)

static const char *const k_ds_step_name[LORA_DESENSE_STEPS] = {
    "rx restart",                         /* SetRx again, as after every received frame */
    "radio standby + rx config",          /* crystal: STDBY_XOSC, oscillator keeps running; TCXO: STDBY_RC */
    "standby rc + rx config",             /* oscillator (and its DIO3 supply) restarted, as after a TX */
    "calibration + rx config",            /* all calibrations incl. image rejection for the band */
};

static uint8_t  s_ds_count = 0;                 /* consecutive desensitized samples */
static int8_t   s_ds_step = -1;                 /* running ladder step, -1 = idle */
static uint32_t s_ds_settle_until = 0;
static uint8_t  s_ds_n = 0;
static int32_t  s_ds_sum = 0;
static int16_t  s_ds_max = -200;
static int16_t  s_ds_level = 0;                 /* sample that triggered the ladder */
static uint32_t s_ds_next_allowed_ms = 0;
static uint32_t s_ds_backoff_ms = LORA_DESENSE_BACKOFF_MIN_MS;

static bool desense_active(void) {
    return s_ds_step >= 0;
}

/* Fed with every 3 s sample taken in RX on the configured channel */
static void desense_sample(int16_t rssi, bool rx_busy) {
    if (rx_busy || !noise_floor_learned()) return;
    if ((float)rssi >= s_noise_floor_ema + LORA_DESENSE_DB) {
        if (s_ds_count < 255) s_ds_count++;
        s_ds_level = rssi;
    } else {
        s_ds_count = 0;
    }
}

static void desense_apply_step(int8_t step, uint32_t now_ms) {
    SX126xClearIrqStatus(0xFFFF);
    switch (step) {
    case 0:
        Radio.RxBoosted(0);
        break;
    case 1:
        lora_model_restore_rx();   /* SetRxConfig starts with RadioStandby() = STDBY_XOSC */
        break;
    case 2:
        SX126xSetStandby(STDBY_RC);
        lora_model_restore_rx();
        break;
    default: {
        SX126xSetStandby(STDBY_RC);
        CalibrationParams_t cal;
        cal.Value = 0x7F;                           /* RC64k, RC13M, PLL, ADC, image (902-928 MHz) */
        SX126xCalibrate(cal);
        SX126xCalibrateImage(rx_channel_hz());      /* image rejection for the band in use */
        Radio.SetChannel(rx_channel_hz());
        lora_model_restore_rx();
        break;
    }
    }
    s_ds_settle_until = now_ms + LORA_DESENSE_SETTLE_MS;
    s_ds_n = 0;
    s_ds_sum = 0;
    s_ds_max = -200;
}

static void desense_end(void) {
    s_ds_step = -1;
    s_ds_count = 0;
}

/* One step per loop cycle; radio accesses only while no TX runs and no frame is being received */
static void desense_poll(uint32_t now_ms) {
    if (!desense_active()) {
        if (s_ds_count < LORA_DESENSE_SAMPLES) return;
        if ((int32_t)(now_ms - s_ds_next_allowed_ms) < 0) return;
        if (g_tx_in_progress || s_rx_busy || diag_busy() || s_freq_override_hz != 0 ||
            tx_due_within(now_ms, LORA_DESENSE_TX_GUARD_MS, false)) return;

        /* State of the chip before touching it: register corruption would point to the driver */
        uint8_t rx_gain = SX126xReadRegister(REG_RX_GAIN);
        uint8_t xta = SX126xReadRegister(REG_XTA_TRIM);
        uint8_t xtb = SX126xReadRegister(REG_XTB_TRIM);
        uint16_t errors;
        uint8_t mode, cmd;
        rf_diag_read_health(&errors, &mode, &cmd);
        ESP_LOGW("lora_rf", "[RF] desense: %d dBm for %u samples (floor %.0f dBm) | rx gain 0x%02X, "
                 "xta 0x%02X, xtb 0x%02X, device errors 0x%04X, chip mode %u, cmd %u | starting restart ladder",
                 s_ds_level, (unsigned)s_ds_count, s_noise_floor_ema, rx_gain, xta, xtb, errors, mode, cmd);
        s_ds_step = 0;
        desense_apply_step(s_ds_step, now_ms);
        return;
    }

    /* A reception or a due downlink has priority; a TX restarts the radio anyway */
    if (g_tx_in_progress || s_rx_busy || tx_due_within(now_ms, 0, true)) {
        ESP_LOGW("lora_rf", "[RF] desense ladder interrupted at step %d (%s)", s_ds_step + 1,
                 s_rx_busy ? "reception" : "transmission due");
        desense_end();
        return;
    }
    if ((int32_t)(now_ms - s_ds_settle_until) < 0) return;

    int16_t rssi = Radio.Rssi(MODEM_LORA);
    s_ds_sum += rssi;
    if (rssi > s_ds_max) s_ds_max = rssi;
    if (++s_ds_n < LORA_DESENSE_PROBE_N) return;

    long avg = (long)(s_ds_sum / s_ds_n);
    bool cleared = (float)s_ds_max < s_noise_floor_ema + LORA_RF_SPIKE_DB;
    ESP_LOGW("lora_rf", "[RF] desense step %d (%s): avg %ld, max %d dBm -> %s", s_ds_step + 1,
             k_ds_step_name[s_ds_step], avg, s_ds_max, cleared ? "CLEARED" : "still high");
    if (cleared) {
        s_ds_cleared[s_ds_step]++;
        s_ds_backoff_ms = LORA_DESENSE_BACKOFF_MIN_MS;
        s_ds_next_allowed_ms = now_ms;
        desense_end();
        return;
    }
    if (s_ds_step + 1 < LORA_DESENSE_STEPS) {
        s_ds_step++;
        desense_apply_step(s_ds_step, now_ms);
        return;
    }
    /* Nothing helped: a real carrier on the channel, or a state no restart reaches */
    s_ds_failed++;
    ESP_LOGW("lora_rf", "[RF] desense not cleared by any step, next attempt in %lu s",
             (unsigned long)(s_ds_backoff_ms / 1000));
    s_ds_next_allowed_ms = now_ms + s_ds_backoff_ms;
    s_ds_backoff_ms = (s_ds_backoff_ms * 2 > LORA_DESENSE_BACKOFF_MAX_MS) ? LORA_DESENSE_BACKOFF_MAX_MS
                                                                          : s_ds_backoff_ms * 2;
    desense_end();
}
#else
static inline bool desense_active(void) { return false; }
static inline void desense_sample(int16_t rssi, bool rx_busy) { (void)rssi; (void)rx_busy; }
static inline void desense_poll(uint32_t now_ms) { (void)now_ms; }
#endif

static void lora_model_task(void *pvParameters) {
    int64_t last_start_us = 0;
    rf_diag_reset();
    while (1) {
        /* Loop timing: a stalled I2C bus (NSS / BUSY via the IO expander) would stop this task
         * together with its watchdogs */
        int64_t start_us = esp_timer_get_time();
        if (last_start_us != 0 && (uint32_t)(start_us - last_start_us) > s_rfd.loop_gap_max_us) {
            s_rfd.loop_gap_max_us = (uint32_t)(start_us - last_start_us);
        }
        last_start_us = start_us;
        lora_model_update();
        uint32_t dur_us = (uint32_t)(esp_timer_get_time() - start_us);
        if (dur_us > s_rfd.loop_max_us) s_rfd.loop_max_us = dur_us;
        /* Poll every 1 ms while a frame is on air (RxDone time = RX1 reference) or a downlink is armed */
        vTaskDelay(pdMS_TO_TICKS((s_rx_busy || s_dl_tx.armed) ? 1 : 10));
    }
}

void lora_model_init(void) {
    memset(g_tx_queue, 0, sizeof(g_tx_queue));
    memset(s_dup_cache, 0, sizeof(s_dup_cache));
    xTaskCreate(lora_model_task, "lora_model_task", 4096, NULL, 5, NULL);
    ESP_LOGI(TAG, "LoRa background task initialized.");
}

/* ── Seeed Radio Callback Declarations ──────────────────────────────────── */

static void OnRxDone(uint8_t *payload, uint16_t size, int16_t rssi, int8_t snr);
static void OnRxTimeout(void);
static void OnRxError(void);
static void OnTxDone(void);
static void OnTxTimeout(void);
static void OnCadDone(bool channelActivityDetected);

static RadioEvents_t RadioEvents = {
    .TxDone    = OnTxDone,
    .TxTimeout = OnTxTimeout,
    .RxDone    = OnRxDone,
    .RxTimeout = OnRxTimeout,
    .RxError   = OnRxError,
    .CadDone   = OnCadDone,
};

/* ── SX1262 Radio Initialization ────────────────────────────────────────── */
static void lora_model_apply_rf_config(void) {
    static bool radio_hw_initialized = false;
    ESP_LOGI(TAG, "Initializing SX1262 via Seeed HAL...");

    /* 1. Low-Level SPI Bus, Mutex & PCA9535 Expander Init */
    bsp_sx126x_init();

    /* 2. Guard against missing or invalid Radio driver pointers */
    if (Radio.Init == NULL || Radio.SetChannel == NULL || Radio.SetRxConfig == NULL) {
        ESP_LOGE(TAG, "SX1262 Radio HAL pointers invalid! Skipping RF config.");
        return;
    }

    ESP_LOGI(TAG, "RF Config: Freq=%lu Hz, SF=%u, BW=%u kHz, Sync=0x%02X, MeshNetID=0x%04X, TTL=%u",
             g_rf_cfg.rf_frequency_hz, g_rf_cfg.rf_spreading_factor,
             g_rf_cfg.rf_bandwidth_khz, g_rf_cfg.sync_word,
             g_rf_cfg.mesh.network_id, g_rf_cfg.mesh.broadcast_ttl);

    /* 3. Initialize Radio HW & Callbacks ONLY ONCE */
    if (!radio_hw_initialized) {
        /* Radio.Init configures the clock source of the board (crystal or TCXO via DIO3,
         * SX126X_BOARD_CLOCK in components/lora/sx126x-board.h) and DIO2 as RF switch control.
         * Until 2026-11-30 TCXO mode (1.8 V) was forced here on every board. */
        Radio.Init(&RadioEvents);

        /* Route DIO2 to control internal RF Switch (RX/TX antenna relay) */
        SX126xSetDio2AsRfSwitchCtrl(true);

        radio_hw_initialized = true;
    }

    /* 4. Set Channel Frequency (a reload ends a console frequency override) */
    s_freq_override_hz = 0;
    Radio.SetChannel(g_rf_cfg.rf_frequency_hz);

    /* 5. Bandwidth & Coding Rate Normalization */
    uint8_t bw_idx = 0;
    if (g_rf_cfg.rf_bandwidth_khz >= 500) bw_idx = 2;
    else if (g_rf_cfg.rf_bandwidth_khz >= 250) bw_idx = 1;

    /* Normalize Coding Rate: 5 (4/5) -> 1 (LORA_CR_4_5) */
    uint8_t cr = g_rf_cfg.rf_coding_rate;
    if (cr > 4) {
        cr = cr - 4;
    }

    /* 6. Configure RX parameters for Continuous P2P Listening */
    Radio.SetRxConfig(
        MODEM_LORA,
        bw_idx,
        g_rf_cfg.rf_spreading_factor,
        cr,                       /* Normalized coding rate */
        0,                        /* Bandwidth AFC */
        g_rf_cfg.rf_preamble_len,
        0,                        /* SymbTimeout */
        false,                    /* FixLen */
        0,                        /* PayloadLen */
        true,                     /* CrcOn */
        0,                        /* FreqHopOn */
        0,                        /* HopPeriod */
        false,                    /* IqInverted = false (Uplinks from End-Devices use normal IQ) */
        true                      /* RxContinuous */
    );

    /* 7. Apply SyncWord AFTER SetRxConfig */
    if (g_rf_cfg.sync_word == 0x34) {
        Radio.SetPublicNetwork(true);  /* Sets REG_LR_SYNCWORD to 0x3444 */
    } else {
        Radio.SetPublicNetwork(false); /* Sets REG_LR_SYNCWORD to 0x1424 */
    }

    /* 8. Enter Continuous RX Mode with Boosted LNA Gain */
    Radio.RxBoosted(0);
    g_radio_active = true;
    ESP_LOGI(TAG, "SX1262 listening in boosted LNA LoRa P2P mode (clock: %s).",
             SX126xBoardHasTcxo() ? "TCXO" : "crystal");
}

/* ── Hardware Payload Cryptography & MIC Calculation ────────────────────── */

/**
 * @brief LoRaWAN 1.0.x Payload Encryption/Decryption using ESP32 Hardware AES (AES-128 CTR Mode)
 */
static void lorawan_cipher_payload(const uint8_t *key, uint32_t dev_addr, uint8_t dir, uint32_t fcnt, 
                                   const uint8_t *input, size_t size, uint8_t *output) {
    if (!key || !input || !output || size == 0) return;

    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    mbedtls_aes_setkey_enc(&aes, key, 128);

    uint8_t block_a[16] = {0};
    uint8_t s_block[16] = {0};

    /* Construct LoRaWAN Block A_i Header */
    block_a[0] = 0x01;
    block_a[5] = dir; /* 0x00 = Uplink, 0x01 = Downlink */
    memcpy(&block_a[6], &dev_addr, 4);
    memcpy(&block_a[10], &fcnt, 4);

    size_t num_blocks = (size + 15) / 16;
    for (size_t b = 0; b < num_blocks; b++) {
        block_a[15] = (uint8_t)(b + 1); /* Block Sequence Counter */
        mbedtls_aes_crypt_ecb(&aes, MBEDTLS_AES_ENCRYPT, block_a, s_block);

        size_t block_bytes = (size - (b * 16) >= 16) ? 16 : (size - (b * 16));
        for (size_t i = 0; i < block_bytes; i++) {
            output[b * 16 + i] = input[b * 16 + i] ^ s_block[i];
        }
    }

    mbedtls_aes_free(&aes);
}

/**
 * @brief LoRaWAN 1.0.x MIC Calculation using AES-128 CMAC over B0 + Message.
 * @return false if the message is too long or the CMAC failed (out_mic is then left unchanged).
 */
static bool lorawan_calculate_mic(const uint8_t *nwk_skey, uint32_t dev_addr, uint8_t dir, uint32_t fcnt,
                                  const uint8_t *msg, size_t msg_len, uint8_t *out_mic) {
    if (!nwk_skey || !msg || !out_mic || msg_len == 0 || msg_len > 255) return false;

    /* CMAC buffer = B0 (16 B) + Msg (msg_len B); on the stack, it is computed several times per
     * uplink while the frame counter is resolved */
    uint8_t cmac_buf[16 + 255];
    memset(cmac_buf, 0, 16);
    cmac_buf[0] = 0x49;
    cmac_buf[5] = dir; /* 0x00 = Uplink, 0x01 = Downlink */
    memcpy(&cmac_buf[6], &dev_addr, 4);
    memcpy(&cmac_buf[10], &fcnt, 4);
    cmac_buf[15] = (uint8_t)msg_len;
    memcpy(&cmac_buf[16], msg, msg_len);

    const mbedtls_cipher_info_t *cipher_info = mbedtls_cipher_info_from_type(MBEDTLS_CIPHER_AES_128_ECB);
    uint8_t cmac_out[16] = {0};
    if (mbedtls_cipher_cmac(cipher_info, nwk_skey, 128, cmac_buf, 16 + msg_len, cmac_out) != 0) return false;
    memcpy(out_mic, cmac_out, 4); /* First 4 bytes form LoRaWAN MIC */
    return true;
}

/* ── LoRaWAN uplink header and frame counter ───────────────────────────────
 * PHYPayload = MHDR | FHDR (DevAddr 4, FCtrl 1, FCnt 2, FOpts 0..15) | [FPort | FRMPayload] | MIC 4.
 * FOptsLen is the low nibble of FCtrl. The Milesight EM500 carries one FOpts byte 0x0D
 * (DeviceTimeReq) in every uplink; before 2026-12 both parsers assumed a 7 byte FHDR and read
 * that byte as "FPort 13" (decoder JSON fport_config worked around it). */
#define LORAWAN_MTYPE_UNCONF_UP 0x40
#define LORAWAN_MTYPE_CONF_UP   0x80

/* Only the low 16 bits of the 32-bit uplink FCnt are on air. The high word is found with the MIC:
 * cached value, cached + 1 (16-bit rollover), then a search over 0..LORA_FCNT_HIGH_SEARCH_MAX
 * (first frame after boot / config reload, sensor counter reset). 64 covers 4.2 million uplinks. */
#define LORA_FCNT_HIGH_SEARCH_MAX 64

/* 1 = an uplink whose MIC matches no frame counter candidate is always dropped.
 * 0 = it is dropped once a MIC of that device has matched since boot; before that it is accepted
 *     with a warning, so a wrong nwk_skey in a device JSON shows up in the log instead of silencing
 *     the sensor. */
#ifndef LORA_UPLINK_MIC_STRICT
#define LORA_UPLINK_MIC_STRICT 0
#endif

typedef struct {
    uint8_t  mhdr;
    uint8_t  fctrl;
    uint8_t  fopts_len;
    uint16_t fcnt16;
    bool     has_fport;   /* false: MAC-only frame without FPort / FRMPayload */
    uint8_t  fport;
    size_t   frm_idx;     /* index of the FRMPayload in the PHYPayload */
    size_t   frm_len;
} lorawan_uplink_hdr_t;

/**
 * @brief Parses MHDR / FHDR / FPort of a LoRaWAN data uplink.
 * @return false if the frame is no data uplink or too short for its FOptsLen.
 */
static bool lorawan_parse_uplink(const uint8_t *p, size_t size, lorawan_uplink_hdr_t *h) {
    memset(h, 0, sizeof(*h));
    if (size < 12) return false;
    h->mhdr = p[0];
    uint8_t mtype = p[0] & 0xE0;
    if ((mtype != LORAWAN_MTYPE_UNCONF_UP && mtype != LORAWAN_MTYPE_CONF_UP) || (p[0] & 0x03) != 0) return false;
    h->fctrl = p[5];
    h->fopts_len = p[5] & 0x0F;
    h->fcnt16 = (uint16_t)(p[6] | (p[7] << 8));
    size_t fhdr_end = 8 + h->fopts_len; /* MHDR 1 + FHDR 7 + FOpts */
    if (size < fhdr_end + 4) return false;
    if (size == fhdr_end + 4) return true; /* no FPort */
    h->has_fport = true;
    h->fport = p[fhdr_end];
    h->frm_idx = fhdr_end + 1;
    h->frm_len = size - h->frm_idx - 4;
    return true;
}

static bool lorawan_mic_matches(const lora_device_config_t *dev, const uint8_t *p, size_t size, uint32_t fcnt32) {
    uint8_t mic[4];
    if (!lorawan_calculate_mic(dev->nwk_skey, dev->dev_addr, 0x00, fcnt32, p, size - 4, mic)) return false;
    return memcmp(mic, &p[size - 4], 4) == 0;
}

/**
 * @brief Checks the uplink MIC with the NwkSKey and resolves the 32-bit FCnt.
 * Tries the cached high word, the next one (rollover), then searches 0..LORA_FCNT_HIGH_SEARCH_MAX.
 * @return true and *fcnt32 on a matching MIC; false if no candidate matches.
 */
static bool lorawan_verify_uplink(const lora_device_config_t *dev, lora_device_status_t *st,
                                  const uint8_t *p, size_t size, uint16_t fcnt16, uint32_t *fcnt32) {
    uint32_t tried[2] = { st->fcnt_high, (uint32_t)st->fcnt_high + 1 };
    bool found = false;
    uint32_t high = 0;
    for (int i = 0; i < 2 && !found; i++) {
        if (tried[i] <= 0xFFFF && lorawan_mic_matches(dev, p, size, (tried[i] << 16) | fcnt16)) {
            found = true;
            high = tried[i];
        }
    }
    for (uint32_t h = 0; h <= LORA_FCNT_HIGH_SEARCH_MAX && !found; h++) {
        if (h == tried[0] || h == tried[1]) continue;
        if (lorawan_mic_matches(dev, p, size, (h << 16) | fcnt16)) {
            found = true;
            high = h;
        }
    }
    if (!found) return false;

    *fcnt32 = (high << 16) | fcnt16;
    if (!st->mic_verified || high != st->fcnt_high) {
        ESP_LOGI(TAG, "Uplink MIC verified for '%s': 32-bit FCnt %lu (high word %lu%s)",
                 dev->device_name, (unsigned long)*fcnt32, (unsigned long)high,
                 (st->mic_verified && high != st->fcnt_high) ? ", changed" : "");
    }
    st->fcnt_high = (uint16_t)high;
    st->mic_verified = true;
    return true;
}

/* ── Public Queue API Implementation ────────────────────────────────────── */

/* ── LoRaWAN Class A downlink jobs ─────────────────────────────────────────
 * One job per device (console now, GUI later, decoder reactions). It waits for the next direct
 * uplink of that sensor and is sent exactly rx1_delay_ms after the uplink end: same frequency and
 * data rate as the uplink (RX1, RX1DROffset 0), inverted IQ, no payload CRC, no P2P CLAIM and no
 * random delay (user decision 2026-11-30: the initiating node sends; coordination between nodes
 * will be an early announcement in the new P2P format). Confirmed jobs check the ACK bit of the
 * next uplink and retry up to max_retries. The method and its parameters come from the decoder
 * JSON "downlink" block (LORA_DL_METHOD_*): other vendors / reply schemes get their own method.
 * Every state change is logged as a "[DL]" line (tag lora_dl) for automated tests. */
#define LORA_DL_TAG            "lora_dl"
#define LORA_DL_PREPARE_US     100000  /* TX config + buffer are written this long before the RX1 target */
#define LORA_DL_SPIN_US        3000    /* the last part of the wait is a busy loop at raised priority */
#define LORA_DL_SETTX_LEAD_US  500     /* SetTx is issued this early (NSS / SPI go through the IO expander) */
#define LORA_DL_LATE_US        20000   /* later than this after the target: RX1 missed, not sent */
#define LORA_DL_MIN_DELAY_MS   300     /* uplink processing + preparation must fit before the target */
#define LORA_DL_MAX_PROCESSING_US 150000 /* RxDone timestamp older than this when the job is armed: stale */
#define LORA_DL_MAX_DELAY_MS   15000   /* LoRaWAN RX1 delays are 1..15 s */
#define LORA_DL_MAX_RETRIES    10
/* Counter search (only after 2 confirmed attempts with our stored counter got no ACK, e.g. a lost
 * counter after an SD swap). A candidate is accepted by the sensor iff sensor < C <= sensor + 16383
 * (LoRaWAN MAX_FCNT_GAP). Spacing 16000 (< 16384) guarantees the first candidate above the sensor
 * lands; each candidate is tried twice to tolerate one radio loss. Values are full 32 bit. The
 * search never moves the sensor's counter by more than one gap, so it cannot lock the device out. */
#define LORA_DL_GUESS_AFTER    2        /* normal-phase failures before the search starts */
#define LORA_DL_GUESS_SPACING  16000UL
#define LORA_DL_GUESS_TRIES    2        /* sends per candidate */
#define LORA_DL_GUESS_MAX      1000000UL /* give up above this (≈ 62 candidates); then alert the user */

typedef enum { DL_IDLE = 0, DL_WAIT_UPLINK, DL_ARMED, DL_WAIT_ACK } dl_state_t;
static const char *const k_dl_state_name[] = { "idle", "waiting for uplink", "armed for RX1", "waiting for ACK" };
static const char *const k_dl_key_name[] = { "default", "app_skey", "nwk_skey", "none", "custom" };

typedef struct {
    dl_state_t         state;
    uint32_t           id;
    uint8_t            fport;
    uint8_t            len;
    uint8_t            payload[LORA_DL_MAX_PAYLOAD];
    lora_dl_key_mode_t key_mode;
    uint8_t            key[16];
    bool               confirmed;
    bool               fcnt16;          /* device tracks FCntDown as 16 bit only (decoder flag) */
    uint8_t            attempts;        /* normal-phase attempts with use_fcnt (stored + 1) */
    uint8_t            max_attempts;
    uint32_t           use_fcnt;        /* FCntDown of the normal phase; reused across retries so a repeat re-ACKs */
    bool               guess_enabled;   /* allowed to search for the sensor's counter after 2 failures */
    bool               guessing;        /* in the counter-search phase */
    uint32_t           guess_val;       /* current candidate */
    uint8_t            guess_tries;     /* attempts at the current candidate (tolerates one radio loss) */
    uint16_t           rx1_delay_ms;
    uint8_t            preamble;
    int8_t             power_dbm;
    bool               reaction;        /* created by a decoder reaction, not by a user */
    uint32_t           last_fcnt_up;    /* uplink answered by the last attempt */
    uint32_t           last_fcnt_down;  /* FCntDown actually put on air last */
    uint8_t            prio;            /* DL_ANNOUNCE priority (random per job); higher wins, tie → lower SRC */
    uint32_t           announce_ms;     /* monotonic ms of the last DL_ANNOUNCE we broadcast for this job */
} dl_job_t;

static dl_job_t s_dl_job[MAX_LORA_DEVICES];

/* Foreign DL_ANNOUNCE hold: another node announced a downlink to this device and won the priority
 * tie-break, so we hold our own answer until its intent lifetime lapses (DL_ANNOUNCE, §3.2 stage 3). */
static struct {
    bool     active;
    uint32_t until_ms;   /* monotonic ms when the hold lapses */
    uint16_t src;        /* the winning node */
    uint8_t  prio;       /* its priority */
} s_dl_hold[MAX_LORA_DEVICES];

/* DL_ANNOUNCE: re-announce an active job at most this often; intent lifetime bounds a foreign hold. */
#define LORA_DL_ANNOUNCE_PERIOD_MS 45000UL
#define LORA_DL_ANNOUNCE_TTL_MIN   60
#define LORA_DL_ANNOUNCE_TTL_MAX   300

/* Defined with the v2 helpers further below; used by the downlink jobs above them. */
static bool enqueue_announce(uint32_t dev_addr, uint8_t prio, uint16_t ttl_sec, uint32_t target_ms);
static uint32_t s_dl_next_id = 1;

typedef enum { DL_OP_SEND = 1, DL_OP_CANCEL, DL_OP_STATUS, DL_OP_SETCOUNTER } dl_op_t;
static lora_dl_request_t s_dl_req;
static dl_op_t           s_dl_req_op;
static volatile bool     s_dl_req_pending = false;

void lora_model_dl_request_init(lora_dl_request_t *req) {
    if (!req) return;
    memset(req, 0, sizeof(*req));
    req->key_mode = LORA_DL_KEY_DEFAULT;
    req->confirmed = -1;
    req->guess = -1;
    req->retries = -1;
    req->rx1_delay_ms = -1;
    req->preamble = -1;
    req->power_dbm = LORA_DL_POWER_PROFILE;
}

/* Hands a request to the LoRa task (single slot; refused while the previous one is not taken) */
static bool dl_post(dl_op_t op, const lora_dl_request_t *req, const char *device) {
    if (__atomic_load_n(&s_dl_req_pending, __ATOMIC_ACQUIRE)) return false;
    if (req) {
        s_dl_req = *req;
    } else {
        lora_model_dl_request_init(&s_dl_req);
        if (device) strlcpy(s_dl_req.device, device, sizeof(s_dl_req.device));
    }
    s_dl_req_op = op;
    __atomic_store_n(&s_dl_req_pending, true, __ATOMIC_RELEASE);
    return true;
}

bool lora_model_request_downlink(const lora_dl_request_t *req) {
    return req && dl_post(DL_OP_SEND, req, NULL);
}

bool lora_model_request_downlink_cancel(const char *device) {
    return device && dl_post(DL_OP_CANCEL, NULL, device);
}

bool lora_model_request_downlink_status(void) {
    return dl_post(DL_OP_STATUS, NULL, NULL);
}

bool lora_model_request_downlink_setcounter(const char *device, uint32_t fcnt_down) {
    if (!device) return false;
    lora_dl_request_t req;
    lora_model_dl_request_init(&req);
    strlcpy(req.device, device, sizeof(req.device));
    req.fcnt_set = true;
    req.fcnt_down = fcnt_down;
    return dl_post(DL_OP_SETCOUNTER, &req, NULL);
}

static bool key_is_zero(const uint8_t *k) {
    static const uint8_t zero_key[16] = {0};
    return memcmp(k, zero_key, 16) == 0;
}

/* Device by name (case-insensitive) or DevAddr in hex ("05975DC9" / "0x05975DC9") */
static int dl_find_device(const char *name) {
    if (!name || !name[0]) return -1;
    for (uint8_t i = 0; i < g_device_count; i++) {
        if (strcasecmp(g_devices[i].device_name, name) == 0) return (int)i;
    }
    const char *p = (name[0] == '0' && (name[1] == 'x' || name[1] == 'X')) ? name + 2 : name;
    char *end = NULL;
    unsigned long addr = strtoul(p, &end, 16);
    if (end == p || *end != '\0') return -1;
    for (uint8_t i = 0; i < g_device_count; i++) {
        if (g_devices[i].dev_addr == (uint32_t)addr) return (int)i;
    }
    return -1;
}

static int dl_find_device_by_addr(uint32_t dev_addr) {
    for (uint8_t i = 0; i < g_device_count; i++) {
        if (g_devices[i].dev_addr == dev_addr) return (int)i;
    }
    return -1;
}

/* Encryption key of a job. NULL + *plain: no encryption; NULL without *plain: key missing (all zero,
 * never used for AES) */
static const uint8_t *dl_job_key(const lora_device_config_t *dev, const dl_job_t *j, bool *plain) {
    *plain = false;
    const uint8_t *k;
    switch (j->key_mode) {
    case LORA_DL_KEY_NONE:   *plain = true; return NULL;
    case LORA_DL_KEY_CUSTOM: k = j->key; break;
    case LORA_DL_KEY_NWK:    k = dev->nwk_skey; break;
    case LORA_DL_KEY_APP:    k = dev->app_skey; break;
    default:                 k = (j->fport == 0) ? dev->nwk_skey : dev->app_skey; break;
    }
    return key_is_zero(k) ? NULL : k;
}

static void dl_hex(const uint8_t *b, size_t n, char *out, size_t out_size) {
    size_t o = 0;
    out[0] = '\0';
    for (size_t i = 0; i < n && o + 3 <= out_size; i++) {
        o += (size_t)snprintf(&out[o], out_size - o, "%02X", b[i]);
    }
}

/* Time on air of a LoRa frame with the configured SF / BW / CR (Semtech AN1200.13, explicit header) */
static uint32_t lora_airtime_us(uint8_t len, uint8_t preamble, bool crc) {
    uint8_t sf = g_rf_cfg.rf_spreading_factor;
    uint32_t bw_hz = (uint32_t)g_rf_cfg.rf_bandwidth_khz * 1000UL;
    if (sf < 5 || sf > 12 || bw_hz == 0) return 0;
    uint8_t cr = g_rf_cfg.rf_coding_rate;
    if (cr > 4) cr -= 4;
    if (cr < 1) cr = 1;
    double tsym_us = (double)(1UL << sf) * 1e6 / (double)bw_hz;
    int ldro = (tsym_us > 16000.0) ? 1 : 0;
    int num = 8 * len - 4 * sf + 28 + (crc ? 16 : 0);
    int den = 4 * (sf - 2 * ldro);
    int nsym = 8 + ((num > 0) ? ((num + den - 1) / den) * (cr + 4) : 0);
    return (uint32_t)(((double)preamble + 4.25 + nsym) * tsym_us);
}

static void dl_disarm_if(int idx) {
    if (s_dl_tx.armed && s_dl_tx.dev_idx == (uint8_t)idx) s_dl_tx.armed = false;
}

static bool dl_create_job(const lora_dl_request_t *r, bool reaction) {
    int idx = dl_find_device(r->device);
    if (idx < 0) {
        ESP_LOGW(LORA_DL_TAG, "[DL] refused: unknown device '%s'", r->device);
        return false;
    }
    const lora_device_config_t *dev = &g_devices[idx];
    const lora_downlink_profile_t *pf = &dev->downlink;
    if (pf->method != LORA_DL_METHOD_LORAWAN_CLASS_A) {
        ESP_LOGW(LORA_DL_TAG, "[DL] refused for '%s': its decoder takes no downlinks (method %u)",
                 dev->device_name, pf->method);
        return false;
    }
    if (key_is_zero(dev->nwk_skey)) {
        ESP_LOGW(LORA_DL_TAG, "[DL] refused for '%s': no nwk_skey on this node (listener), no MIC possible",
                 dev->device_name);
        return false;
    }
    if (!r->fport_set && pf->fport == 0) {
        ESP_LOGW(LORA_DL_TAG, "[DL] refused for '%s': no FPort given and the decoder downlink profile has none",
                 dev->device_name);
        return false;
    }

    dl_job_t j;
    memset(&j, 0, sizeof(j));
    j.fport = r->fport_set ? r->fport : pf->fport;
    j.len = (r->len <= LORA_DL_MAX_PAYLOAD) ? r->len : LORA_DL_MAX_PAYLOAD;
    memcpy(j.payload, r->payload, j.len);
    j.key_mode = r->key_mode;
    memcpy(j.key, r->key, sizeof(j.key));
    bool plain;
    if (!dl_job_key(dev, &j, &plain) && !plain) {
        ESP_LOGW(LORA_DL_TAG, "[DL] refused for '%s': key %s is missing / all zero",
                 dev->device_name, k_dl_key_name[j.key_mode]);
        return false;
    }
    j.confirmed = (r->confirmed < 0) ? pf->confirmed : (r->confirmed != 0);
    j.fcnt16 = pf->fcnt16;
    /* FCntDown of this job: an explicit fcnt= wins (and disables the search); otherwise our own
     * stored counter + 1. The value is reused across the normal retries so a repeat re-ACKs. */
    if (r->fcnt_set) {
        j.use_fcnt = r->fcnt_down;
        j.guess_enabled = false;
    } else {
        j.use_fcnt = dev->fcnt_down + 1;
        j.guess_enabled = j.confirmed && (r->guess != 0);
    }
    if (j.fcnt16) j.use_fcnt &= 0xFFFF;
    int retries = (r->retries < 0) ? pf->max_retries : r->retries;
    if (retries > LORA_DL_MAX_RETRIES) retries = LORA_DL_MAX_RETRIES;
    j.max_attempts = j.confirmed ? (uint8_t)(1 + retries) : 1;
    int32_t delay = (r->rx1_delay_ms < 0) ? (int32_t)pf->rx1_delay_ms : r->rx1_delay_ms;
    if (delay < LORA_DL_MIN_DELAY_MS || delay > LORA_DL_MAX_DELAY_MS) {
        ESP_LOGW(LORA_DL_TAG, "[DL] refused for '%s': RX1 delay %ld ms outside %d..%d ms",
                 dev->device_name, (long)delay, LORA_DL_MIN_DELAY_MS, LORA_DL_MAX_DELAY_MS);
        return false;
    }
    j.rx1_delay_ms = (uint16_t)delay;
    int pre = (r->preamble < 0) ? pf->preamble_symbols : r->preamble;
    j.preamble = (uint8_t)((pre < 6) ? 6 : (pre > 64) ? 64 : pre);
    int pwr = (r->power_dbm == LORA_DL_POWER_PROFILE) ? pf->tx_power_dbm : r->power_dbm;
    j.power_dbm = (int8_t)((pwr < -9) ? -9 : (pwr > 22) ? 22 : pwr);
    j.reaction = reaction;
    j.id = s_dl_next_id++;
    j.prio = (uint8_t)(esp_random() & 0xFF);
    j.state = DL_WAIT_UPLINK;

    dl_job_t *slot = &s_dl_job[idx];
    if (slot->state != DL_IDLE) {
        ESP_LOGW(LORA_DL_TAG, "[DL] job %lu for '%s' (%s) replaced by job %lu",
                 (unsigned long)slot->id, dev->device_name, k_dl_state_name[slot->state], (unsigned long)j.id);
        dl_disarm_if(idx);
    }
    *slot = j;

    char hex[2 * LORA_DL_MAX_PAYLOAD + 1];
    dl_hex(j.payload, j.len, hex, sizeof(hex));
    ESP_LOGI(LORA_DL_TAG, "[DL] job %lu '%s' (0x%08lX) queued%s: FPort %u, %u bytes %s, %s, key %s, attempts %u, "
             "RX1 %u ms, preamble %u, %d dBm, FCntDown %lu (stored %lu%s)%s - waiting for the next direct uplink",
             (unsigned long)j.id, dev->device_name, (unsigned long)dev->dev_addr, reaction ? " by reaction" : "",
             j.fport, j.len, hex, j.confirmed ? "confirmed" : "unconfirmed", k_dl_key_name[j.key_mode],
             j.max_attempts, j.rx1_delay_ms, j.preamble, j.power_dbm, (unsigned long)j.use_fcnt,
             (unsigned long)dev->fcnt_down, j.fcnt16 ? ", 16-bit" : "",
             j.guess_enabled ? ", counter search on 2 failures" : "");

    /* Announce the intent to the mesh so another node downlinking to the same sensor holds back
     * (DL_ANNOUNCE, §3.2 stage 3). Clear any foreign hold left from an earlier round for this device. */
    s_dl_hold[idx].active = false;
    if (g_rf_cfg.mesh.enabled) {
        uint32_t iv = dev->report_interval_sec ? dev->report_interval_sec : 300;
        uint32_t ttl = iv * 2;
        if (ttl < LORA_DL_ANNOUNCE_TTL_MIN) ttl = LORA_DL_ANNOUNCE_TTL_MIN;
        if (ttl > LORA_DL_ANNOUNCE_TTL_MAX) ttl = LORA_DL_ANNOUNCE_TTL_MAX;
        uint32_t now_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
        if (enqueue_announce(dev->dev_addr, slot->prio, (uint16_t)ttl, now_ms + 100 + (esp_random() % 300))) {
            slot->announce_ms = now_ms;
        }
    }
    return true;
}

static void dl_cancel(const char *device) {
    bool all = (strcasecmp(device, "all") == 0);
    int only = all ? -1 : dl_find_device(device);
    if (!all && only < 0) {
        ESP_LOGW(LORA_DL_TAG, "[DL] cancel: unknown device '%s'", device);
        return;
    }
    unsigned n = 0;
    for (uint8_t i = 0; i < g_device_count; i++) {
        if ((!all && i != only) || s_dl_job[i].state == DL_IDLE) continue;
        ESP_LOGI(LORA_DL_TAG, "[DL] job %lu '%s' cancelled (%s, %u of %u attempts sent)",
                 (unsigned long)s_dl_job[i].id, g_devices[i].device_name, k_dl_state_name[s_dl_job[i].state],
                 s_dl_job[i].attempts, s_dl_job[i].max_attempts);
        dl_disarm_if(i);
        s_dl_job[i].state = DL_IDLE;
        n++;
    }
    if (n == 0) ESP_LOGI(LORA_DL_TAG, "[DL] cancel '%s': no pending job", device);
}

static void dl_log_status(void) {
    unsigned n = 0;
    for (uint8_t i = 0; i < g_device_count; i++) {
        const dl_job_t *j = &s_dl_job[i];
        if (j->state == DL_IDLE) continue;
        char hex[2 * LORA_DL_MAX_PAYLOAD + 1];
        dl_hex(j->payload, j->len, hex, sizeof(hex));
        ESP_LOGI(LORA_DL_TAG, "[DL] job %lu '%s': %s, FPort %u, %s, %s, attempts %u/%u, last uplink FCnt %lu, "
                 "last FCntDown %lu",
                 (unsigned long)j->id, g_devices[i].device_name, k_dl_state_name[j->state], j->fport, hex,
                 j->confirmed ? "confirmed" : "unconfirmed", j->attempts, j->max_attempts,
                 (unsigned long)j->last_fcnt_up, (unsigned long)j->last_fcnt_down);
        n++;
    }
    if (n == 0) ESP_LOGI(LORA_DL_TAG, "[DL] no downlink jobs");
}

/* Takes over a console request (LoRa task) */
static void dl_take_request(void) {
    if (!__atomic_load_n(&s_dl_req_pending, __ATOMIC_ACQUIRE)) return;
    lora_dl_request_t req = s_dl_req;
    dl_op_t op = s_dl_req_op;
    __atomic_store_n(&s_dl_req_pending, false, __ATOMIC_RELEASE);
    switch (op) {
    case DL_OP_SEND:   dl_create_job(&req, false); break;
    case DL_OP_CANCEL: dl_cancel(req.device); break;
    case DL_OP_STATUS: dl_log_status(); break;
    case DL_OP_SETCOUNTER: {
        int idx = dl_find_device(req.device);
        if (idx < 0) {
            ESP_LOGW(LORA_DL_TAG, "[DL] fcntset: unknown device '%s'", req.device);
            break;
        }
        lora_device_config_t *dev = &g_devices[idx];
        dev->fcnt_down = req.fcnt_down;   /* explicit set (forces the value, up or down) */
        if (rp2040_send_set_fcnt_down(dev->dev_addr, req.fcnt_down) == 0) {
            ESP_LOGI(LORA_DL_TAG, "[DL] '%s': downlink counter set to %lu and persisted to SD",
                     dev->device_name, (unsigned long)req.fcnt_down);
        } else {
            ESP_LOGW(LORA_DL_TAG, "[DL] '%s': counter set to %lu in RAM, SD persist failed",
                     dev->device_name, (unsigned long)req.fcnt_down);
        }
        break;
    }
    }
}

/* Decoder reaction matched an uplink: a job answering this very uplink (unless one is pending) */
static void dl_job_from_reaction(int idx) {
    const lora_device_config_t *dev = &g_devices[idx];
    if (s_dl_job[idx].state != DL_IDLE) {
        ESP_LOGI(LORA_DL_TAG, "[DL] reaction of '%s' skipped: job %lu pending", dev->device_name,
                 (unsigned long)s_dl_job[idx].id);
        return;
    }
    lora_dl_request_t r;
    lora_model_dl_request_init(&r);
    snprintf(r.device, sizeof(r.device), "%08lX", (unsigned long)dev->dev_addr);
    r.fport = dev->reaction.target_fport;
    r.fport_set = true;
    r.len = (dev->reaction.payload_len <= sizeof(dev->reaction.payload_bytes)) ? dev->reaction.payload_len : 0;
    memcpy(r.payload, dev->reaction.payload_bytes, r.len);
    r.retries = dev->reaction.max_retries;
    dl_create_job(&r, true);
}

/* Persist this device's downlink counter (highest wins) to the SD card via the RP2040, so it
 * survives a reboot. Each sensor has its own counter. */
static void dl_persist_counter(int idx, uint32_t fcnt_down) {
    lora_device_config_t *dev = &g_devices[idx];
    uint32_t v = dev->downlink.fcnt16 ? fcnt_down : (fcnt_down > dev->fcnt_down ? fcnt_down : dev->fcnt_down);
    if (v == dev->fcnt_down) return;
    dev->fcnt_down = v;
    if (rp2040_send_set_fcnt_down(dev->dev_addr, v) == 0) {
        ESP_LOGI(LORA_DL_TAG, "[DL] '%s': stored downlink counter %lu (persisted to SD)",
                 dev->device_name, (unsigned long)v);
    } else {
        ESP_LOGW(LORA_DL_TAG, "[DL] '%s': could not persist downlink counter %lu to SD",
                 dev->device_name, (unsigned long)v);
    }
}

/* After a no-ACK: decide whether to retry (true) or give the job up (false). Starts / advances the
 * counter search when enabled. */
static bool dl_after_noack(dl_job_t *j, const lora_device_config_t *dev) {
    if (!j->guessing) {
        if (j->guess_enabled && j->attempts >= LORA_DL_GUESS_AFTER) {
            j->guessing = true;
            j->guess_val = ((dev->fcnt_down / LORA_DL_GUESS_SPACING) + 1) * LORA_DL_GUESS_SPACING;
            j->guess_tries = 0;
            ESP_LOGW(LORA_DL_TAG, "[DL] job %lu '%s': %u attempts with the stored counter got no ACK - "
                     "starting counter search at %lu (step %lu, %u tries each, ceiling %lu)",
                     (unsigned long)j->id, dev->device_name, j->attempts, (unsigned long)j->guess_val,
                     LORA_DL_GUESS_SPACING, LORA_DL_GUESS_TRIES,
                     dev->downlink.fcnt16 ? 65535UL : LORA_DL_GUESS_MAX);
            return true;
        }
        if (j->attempts >= j->max_attempts) {
            ESP_LOGW(LORA_DL_TAG, "[DL] job %lu '%s': FAILED - no ACK after %u attempts",
                     (unsigned long)j->id, dev->device_name, j->attempts);
            return false;
        }
        return true;
    }
    /* Already searching: next candidate after LORA_DL_GUESS_TRIES sends at the current one */
    if (++j->guess_tries >= LORA_DL_GUESS_TRIES) {
        j->guess_val += LORA_DL_GUESS_SPACING;
        j->guess_tries = 0;
        uint32_t ceiling = dev->downlink.fcnt16 ? 65535UL : LORA_DL_GUESS_MAX;
        if (j->guess_val > ceiling) {
            ESP_LOGW(LORA_DL_TAG, "[DL] job %lu '%s': FAILED - counter search reached the ceiling %lu with no ACK. "
                     "The sensor likely needs a factory reset / ToolBox to reset its downlink counter.",
                     (unsigned long)j->id, dev->device_name, (unsigned long)ceiling);
            return false;
        }
    }
    return true;
}

/**
 * @brief A direct uplink of device idx was decoded: evaluates the ACK of a confirmed downlink and
 *        arms the RX1 answer of a waiting job. mic_ok: the keys are proven for this frame.
 */
static void dl_on_uplink(int idx, const lorawan_uplink_hdr_t *h, uint32_t fcnt32, bool mic_ok) {
    dl_job_t *j = &s_dl_job[idx];
    const lora_device_config_t *dev = &g_devices[idx];
    bool ack = (h->fctrl & 0x20) != 0;

    if (j->state == DL_WAIT_ACK) {
        if (ack) {
            ESP_LOGI(LORA_DL_TAG, "[DL] job %lu '%s': ACK in uplink FCnt %lu - delivered (FCntDown %lu%s)",
                     (unsigned long)j->id, dev->device_name, (unsigned long)fcnt32,
                     (unsigned long)j->last_fcnt_down, j->guessing ? ", found by counter search" : "");
            dl_persist_counter(idx, j->last_fcnt_down);
            j->state = DL_IDLE;
            return;
        }
        ESP_LOGW(LORA_DL_TAG, "[DL] job %lu '%s': no ACK in uplink FCnt %lu (%s)",
                 (unsigned long)j->id, dev->device_name, (unsigned long)fcnt32,
                 j->guessing ? "counter search" : "stored counter");
        if (!dl_after_noack(j, dev)) {
            j->state = DL_IDLE;
            return;
        }
        j->state = DL_WAIT_UPLINK;
    } else if (ack) {
        ESP_LOGI(LORA_DL_TAG, "[DL] '%s': uplink FCnt %lu carries an ACK, but no confirmed downlink of this node "
                 "is pending (answer to another sender?)", dev->device_name, (unsigned long)fcnt32);
    }
    if (j->state != DL_WAIT_UPLINK) return;

    if (!mic_ok) {
        ESP_LOGW(LORA_DL_TAG, "[DL] job %lu '%s': uplink FCnt %lu not MIC-verified - no answer",
                 (unsigned long)j->id, dev->device_name, (unsigned long)fcnt32);
        return;
    }
    /* DL_ANNOUNCE hold: another node won the coordination for this sensor - let it answer first. */
    if (s_dl_hold[idx].active) {
        uint32_t now_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
        if ((int32_t)(s_dl_hold[idx].until_ms - now_ms) > 0) {
            ESP_LOGI(LORA_DL_TAG, "[DL] job %lu '%s': held - node 0x%04X announced a downlink (prio %u) and won; "
                     "waiting for a later uplink", (unsigned long)j->id, dev->device_name,
                     s_dl_hold[idx].src, s_dl_hold[idx].prio);
            return;
        }
        s_dl_hold[idx].active = false;   /* intent lifetime lapsed */
    }
    if (s_dl_tx.armed) {
        ESP_LOGW(LORA_DL_TAG, "[DL] job %lu '%s': another downlink is armed - waits for the next uplink",
                 (unsigned long)j->id, dev->device_name);
        return;
    }
    if (s_diag_mode == RF_DIAG_SCAN || s_freq_override_hz != 0) {
        ESP_LOGW(LORA_DL_TAG, "[DL] job %lu '%s': off-channel RF diagnostics active - waits for the next uplink",
                 (unsigned long)j->id, dev->device_name);
        return;
    }
    int64_t since_end_us = esp_timer_get_time() - s_rxdone_us;
    if (since_end_us < 0 || since_end_us > LORA_DL_MAX_PROCESSING_US) {
        ESP_LOGW(LORA_DL_TAG, "[DL] job %lu '%s': uplink end time unknown (%lld ms ago) - waits for the next uplink",
                 (unsigned long)j->id, dev->device_name, (long long)(since_end_us / 1000));
        return;
    }
    bool plain;
    const uint8_t *key = dl_job_key(dev, j, &plain);
    if (!key && !plain) {
        ESP_LOGE(LORA_DL_TAG, "[DL] job %lu '%s': key %s missing after a config reload - job dropped",
                 (unsigned long)j->id, dev->device_name, k_dl_key_name[j->key_mode]);
        j->state = DL_IDLE;
        return;
    }

    /* PHYPayload: MHDR | DevAddr | FCtrl | FCnt | FPort | FRMPayload | MIC (LoRaWAN 1.0.x, no FOpts).
     * FCntDown is this node's own counter (search candidate while guessing), always the full 32-bit
     * value for MIC / encryption; only the low 16 bits go on air. */
    uint32_t fcnt_down = j->guessing ? j->guess_val : j->use_fcnt;
    if (j->fcnt16) fcnt_down &= 0xFFFF;
    uint8_t *f = s_dl_tx.frame;
    f[0] = j->confirmed ? 0xA0 : 0x60;                         /* Confirmed / Unconfirmed Data Down */
    memcpy(&f[1], &dev->dev_addr, 4);
    f[5] = ((h->mhdr & 0xE0) == LORAWAN_MTYPE_CONF_UP) ? 0x20 : 0x00;  /* ACK a confirmed uplink */
    uint16_t f16 = (uint16_t)(fcnt_down & 0xFFFF);
    memcpy(&f[6], &f16, 2);
    f[8] = j->fport;
    if (plain) {
        memcpy(&f[9], j->payload, j->len);
    } else {
        lorawan_cipher_payload(key, dev->dev_addr, 0x01, fcnt_down, j->payload, j->len, &f[9]);
    }
    size_t msg_len = 9 + j->len;
    if (!lorawan_calculate_mic(dev->nwk_skey, dev->dev_addr, 0x01, fcnt_down, f, msg_len, &f[msg_len])) {
        ESP_LOGE(LORA_DL_TAG, "[DL] job %lu '%s': MIC computation failed - waits for the next uplink",
                 (unsigned long)j->id, dev->device_name);
        return;
    }
    s_dl_tx.len = (uint8_t)(msg_len + 4);
    s_dl_tx.dev_idx = (uint8_t)idx;
    s_dl_tx.uplink_end_us = s_rxdone_us;
    s_dl_tx.rxdone_window_us = s_rxdone_window_us;
    s_dl_tx.target_us = s_rxdone_us + (int64_t)j->rx1_delay_ms * 1000;
    s_dl_tx.preamble = j->preamble;
    s_dl_tx.power_dbm = j->power_dbm;
    s_dl_tx.armed = true;

    if (!j->guessing) j->attempts++;
    j->last_fcnt_up = fcnt32;
    j->last_fcnt_down = fcnt_down;
    j->state = DL_ARMED;

    char phase[48];
    if (j->guessing) snprintf(phase, sizeof(phase), "counter search, try %u/%u", j->guess_tries + 1, LORA_DL_GUESS_TRIES);
    else snprintf(phase, sizeof(phase), "attempt %u/%u", j->attempts, j->max_attempts);
    char hex[2 * (13 + LORA_DL_MAX_PAYLOAD) + 1];
    dl_hex(f, s_dl_tx.len, hex, sizeof(hex));
    ESP_LOGI(LORA_DL_TAG, "[DL] job %lu '%s': %s answers uplink FCnt %lu in RX1 (+%u ms): MHDR 0x%02X, "
             "FCtrl 0x%02X, FCntDown %lu, FPort %u, %u bytes on air ~%lu ms | %s",
             (unsigned long)j->id, dev->device_name, phase, (unsigned long)fcnt32,
             j->rx1_delay_ms, f[0], f[5], (unsigned long)fcnt_down, j->fport, s_dl_tx.len,
             (unsigned long)(lora_airtime_us(s_dl_tx.len, j->preamble, false) / 1000), hex);
}

/* Uplink of a device with a job arrived only via P2P: no RX1 timing, no FCtrl (ACK) visible */
static void dl_on_p2p_uplink(int idx, uint16_t fcnt16) {
    const dl_job_t *j = &s_dl_job[idx];
    if (j->state != DL_WAIT_UPLINK && j->state != DL_WAIT_ACK) return;
    ESP_LOGW(LORA_DL_TAG, "[DL] job %lu '%s': uplink FCnt %u received only via P2P - %s",
             (unsigned long)j->id, g_devices[idx].device_name, fcnt16,
             (j->state == DL_WAIT_UPLINK) ? "no RX1 answer possible, waiting" : "its ACK bit is not visible");
}

/* Withdraw our armed RX1 answer when another node claims the same sensor. Unused in stage 1 (v2
 * drops the v1 CLAIM); kept for the v2 DL_ANNOUNCE coordination (OVERVIEW_DATAFLOW §3.2, stage 3). */
static void dl_on_foreign_claim(uint32_t dev_addr) __attribute__((unused));
static void dl_on_foreign_claim(uint32_t dev_addr) {
    int idx = dl_find_device_by_addr(dev_addr);
    if (idx < 0 || !s_dl_tx.armed || s_dl_tx.dev_idx != (uint8_t)idx) return;
    dl_job_t *j = &s_dl_job[idx];
    s_dl_tx.armed = false;
    if (j->attempts > 0) j->attempts--;
    j->state = DL_WAIT_UPLINK;
    ESP_LOGW(LORA_DL_TAG, "[DL] job %lu '%s': CLAIM of another node for this sensor - RX1 answer withdrawn, "
             "retried with the next uplink", (unsigned long)j->id, g_devices[idx].device_name);
}

/**
 * @brief Sends an armed downlink exactly at its RX1 target (LoRa task). Prepares the radio
 *        LORA_DL_PREPARE_US ahead (receiver off from then on), waits, then only SetTx is left.
 */
static void dl_tx_service(uint32_t now_ms) {
    if (!s_dl_tx.armed || g_tx_in_progress) return;
    dl_job_t *j = &s_dl_job[s_dl_tx.dev_idx];
    const char *name = g_devices[s_dl_tx.dev_idx].device_name;
    int64_t now = esp_timer_get_time();
    if (now > s_dl_tx.target_us + LORA_DL_LATE_US) {
        ESP_LOGW(LORA_DL_TAG, "[DL] job %lu '%s': RX1 missed (%lld ms late) - retried with the next uplink",
                 (unsigned long)j->id, name, (long long)((now - s_dl_tx.target_us) / 1000));
        s_dl_tx.armed = false;
        if (j->state == DL_ARMED) {
            if (j->attempts > 0) j->attempts--;
            j->state = DL_WAIT_UPLINK;
        }
        return;
    }
    if (now < s_dl_tx.target_us - LORA_DL_PREPARE_US) return;
    if (s_diag_mode == RF_DIAG_SCAN || s_freq_override_hz != 0) {
        /* tuned to a foreign frequency since the downlink was armed: never send there */
        ESP_LOGW(LORA_DL_TAG, "[DL] job %lu '%s': off-channel RF diagnostics started - RX1 answer withdrawn, "
                 "retried with the next uplink", (unsigned long)j->id, name);
        s_dl_tx.armed = false;
        if (j->attempts > 0) j->attempts--;
        j->state = DL_WAIT_UPLINK;
        return;
    }

    /* Prepare: the receiver stops here; TxDone brings it back (OnTxDone) */
    g_tx_in_progress = true;
    s_tx_start_ms = now_ms;
    s_rx_busy = false;
    uint8_t bw_idx = 0;
    if (g_rf_cfg.rf_bandwidth_khz >= 500) bw_idx = 2;
    else if (g_rf_cfg.rf_bandwidth_khz >= 250) bw_idx = 1;
    uint8_t cr = g_rf_cfg.rf_coding_rate;
    if (cr > 4) cr = cr - 4;
    Radio.SetTxConfig(MODEM_LORA, s_dl_tx.power_dbm, 0, bw_idx, g_rf_cfg.rf_spreading_factor, cr,
                      s_dl_tx.preamble, false,
                      false,       /* LoRaWAN downlinks carry no payload CRC */
                      0, 0,
                      true,        /* inverted IQ */
                      3000);
    SX126xSetDioIrqParams(IRQ_TX_DONE | IRQ_RX_TX_TIMEOUT, IRQ_TX_DONE | IRQ_RX_TX_TIMEOUT,
                          IRQ_RADIO_NONE, IRQ_RADIO_NONE);
    SX126x.PacketParams.Params.LoRa.PayloadLength = s_dl_tx.len;
    SX126xSetPacketParams(&SX126x.PacketParams);
    SX126xSetPayload(s_dl_tx.frame, s_dl_tx.len);
    SX126xSetStandby(STDBY_XOSC);   /* oscillator / TCXO keeps running: SetTx starts without wake-up delay */
    int64_t prepared_us = esp_timer_get_time();

    /* Wait: sleep in ticks, spin the last LORA_DL_SPIN_US at raised priority */
    int64_t fire_at = s_dl_tx.target_us - LORA_DL_SETTX_LEAD_US;
    while (fire_at - esp_timer_get_time() > LORA_DL_SPIN_US) {
        vTaskDelay(1);
    }
    UBaseType_t prio = uxTaskPriorityGet(NULL);
    vTaskPrioritySet(NULL, configMAX_PRIORITIES - 2);
    while (esp_timer_get_time() < fire_at) {
    }
    int64_t t0 = esp_timer_get_time();
    SX126xSetTx(0);
    int64_t t1 = esp_timer_get_time();
    vTaskPrioritySet(NULL, prio);

    s_dl_tx.armed = false;
    s_rfd.tx++;
    j->state = j->confirmed ? DL_WAIT_ACK : DL_IDLE;
    /* Unconfirmed: no ACK ever comes, so advance (and persist) the counter now; a confirmed job
     * persists only once its ACK proves the sensor accepted the value. */
    if (!j->confirmed) dl_persist_counter((int)s_dl_tx.dev_idx, j->last_fcnt_down);
    int64_t at_us = t1 - s_dl_tx.uplink_end_us;
    ESP_LOGI(LORA_DL_TAG, "[DL] job %lu '%s': TX at uplink end + %lld.%03lld ms (target %u ms, %+lld us; SetTx call "
             "%lld us, prepared %lld ms ahead, uplink end +-%lu us), airtime %lu ms - %s",
             (unsigned long)j->id, name, (long long)(at_us / 1000), (long long)(at_us % 1000), j->rx1_delay_ms,
             (long long)(t1 - s_dl_tx.target_us), (long long)(t1 - t0), (long long)((t1 - prepared_us) / 1000),
             (unsigned long)(s_dl_tx.rxdone_window_us / 2),
             (unsigned long)(lora_airtime_us(s_dl_tx.len, s_dl_tx.preamble, false) / 1000),
             j->confirmed ? "ACK expected in the next uplink" : "unconfirmed, no delivery proof");
}

/* ── P2P mesh format v2 (OVERVIEW_DATAFLOW §3.2) ───────────────────────────
 * One shared key: g_rf_cfg.mesh.aes_key (lora_globals.json p2p_mesh.aes_key). Every v2 frame is
 * MAC'd (4-byte truncated AES-CMAC) and, for a RETRANSMIT, its TLV is AES-CTR encrypted with that
 * key. A v2 node ignores v1 frames and vice versa (different first byte). */
#define P2P_V2_MAGIC        0xC5
#define P2P_V2_VERSION      0x2
#define P2P_V2_T_RETRANSMIT 0x1
#define P2P_V2_T_ANNOUNCE   0x2
#define P2P_V2_T_TIME       0x3
#define P2P_V2_T_NEIGHBOUR  0x4
#define P2P_V2_T_CLAIM      0x5
#define P2P_V2_HDR_LEN      6
#define P2P_V2_MAC_LEN      4
#define P2P_V2_RTX_BODY     20   /* DevAddr(4)+FCnt32(4)+FPort(1)+TTL(1)+UTC(4)+FCntDown(4)+TlvLen(1) = 19; +hdr = 25 offset for TLV */

/* NEIGHBOUR beacon cadence: one every ~5 min with up to ~1 min of jitter so nodes do not lock step */
#define LORA_NEIGH_BCAST_PERIOD_MS (5UL * 60UL * 1000UL)
#define LORA_NEIGH_BCAST_JITTER_MS (60UL * 1000UL)

/* This node's 16-bit mesh id (SRC). device_id "AUTO" in lora_globals.json → low 16 bits of the MAC. */
static uint16_t p2p_node_id(void) {
    static uint16_t id = 0;
    if (id == 0) {
        uint8_t mac[6] = {0};
        esp_read_mac(mac, ESP_MAC_WIFI_STA);
        id = (uint16_t)((mac[4] << 8) | mac[5]);
        if (id == 0) id = 1;
    }
    return id;
}

uint16_t lora_model_own_node_id(void) { return p2p_node_id(); }

/* AES-CTR of the TLV with the shared mesh key; nonce from (dev_addr, 32-bit fcnt) → never repeats */
static void lora_mesh_cipher_v2(const uint8_t *key, uint32_t dev_addr, uint32_t fcnt32,
                                const uint8_t *input, size_t size, uint8_t *output) {
    if (!key || !input || !output || size == 0) return;
    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    mbedtls_aes_setkey_enc(&aes, key, 128);
    uint8_t a[16] = {0}, s[16] = {0};
    a[0] = 0x4D; /* 'M' for Mesh */
    memcpy(&a[1], &dev_addr, 4);
    memcpy(&a[5], &fcnt32, 4);
    size_t nb = (size + 15) / 16;
    for (size_t b = 0; b < nb; b++) {
        a[15] = (uint8_t)(b + 1);
        mbedtls_aes_crypt_ecb(&aes, MBEDTLS_AES_ENCRYPT, a, s);
        size_t n = (size - b * 16 >= 16) ? 16 : (size - b * 16);
        for (size_t i = 0; i < n; i++) output[b * 16 + i] = input[b * 16 + i] ^ s[i];
    }
    mbedtls_aes_free(&aes);
}

/* 4-byte truncated AES-CMAC over the whole frame (header + body) with the shared mesh key */
static bool p2p_v2_mac(const uint8_t *key, const uint8_t *buf, size_t len, uint8_t *out4) {
    const mbedtls_cipher_info_t *ci = mbedtls_cipher_info_from_type(MBEDTLS_CIPHER_AES_128_ECB);
    uint8_t mac[16] = {0};
    if (mbedtls_cipher_cmac(ci, key, 128, buf, len, mac) != 0) return false;
    memcpy(out4, mac, 4);
    return true;
}

/* Builds a v2 RETRANSMIT into out (>= 29 + tlv_len bytes); returns the length or 0 on error */
static size_t p2p_v2_build_retransmit(uint8_t *out, uint32_t dev_addr, uint32_t fcnt32, uint8_t fport,
                                      uint8_t ttl, uint32_t fcnt_down, uint32_t utc,
                                      const uint8_t *raw_tlv, size_t tlv_len) {
    if (tlv_len == 0 || tlv_len > 200) return 0;
    out[0] = P2P_V2_MAGIC;
    out[1] = (uint8_t)((P2P_V2_VERSION << 4) | P2P_V2_T_RETRANSMIT);
    uint16_t src = p2p_node_id();
    uint16_t net = g_rf_cfg.mesh.network_id;
    memcpy(&out[2], &src, 2);
    memcpy(&out[4], &net, 2);
    memcpy(&out[6], &dev_addr, 4);
    memcpy(&out[10], &fcnt32, 4);
    out[14] = fport;
    out[15] = ttl & 0x0F;
    memcpy(&out[16], &utc, 4);
    memcpy(&out[20], &fcnt_down, 4);
    out[24] = (uint8_t)tlv_len;
    lora_mesh_cipher_v2(g_rf_cfg.mesh.aes_key, dev_addr, fcnt32, raw_tlv, tlv_len, &out[25]);
    size_t body_end = 25 + tlv_len;
    uint8_t mac[4];
    if (!p2p_v2_mac(g_rf_cfg.mesh.aes_key, out, body_end, mac)) return 0;
    memcpy(&out[body_end], mac, 4);
    return body_end + P2P_V2_MAC_LEN;
}

void lora_model_test_inject_retransmit(uint32_t dev_addr, uint32_t fcnt32, uint8_t fport, uint8_t ttl,
                                       uint32_t fcnt_down, const uint8_t *tlv, size_t tlv_len, bool corrupt_mac) {
    if (!tlv || tlv_len == 0 || tlv_len > 200) return;
    uint8_t buf[256];
    uint32_t utc = (uint32_t)time(NULL);
    if (utc < 1700000000) utc = 0;
    size_t len = p2p_v2_build_retransmit(buf, dev_addr, fcnt32, fport, (ttl == 0) ? 1 : ttl, fcnt_down, utc, tlv, tlv_len);
    /* ttl is clamped to >=1 only for the frame itself; the caller still passes the wanted ttl above.
     * (p2p_v2_build_retransmit stores ttl&0x0F; ttl 0 would be meaningless for a retransmit.) */
    if (len == 0 || len > sizeof(s_test_rx_buf)) {
        ESP_LOGW(TAG, "[P2P-TEST] build failed (key set? tlv_len %u)", (unsigned)tlv_len);
        return;
    }
    if (corrupt_mac) buf[len - 1] ^= 0xFF;
    memcpy(s_test_rx_buf, buf, len);
    s_test_rx_len = (uint16_t)len;   /* set last: the LoRa task reads the buffer once this is non-zero */
    ESP_LOGI(TAG, "[P2P-TEST] queued a %u-byte v2 RETRANSMIT (DevAddr 0x%08lX, FCnt %lu, TTL %u, FCntDown %lu%s) "
             "for the RX path", (unsigned)len, (unsigned long)dev_addr, (unsigned long)fcnt32, ttl,
             (unsigned long)fcnt_down, corrupt_mac ? ", MAC corrupted" : "");
}

/* ── NEIGHBOUR beacon (type 0x4): "these are the sensors I hear directly, at this RSSI/SNR" ─────
 * Body: Count(1) · Count × { DevAddr(4) · Rssi(int8) · Snr(int8) }. Bounded so one beacon stays
 * within a single SF10 frame. */
#define P2P_V2_NEIGH_ENTRY_LEN   6
#define P2P_V2_NEIGH_MAX_ENTRIES 20

static size_t p2p_v2_build_neighbour(uint8_t *out, uint16_t src, const uint8_t *entries, uint8_t count) {
    if (count == 0 || count > P2P_V2_NEIGH_MAX_ENTRIES) return 0;
    out[0] = P2P_V2_MAGIC;
    out[1] = (uint8_t)((P2P_V2_VERSION << 4) | P2P_V2_T_NEIGHBOUR);
    uint16_t net = g_rf_cfg.mesh.network_id;
    memcpy(&out[2], &src, 2);
    memcpy(&out[4], &net, 2);
    out[6] = count;
    memcpy(&out[7], entries, (size_t)count * P2P_V2_NEIGH_ENTRY_LEN);
    size_t body_end = 7 + (size_t)count * P2P_V2_NEIGH_ENTRY_LEN;
    uint8_t mac[4];
    if (!p2p_v2_mac(g_rf_cfg.mesh.aes_key, out, body_end, mac)) return 0;
    memcpy(&out[body_end], mac, 4);
    return body_end + P2P_V2_MAC_LEN;
}

void lora_model_test_inject_neighbour(uint16_t src_node, const uint8_t *entries, uint8_t count,
                                      bool corrupt_mac) {
    if (!entries || count == 0 || count > P2P_V2_NEIGH_MAX_ENTRIES) return;
    uint8_t buf[256];
    size_t len = p2p_v2_build_neighbour(buf, src_node, entries, count);
    if (len == 0 || len > sizeof(s_test_rx_buf)) {
        ESP_LOGW(TAG, "[P2P-TEST] neighbour build failed (key set? %u entries)", count);
        return;
    }
    if (corrupt_mac) buf[len - 1] ^= 0xFF;
    memcpy(s_test_rx_buf, buf, len);
    s_test_rx_len = (uint16_t)len;
    ESP_LOGI(TAG, "[P2P-TEST] queued a %u-byte v2 NEIGHBOUR beacon (src 0x%04X, %u entries%s) for the RX path",
             (unsigned)len, src_node, count, corrupt_mac ? ", MAC corrupted" : "");
}

/* Serialize our own direct-reception entries (src == self) and enqueue a NEIGHBOUR beacon.
 * Runs in the LoRa task (TX queue owner). Returns false if we hear nothing directly yet. */
static bool enqueue_neighbour_beacon(uint32_t target_ts_ms) {
    if (!g_rf_cfg.mesh.enabled) return false;
    uint16_t self = p2p_node_id();
    uint8_t entries[P2P_V2_NEIGH_MAX_ENTRIES * P2P_V2_NEIGH_ENTRY_LEN];
    uint8_t count = 0;
    for (size_t i = 0; i < s_neighbour_count && count < P2P_V2_NEIGH_MAX_ENTRIES; i++) {
        if (!s_neighbour_table[i].valid || s_neighbour_table[i].src_node != self) continue;
        uint32_t da = s_neighbour_table[i].dev_addr;
        int16_t r = s_neighbour_table[i].last_rssi;
        int8_t  r8 = (r < -128) ? -128 : ((r > 127) ? 127 : (int8_t)r);
        memcpy(&entries[count * P2P_V2_NEIGH_ENTRY_LEN], &da, 4);
        entries[count * P2P_V2_NEIGH_ENTRY_LEN + 4] = (uint8_t)r8;
        entries[count * P2P_V2_NEIGH_ENTRY_LEN + 5] = (uint8_t)s_neighbour_table[i].last_snr;
        count++;
    }
    if (count == 0) return false;

    int slot = -1;
    for (size_t i = 0; i < MAX_TX_QUEUE_SIZE; i++) {
        if (!g_tx_queue[i].valid) { slot = (int)i; break; }
    }
    if (slot < 0) return false;

    lora_tx_frame_t *frame = &g_tx_queue[slot];
    memset(frame, 0, sizeof(lora_tx_frame_t));
    size_t len = p2p_v2_build_neighbour(frame->raw_payload, self, entries, count);
    if (len == 0) return false;
    frame->payload_len = (uint8_t)len;
    frame->target_timestamp_ms = target_ts_ms;
    frame->iq_inverted = false;
    frame->tx_power_dbm = 14;
    frame->msg_type = TX_TYPE_P2P_NEIGHBOUR;
    frame->valid = true;
    ESP_LOGI(TAG, "Enqueued P2P v2 NEIGHBOUR beacon (%u sensor%s heard directly, %u bytes)",
             count, (count == 1) ? "" : "s", (unsigned)len);
    return true;
}

/* ── DL_ANNOUNCE (type 0x2): "I intend a downlink to this sensor" ────────────
 * Body: DevAddr(4) · Prio(1) · TtlSec(2). No body encryption; header + CMAC only. */
static size_t p2p_v2_build_announce(uint8_t *out, uint16_t src, uint32_t dev_addr, uint8_t prio, uint16_t ttl_sec) {
    out[0] = P2P_V2_MAGIC;
    out[1] = (uint8_t)((P2P_V2_VERSION << 4) | P2P_V2_T_ANNOUNCE);
    uint16_t net = g_rf_cfg.mesh.network_id;
    memcpy(&out[2], &src, 2);
    memcpy(&out[4], &net, 2);
    memcpy(&out[6], &dev_addr, 4);
    out[10] = prio;
    memcpy(&out[11], &ttl_sec, 2);
    size_t body_end = 13;
    uint8_t mac[4];
    if (!p2p_v2_mac(g_rf_cfg.mesh.aes_key, out, body_end, mac)) return 0;
    memcpy(&out[body_end], mac, 4);
    return body_end + P2P_V2_MAC_LEN;   /* 17 bytes */
}

static bool enqueue_announce(uint32_t dev_addr, uint8_t prio, uint16_t ttl_sec, uint32_t target_ms) {
    if (!g_rf_cfg.mesh.enabled) return false;
    int slot = -1;
    for (size_t i = 0; i < MAX_TX_QUEUE_SIZE; i++) {
        if (!g_tx_queue[i].valid) { slot = (int)i; break; }
    }
    if (slot < 0) return false;
    lora_tx_frame_t *frame = &g_tx_queue[slot];
    memset(frame, 0, sizeof(lora_tx_frame_t));
    size_t len = p2p_v2_build_announce(frame->raw_payload, p2p_node_id(), dev_addr, prio, ttl_sec);
    if (len == 0) return false;
    frame->payload_len = (uint8_t)len;
    frame->target_timestamp_ms = target_ms;
    frame->iq_inverted = false;
    frame->tx_power_dbm = 14;
    frame->msg_type = TX_TYPE_P2P_ANNOUNCE;
    frame->dev_addr = dev_addr;
    frame->valid = true;
    ESP_LOGI(TAG, "Enqueued P2P v2 DL_ANNOUNCE for DevAddr 0x%08lX (prio %u, ttl %u s)",
             (unsigned long)dev_addr, prio, ttl_sec);
    return true;
}

void lora_model_test_inject_announce(uint16_t src_node, uint32_t dev_addr, uint8_t prio,
                                     uint16_t ttl_sec, bool corrupt_mac) {
    uint8_t buf[64];
    size_t len = p2p_v2_build_announce(buf, src_node, dev_addr, prio, ttl_sec);
    if (len == 0 || len > sizeof(s_test_rx_buf)) {
        ESP_LOGW(TAG, "[P2P-TEST] announce build failed (key set?)");
        return;
    }
    if (corrupt_mac) buf[len - 1] ^= 0xFF;
    memcpy(s_test_rx_buf, buf, len);
    s_test_rx_len = (uint16_t)len;
    ESP_LOGI(TAG, "[P2P-TEST] queued a %u-byte v2 DL_ANNOUNCE (src 0x%04X, DevAddr 0x%08lX, prio %u, ttl %u%s) for the RX path",
             (unsigned)len, src_node, (unsigned long)dev_addr, prio, ttl_sec, corrupt_mac ? ", MAC corrupted" : "");
}

/* ── CLAIM (type 0x5): "I will retransmit (dev_addr, fcnt32) in this slot" ────
 * Body: DevAddr(4) · FCnt32(4) · Slot(1). No body encryption; header + CMAC only. */
static size_t p2p_v2_build_claim(uint8_t *out, uint16_t src, uint32_t dev_addr, uint32_t fcnt32, uint8_t slot) {
    out[0] = P2P_V2_MAGIC;
    out[1] = (uint8_t)((P2P_V2_VERSION << 4) | P2P_V2_T_CLAIM);
    uint16_t net = g_rf_cfg.mesh.network_id;
    memcpy(&out[2], &src, 2);
    memcpy(&out[4], &net, 2);
    memcpy(&out[6], &dev_addr, 4);
    memcpy(&out[10], &fcnt32, 4);
    out[14] = slot;
    size_t body_end = 15;
    uint8_t mac[4];
    if (!p2p_v2_mac(g_rf_cfg.mesh.aes_key, out, body_end, mac)) return 0;
    memcpy(&out[body_end], mac, 4);
    return body_end + P2P_V2_MAC_LEN;   /* 19 bytes */
}

static bool enqueue_claim(uint32_t dev_addr, uint32_t fcnt32, uint8_t slot, uint32_t target_ms) {
    if (!g_rf_cfg.mesh.enabled) return false;
    int s = -1;
    for (size_t i = 0; i < MAX_TX_QUEUE_SIZE; i++) {
        if (!g_tx_queue[i].valid) { s = (int)i; break; }
    }
    if (s < 0) return false;
    lora_tx_frame_t *frame = &g_tx_queue[s];
    memset(frame, 0, sizeof(lora_tx_frame_t));
    size_t len = p2p_v2_build_claim(frame->raw_payload, p2p_node_id(), dev_addr, fcnt32, slot);
    if (len == 0) return false;
    frame->payload_len = (uint8_t)len;
    frame->target_timestamp_ms = target_ms;
    frame->iq_inverted = false;
    frame->tx_power_dbm = 14;
    frame->msg_type = TX_TYPE_P2P_CLAIM;
    frame->dev_addr = dev_addr;
    frame->trigger_fcnt = (uint16_t)(fcnt32 & 0xFFFF);
    frame->valid = true;
    return true;
}

void lora_model_test_inject_claim(uint16_t src_node, uint32_t dev_addr, uint32_t fcnt32,
                                  uint8_t slot, bool corrupt_mac) {
    uint8_t buf[64];
    size_t len = p2p_v2_build_claim(buf, src_node, dev_addr, fcnt32, slot);
    if (len == 0 || len > sizeof(s_test_rx_buf)) {
        ESP_LOGW(TAG, "[P2P-TEST] claim build failed (key set?)");
        return;
    }
    if (corrupt_mac) buf[len - 1] ^= 0xFF;
    memcpy(s_test_rx_buf, buf, len);
    s_test_rx_len = (uint16_t)len;
    ESP_LOGI(TAG, "[P2P-TEST] queued a %u-byte v2 CLAIM (src 0x%04X, DevAddr 0x%08lX, FCnt %lu, slot %u%s) for the RX path",
             (unsigned)len, src_node, (unsigned long)dev_addr, (unsigned long)fcnt32, slot,
             corrupt_mac ? ", MAC corrupted" : "");
}

bool lora_model_enqueue_retransmit(uint32_t dev_addr, uint32_t fcnt32, uint8_t fport,
                                   uint8_t ttl, uint32_t fcnt_down, const uint8_t *raw_tlv, size_t tlv_len,
                                   uint32_t target_ts_ms) {
    if (!raw_tlv || tlv_len == 0 || ttl == 0 || !g_rf_cfg.mesh.enabled) return false;

    int slot = -1;
    for (size_t i = 0; i < MAX_TX_QUEUE_SIZE; i++) {
        if (!g_tx_queue[i].valid) {
            slot = (int)i;
            break;
        }
    }

    if (slot < 0) {
        ESP_LOGE(TAG, "TX Queue Full! Cannot enqueue P2P Retransmit broadcast.");
        return false;
    }

    lora_tx_frame_t *frame = &g_tx_queue[slot];
    memset(frame, 0, sizeof(lora_tx_frame_t));

    /* Piggyback our UTC only if it is adoptable (tier >= MESH); an ESTIMATED/NONE node sends UTC=0 so
     * peers never adopt a guess (worst case 2). A valid piggyback UTC thus always means "sender has
     * NTP-rooted time", which is why the receiver may adopt it without a provenance byte. */
    uint32_t current_utc = (s_time_tier >= TIME_TIER_MESH) ? (uint32_t)time(NULL) : 0;
    if (current_utc < 1700000000) current_utc = 0;
    else s_last_mesh_utc_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);  /* UTC on the mesh */

    size_t len = p2p_v2_build_retransmit(frame->raw_payload, dev_addr, fcnt32, fport, ttl,
                                         fcnt_down, current_utc, raw_tlv, tlv_len);
    if (len == 0) {
        ESP_LOGE(TAG, "P2P v2 retransmit build failed (DevAddr 0x%08lX, %u B TLV)",
                 (unsigned long)dev_addr, (unsigned)tlv_len);
        return false;
    }

    frame->payload_len = (uint8_t)len;
    frame->target_timestamp_ms = target_ts_ms;
    frame->iq_inverted = false; /* P2P Mesh uses normal IQ */
    frame->tx_power_dbm = 14;
    frame->msg_type = TX_TYPE_P2P_RETRANSMIT;
    frame->dev_addr = dev_addr;
    frame->trigger_fcnt = (uint16_t)(fcnt32 & 0xFFFF);
    frame->valid = true;

    ESP_LOGI(TAG, "Enqueued P2P v2 RETRANSMIT for DevAddr 0x%08lX (FCnt %lu, TTL %u, FCntDown %lu, UTC %lu, "
             "Target %lu ms, %u bytes)",
             (unsigned long)dev_addr, (unsigned long)fcnt32, ttl, (unsigned long)fcnt_down,
             (unsigned long)current_utc, (unsigned long)target_ts_ms, frame->payload_len);
    return true;
}

/* ── Retransmit coordination: CLAIM slot protocol (§3.3) ─────────────────────
 * Replaces the old blind "retransmit 1.5-2.8 s after the uplink" for the direct-decode retransmit
 * (the measured cause of P2P losses: two masters retransmitting the same uplink collided). Per
 * sensor: random slot, listen, CLAIM, listen, CLAIM again, RETRANSMIT. Hearing a foreign CLAIM for
 * the same (DevAddr, FCnt) holds us off; receiving the peer's RETRANSMIT drops ours; if neither
 * happens we send after a timeout. TTL re-propagation of a received retransmit stays a direct
 * enqueue (it is TTL-bounded and dup-checked; routing it here would cancel itself on its trigger). */
#define RTX_SLOT_MS         450    /* one slot: CLAIM airtime + reception + evaluation at SF10 */
#define RTX_SLOT_COUNT      5      /* random slot 0..4 before the first CLAIM */
#define RTX_HELD_TIMEOUT_MS 2500   /* if the claimed frame never arrives, send ours after this */

typedef enum { RTX_IDLE = 0, RTX_CLAIM1, RTX_CLAIM2, RTX_SEND, RTX_HELD } rtx_state_t;
static struct {
    rtx_state_t state;
    uint32_t    dev_addr;
    uint32_t    fcnt32;
    uint16_t    fcnt16;
    uint8_t     fport;
    uint8_t     ttl;
    uint32_t    fcnt_down;
    uint8_t     tlv[200];
    uint8_t     tlv_len;
    uint8_t     slot;
    uint32_t    t_next_ms;
    uint32_t    held_until_ms;
    bool        foreign_claim;
} s_rtx[MAX_LORA_DEVICES];

static void rtx_start(int idx, uint32_t dev_addr, uint32_t fcnt32, uint8_t fport, uint8_t ttl,
                      uint32_t fcnt_down, const uint8_t *tlv, size_t tlv_len) {
    if (idx < 0 || idx >= MAX_LORA_DEVICES || !g_rf_cfg.mesh.enabled) return;
    if (!tlv || tlv_len == 0 || tlv_len > sizeof(s_rtx[0].tlv) || ttl == 0) return;
    if (s_rtx[idx].state != RTX_IDLE && s_rtx[idx].fcnt32 == fcnt32) return;  /* already coordinating this frame */
    uint32_t now_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    s_rtx[idx].state = RTX_CLAIM1;
    s_rtx[idx].dev_addr = dev_addr;
    s_rtx[idx].fcnt32 = fcnt32;
    s_rtx[idx].fcnt16 = (uint16_t)(fcnt32 & 0xFFFF);
    s_rtx[idx].fport = fport;
    s_rtx[idx].ttl = ttl;
    s_rtx[idx].fcnt_down = fcnt_down;
    memcpy(s_rtx[idx].tlv, tlv, tlv_len);
    s_rtx[idx].tlv_len = (uint8_t)tlv_len;
    s_rtx[idx].slot = (uint8_t)(esp_random() % RTX_SLOT_COUNT);
    s_rtx[idx].t_next_ms = now_ms + 100 + (uint32_t)s_rtx[idx].slot * RTX_SLOT_MS;
    s_rtx[idx].held_until_ms = 0;
    s_rtx[idx].foreign_claim = false;
    ESP_LOGI(TAG, "Retransmit coordination for 0x%08lX FCnt %lu: slot %u, first CLAIM in %u ms",
             (unsigned long)dev_addr, (unsigned long)fcnt32, s_rtx[idx].slot,
             (unsigned)(s_rtx[idx].t_next_ms - now_ms));
}

/* A foreign CLAIM for (dev_addr, fcnt32) was heard: yield (hold off) if we have not sent yet. */
static void rtx_on_foreign_claim(uint32_t dev_addr, uint32_t fcnt32, uint16_t src, uint8_t slot) {
    int idx = dl_find_device_by_addr(dev_addr);
    if (idx < 0 || s_rtx[idx].state == RTX_IDLE || s_rtx[idx].fcnt32 != fcnt32) return;
    if (s_rtx[idx].state == RTX_SEND) return;   /* our RETRANSMIT is already queued */
    uint32_t now_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    s_rtx[idx].foreign_claim = true;
    s_rtx[idx].state = RTX_HELD;
    s_rtx[idx].held_until_ms = now_ms + RTX_HELD_TIMEOUT_MS;
    ESP_LOGI(TAG, "Retransmit of 0x%08lX FCnt %lu claimed by node 0x%04X (slot %u) - holding off",
             (unsigned long)dev_addr, (unsigned long)fcnt32, src, slot);
}

/* A peer's RETRANSMIT for (dev_addr, fcnt32) arrived: the mesh already has the frame, drop ours. */
static void rtx_on_retransmit_received(uint32_t dev_addr, uint32_t fcnt32) {
    int idx = dl_find_device_by_addr(dev_addr);
    if (idx < 0 || s_rtx[idx].state == RTX_IDLE || s_rtx[idx].fcnt32 != fcnt32) return;
    ESP_LOGI(TAG, "Retransmit of 0x%08lX FCnt %lu dropped - a peer already relayed it",
             (unsigned long)dev_addr, (unsigned long)fcnt32);
    s_rtx[idx].state = RTX_IDLE;
}

/* Advance all retransmit coordinations (LoRa task); never transmits while the radio is busy. */
static void rtx_service(uint32_t now_ms) {
    for (int i = 0; i < MAX_LORA_DEVICES; i++) {
        if (s_rtx[i].state == RTX_IDLE) continue;
        if (s_rtx[i].state != RTX_HELD && (int32_t)(s_rtx[i].t_next_ms - now_ms) > 0) continue;
        if (s_rx_busy || g_tx_in_progress || desense_active()) continue;

        switch (s_rtx[i].state) {
        case RTX_CLAIM1:
            enqueue_claim(s_rtx[i].dev_addr, s_rtx[i].fcnt32, s_rtx[i].slot, now_ms);
            s_rtx[i].state = RTX_CLAIM2;
            s_rtx[i].t_next_ms = now_ms + RTX_SLOT_MS + (esp_random() % 150);
            break;
        case RTX_CLAIM2:
            enqueue_claim(s_rtx[i].dev_addr, s_rtx[i].fcnt32, s_rtx[i].slot, now_ms);
            s_rtx[i].state = RTX_SEND;
            s_rtx[i].t_next_ms = now_ms + 250;
            break;
        case RTX_SEND:
            lora_model_enqueue_retransmit(s_rtx[i].dev_addr, s_rtx[i].fcnt32, s_rtx[i].fport, s_rtx[i].ttl,
                                          s_rtx[i].fcnt_down, s_rtx[i].tlv, s_rtx[i].tlv_len, now_ms);
            s_rtx[i].state = RTX_IDLE;
            break;
        case RTX_HELD:
            if ((int32_t)(s_rtx[i].held_until_ms - now_ms) <= 0) {
                ESP_LOGI(TAG, "Held retransmit of 0x%08lX FCnt %lu: claimed frame never arrived - sending now",
                         (unsigned long)s_rtx[i].dev_addr, (unsigned long)s_rtx[i].fcnt32);
                lora_model_enqueue_retransmit(s_rtx[i].dev_addr, s_rtx[i].fcnt32, s_rtx[i].fport, s_rtx[i].ttl,
                                              s_rtx[i].fcnt_down, s_rtx[i].tlv, s_rtx[i].tlv_len, now_ms);
                s_rtx[i].state = RTX_IDLE;
            }
            break;
        default:
            s_rtx[i].state = RTX_IDLE;
            break;
        }
    }
}

/* ── Rx Configuration Restore Helper ───────────────────────────────────── */

static void lora_model_restore_rx(void) {
    uint8_t bw_idx = 0;
    if (g_rf_cfg.rf_bandwidth_khz >= 500) bw_idx = 2;
    else if (g_rf_cfg.rf_bandwidth_khz >= 250) bw_idx = 1;

    uint8_t cr = g_rf_cfg.rf_coding_rate;
    if (cr > 4) cr = cr - 4;

    /* Re-apply RX configuration with iqInverted = false for normal Uplink reception */
    Radio.SetRxConfig(
        MODEM_LORA,
        bw_idx,
        g_rf_cfg.rf_spreading_factor,
        cr,
        0,
        g_rf_cfg.rf_preamble_len,
        0,
        false,
        0,
        true,
        0,
        0,
        false, /* IqInverted = false (Normal IQ) */
        true   /* RxContinuous */
    );

    Radio.RxBoosted(0);
}

/* ── TIME broadcast (type 0x3): UTC(4) · Src(1: 0 = SNTP, 1 = relayed) ───────
 * v2 format (§3.2 stage 5). Decoupled from SNTP: a periodic odd-period scheduler sends it only when
 * no UTC has travelled the mesh (a RETRANSMIT piggybacks UTC) within the last hour. */

#define LORA_TIME_FALLBACK_MS   (3611UL * 1000UL)   /* odd period so two nodes do not lock step */
#define LORA_TIME_SUPPRESS_MS   (3600UL * 1000UL)   /* skip TIME if the mesh carried UTC this recently */

/* TIME body @6: UTC(4) · QUAL(1: tier<<6 | hop[0..63]) · NTP_REF(4). ntp_ref = UTC of the chain
 * origin's last real NTP sync (absolute → hop-independent freshness comparison on the receiver). */
static size_t p2p_v2_build_time(uint8_t *out, uint16_t src, uint32_t utc,
                                lora_time_tier_t tier, uint8_t hop, uint32_t ntp_ref) {
    out[0] = P2P_V2_MAGIC;
    out[1] = (uint8_t)((P2P_V2_VERSION << 4) | P2P_V2_T_TIME);
    uint16_t net = g_rf_cfg.mesh.network_id;
    memcpy(&out[2], &src, 2);
    memcpy(&out[4], &net, 2);
    memcpy(&out[6], &utc, 4);
    out[10] = (uint8_t)(((uint8_t)tier << 6) | (hop > 63 ? 63 : hop));
    memcpy(&out[11], &ntp_ref, 4);
    size_t body_end = 15;
    uint8_t mac[4];
    if (!p2p_v2_mac(g_rf_cfg.mesh.aes_key, out, body_end, mac)) return 0;
    memcpy(&out[body_end], mac, 4);
    return body_end + P2P_V2_MAC_LEN;   /* 19 bytes */
}

/* Runs in the LoRa task only (TX queue owner). Jitter comes from the ESP32 RNG: Radio.Random()
 * would switch the SX1262 to STDBY_RC with all radio IRQs disabled until the next RX/TX setup. */
static bool enqueue_time_broadcast(uint32_t utc_timestamp) {
    if (!g_rf_cfg.mesh.enabled || utc_timestamp < 1700000000) return false;
    /* Only nodes with adoptable time (NTP or relayed-from-NTP) may announce time; an ESTIMATED
     * (SD-fallback) or NONE node must never seed the mesh with a guess (worst case 2). */
    if (s_time_tier < TIME_TIER_MESH) return false;

    int slot = -1;
    for (size_t i = 0; i < MAX_TX_QUEUE_SIZE; i++) {
        if (!g_tx_queue[i].valid) {
            slot = (int)i;
            break;
        }
    }
    if (slot < 0) return false;

    lora_tx_frame_t *frame = &g_tx_queue[slot];
    memset(frame, 0, sizeof(lora_tx_frame_t));

    size_t len = p2p_v2_build_time(frame->raw_payload, p2p_node_id(), utc_timestamp,
                                   s_time_tier, s_time_hop, s_time_ntp_ref);
    if (len == 0) return false;

    frame->payload_len = (uint8_t)len;
    frame->target_timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS + 100 + (esp_random() % 500);
    frame->iq_inverted = false;
    frame->tx_power_dbm = 14;
    frame->msg_type = TX_TYPE_P2P_TIME;
    frame->valid = true;
    s_last_mesh_utc_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);

    ESP_LOGI(TAG, "Enqueued P2P v2 TIME broadcast (UTC %lu, tier %u, hop %u, ntp_ref %lu)",
             (unsigned long)utc_timestamp, (unsigned)s_time_tier, (unsigned)s_time_hop,
             (unsigned long)s_time_ntp_ref);
    return true;
}

bool lora_model_enqueue_time_broadcast(uint32_t utc_timestamp) {
    if (!g_rf_cfg.mesh.enabled || utc_timestamp < 1700000000) return false;
    /* Only hand the request over; the LoRa task enqueues it on its next cycle (<= 10 ms) */
    __atomic_store_n(&s_pending_time_bcast_utc, utc_timestamp, __ATOMIC_RELEASE);
    return true;
}

/**
 * @brief Checks if device has valid decryption keys for the specified FPort.
 * Returns true if the payload on this FPort is unencrypted, or if app_skey / nwk_skey are non-zero.
 */
static bool lora_device_can_decrypt(const lora_device_config_t *dev, uint8_t fport) {
    if (!dev) return false;
    /* Explicitly unencrypted payload mode */
    if (dev->fport_cfg.valid && dev->fport_cfg.fport == fport && dev->fport_cfg.encryption_mode == 1) {
        return true;
    }
    /* Check if either app_skey or nwk_skey contains non-zero bytes */
    static const uint8_t zero_key[16] = {0};
    return (memcmp(dev->app_skey, zero_key, 16) != 0) || (memcmp(dev->nwk_skey, zero_key, 16) != 0);
}

/* ── Seeed Radio Event Handlers ─────────────────────────────────────────── */

static void OnRxDone(uint8_t *payload, uint16_t size, int16_t rssi, int8_t snr) {
    uint32_t now_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;
    s_rx_busy = false;   /* also when the RxDone bit was consumed by RadioIrqProcess() itself */
    ESP_LOGI(TAG, "LoRa Packet Received! Size: %u bytes | RSSI: %d dBm | SNR: %d dB", size, rssi, snr);

    /* ── P2P mesh v2 frame (OVERVIEW_DATAFLOW §3.2): MAGIC | ver/type | SRC | NET | body | CMAC ── */
    if (payload[0] == P2P_V2_MAGIC && size >= P2P_V2_HDR_LEN + P2P_V2_MAC_LEN) {
        uint8_t ver  = payload[1] >> 4;
        uint8_t type = payload[1] & 0x0F;
        uint16_t src = 0, net = 0;
        memcpy(&src, &payload[2], 2);
        memcpy(&net, &payload[4], 2);

        if (ver != P2P_V2_VERSION) {
            s_rfd.unknown++;
            ESP_LOGW(TAG, "[P2P] v%u frame from node 0x%04X ignored (this build speaks v%u)", ver, src, P2P_V2_VERSION);
            Radio.RxBoosted(0); return;
        }
        if (net != g_rf_cfg.mesh.network_id) {
            s_rfd.unknown++;
            ESP_LOGW(TAG, "[P2P] frame from node 0x%04X dropped (net 0x%04X != 0x%04X)", src, net, g_rf_cfg.mesh.network_id);
            Radio.RxBoosted(0); return;
        }
        uint8_t rxmac[4];
        if (!p2p_v2_mac(g_rf_cfg.mesh.aes_key, payload, size - P2P_V2_MAC_LEN, rxmac) ||
            memcmp(rxmac, &payload[size - P2P_V2_MAC_LEN], 4) != 0) {
            s_rfd.unknown++;
            ESP_LOGW(TAG, "[P2P] MAC mismatch from node 0x%04X (type %u, %u B) - forged / corrupted, dropped", src, type, size);
            Radio.RxBoosted(0); return;
        }

        /* DL_ANNOUNCE (type 0x2): DevAddr(4) · Prio(1) · TtlSec(2). Another node intends a downlink
         * to this sensor. If we also have one pending, the lower priority holds back (tie → higher
         * SRC holds), so the two downlinks do not both hit the same RX1 window (§3.2 stage 3). */
        if (type == P2P_V2_T_ANNOUNCE) {
            if (size != P2P_V2_HDR_LEN + 7 + P2P_V2_MAC_LEN) {
                s_rfd.unknown++;
                ESP_LOGW(TAG, "[P2P] DL_ANNOUNCE from node 0x%04X wrong size (%u)", src, size);
                Radio.RxBoosted(0); return;
            }
            uint32_t a_dev = 0; uint16_t a_ttl = 0;
            memcpy(&a_dev, &payload[6], 4);
            uint8_t a_prio = payload[10];
            memcpy(&a_ttl, &payload[11], 2);
            int idx = dl_find_device_by_addr(a_dev);
            ESP_LOGI(TAG, "P2P v2 DL_ANNOUNCE from node 0x%04X for DevAddr 0x%08lX (prio %u, ttl %u s)",
                     src, (unsigned long)a_dev, a_prio, a_ttl);
            if (idx >= 0 && s_dl_job[idx].state != DL_IDLE) {
                uint16_t me = p2p_node_id();
                bool remote_wins = (a_prio > s_dl_job[idx].prio) ||
                                   (a_prio == s_dl_job[idx].prio && src < me);
                if (remote_wins) {
                    uint32_t ttl_ms = (uint32_t)a_ttl * 1000;
                    if (ttl_ms > (LORA_DL_ANNOUNCE_TTL_MAX * 1000UL)) ttl_ms = LORA_DL_ANNOUNCE_TTL_MAX * 1000UL;
                    s_dl_hold[idx].active = true;
                    s_dl_hold[idx].until_ms = now_ms + ttl_ms;
                    s_dl_hold[idx].src = src;
                    s_dl_hold[idx].prio = a_prio;
                    ESP_LOGW(LORA_DL_TAG, "[DL] job %lu '%s': node 0x%04X wins the downlink coordination "
                             "(prio %u vs our %u) - holding our answer for up to %u s",
                             (unsigned long)s_dl_job[idx].id, g_devices[idx].device_name, src, a_prio,
                             s_dl_job[idx].prio, a_ttl);
                    /* Withdraw an answer already armed for this device so the winner has the RX1 window. */
                    if (s_dl_tx.armed && s_dl_tx.dev_idx == (uint8_t)idx) {
                        s_dl_tx.armed = false;
                        if (s_dl_job[idx].attempts > 0) s_dl_job[idx].attempts--;
                        s_dl_job[idx].state = DL_WAIT_UPLINK;
                    }
                } else {
                    ESP_LOGI(LORA_DL_TAG, "[DL] job %lu '%s': we keep the downlink (our prio %u vs node 0x%04X's %u)",
                             (unsigned long)s_dl_job[idx].id, g_devices[idx].device_name,
                             s_dl_job[idx].prio, src, a_prio);
                }
            }
            Radio.RxBoosted(0); return;
        }

        /* CLAIM (type 0x5): DevAddr(4) · FCnt32(4) · Slot(1). Another node will retransmit this exact
         * frame; if we were about to retransmit it too, hold off (§3.3 stage 4). */
        if (type == P2P_V2_T_CLAIM) {
            if (size != P2P_V2_HDR_LEN + 9 + P2P_V2_MAC_LEN) {
                s_rfd.unknown++;
                ESP_LOGW(TAG, "[P2P] CLAIM from node 0x%04X wrong size (%u)", src, size);
                Radio.RxBoosted(0); return;
            }
            uint32_t c_dev = 0, c_fcnt = 0;
            memcpy(&c_dev, &payload[6], 4);
            memcpy(&c_fcnt, &payload[10], 4);
            uint8_t c_slot = payload[14];
            ESP_LOGI(TAG, "P2P v2 CLAIM from node 0x%04X for DevAddr 0x%08lX (FCnt %lu, slot %u)",
                     src, (unsigned long)c_dev, (unsigned long)c_fcnt, c_slot);
            rtx_on_foreign_claim(c_dev, c_fcnt, src, c_slot);
            Radio.RxBoosted(0); return;
        }

        /* TIME (type 0x3): UTC(4) · Src(1). Standalone time, decoupled from SNTP (§3.2 stage 5). */
        if (type == P2P_V2_T_TIME) {
            /* v2 TIME body: UTC(4) · QUAL(1: tier<<6 | hop) · NTP_REF(4) = 9 bytes */
            if (size != P2P_V2_HDR_LEN + 9 + P2P_V2_MAC_LEN) {
                s_rfd.unknown++;
                ESP_LOGW(TAG, "[P2P] TIME from node 0x%04X wrong size (%u)", src, size);
                Radio.RxBoosted(0); return;
            }
            uint32_t t_utc = 0, t_ntp_ref = 0;
            memcpy(&t_utc, &payload[6], 4);
            uint8_t  t_qual = payload[10];
            memcpy(&t_ntp_ref, &payload[11], 4);
            lora_time_tier_t t_tier = (lora_time_tier_t)((t_qual >> 6) & 0x3);
            uint8_t t_hop = t_qual & 0x3F;
            ESP_LOGI(TAG, "P2P v2 TIME from node 0x%04X: UTC %lu (tier %u, hop %u, ntp_ref %lu)",
                     src, (unsigned long)t_utc, (unsigned)t_tier, (unsigned)t_hop, (unsigned long)t_ntp_ref);
            if (t_utc > 1700000000 && t_tier >= TIME_TIER_MESH) {
                s_last_mesh_utc_ms = now_ms;
                s_time_help_due_ms = 0;   /* a time-holder is on the mesh: no need to offer ours */
                if (time_should_adopt(t_tier, t_hop, t_ntp_ref)) {
                    extern void time_service_apply_sync(uint32_t utc_sec, uint8_t flag);
                    time_service_apply_sync(t_utc, 0x01);
                    /* We are now one hop further from the origin; carry the origin's NTP ref onward. */
                    time_quality_set(TIME_TIER_MESH, (uint8_t)(t_hop + 1), t_ntp_ref);
                    ESP_LOGI(TAG, "RTC & RP2040 synced via P2P TIME: %lu (tier MESH, hop %u)",
                             (unsigned long)t_utc, (unsigned)(t_hop + 1));
                }
            }
            Radio.RxBoosted(0); return;
        }

        /* NEIGHBOUR beacon (type 0x4): Count(1) + Count × { DevAddr(4) · Rssi(int8) · Snr(int8) }.
         * Learn, per (src node, sensor), at what RSSI/SNR that node hears the sensor directly, and
         * archive it on the RP2040. Our own direct receptions are tracked separately (src == self). */
        if (type == P2P_V2_T_NEIGHBOUR) {
            if (size < P2P_V2_HDR_LEN + 1 + P2P_V2_MAC_LEN) {
                s_rfd.unknown++;
                ESP_LOGW(TAG, "[P2P] NEIGHBOUR from node 0x%04X too short (%u B)", src, size);
                Radio.RxBoosted(0); return;
            }
            uint8_t cnt = payload[6];
            if ((size_t)(P2P_V2_HDR_LEN + 1 + (size_t)cnt * P2P_V2_NEIGH_ENTRY_LEN + P2P_V2_MAC_LEN) != size ||
                cnt == 0 || cnt > P2P_V2_NEIGH_MAX_ENTRIES) {
                s_rfd.unknown++;
                ESP_LOGW(TAG, "[P2P] NEIGHBOUR length mismatch from node 0x%04X (count %u, size %u)", src, cnt, size);
                Radio.RxBoosted(0); return;
            }
            /* Ignore a beacon that claims to be from ourselves (loopback via another relay) */
            if (src == p2p_node_id()) { Radio.RxBoosted(0); return; }

            ESP_LOGI(TAG, "P2P v2 NEIGHBOUR beacon from node 0x%04X: %u sensor(s) heard directly", src, cnt);
            for (uint8_t i = 0; i < cnt; i++) {
                const uint8_t *e = &payload[7 + (size_t)i * P2P_V2_NEIGH_ENTRY_LEN];
                uint32_t da = 0; memcpy(&da, e, 4);
                int16_t  er = (int16_t)(int8_t)e[4];
                int8_t   es = (int8_t)e[5];
                record_neighbour(src, da, er, es);
                ESP_LOGI(TAG, "  node 0x%04X hears 0x%08lX at RSSI %d dBm, SNR %d dB", src, (unsigned long)da, er, es);
            }
            /* Archive the observation on the RP2040 (per node/sensor, LittleFS snapshot) */
            rp2040_send_neighbour_obs(src, &payload[7], cnt);
            Radio.RxBoosted(0); return;
        }

        if (type != P2P_V2_T_RETRANSMIT) {
            ESP_LOGI(TAG, "[P2P] v2 type %u from node 0x%04X not handled in this build (stage 1)", type, src);
            Radio.RxBoosted(0); return;
        }

        /* RETRANSMIT body @6: DevAddr(4) FCnt32(4) FPort(1) TTL(1) UTC(4) FCntDown(4) TlvLen(1) TLV(ctr) */
        if (size < P2P_V2_HDR_LEN + 19 + P2P_V2_MAC_LEN) {
            s_rfd.unknown++;
            ESP_LOGW(TAG, "[P2P] RETRANSMIT from node 0x%04X too short (%u B)", src, size);
            Radio.RxBoosted(0); return;
        }
        uint32_t rx_dev_addr = 0, fcnt32 = 0, remote_utc = 0, rx_fcnt_down = 0;
        memcpy(&rx_dev_addr, &payload[6], 4);
        memcpy(&fcnt32, &payload[10], 4);
        uint8_t fport = payload[14];
        uint8_t ttl   = payload[15] & 0x0F;
        memcpy(&remote_utc, &payload[16], 4);
        memcpy(&rx_fcnt_down, &payload[20], 4);
        uint8_t tlv_len = payload[24];
        if ((size_t)(P2P_V2_HDR_LEN + 19 + tlv_len + P2P_V2_MAC_LEN) != size) {
            s_rfd.unknown++;
            ESP_LOGW(TAG, "[P2P] RETRANSMIT length mismatch (TlvLen %u, size %u)", tlv_len, size);
            Radio.RxBoosted(0); return;
        }
        uint16_t fcnt16 = (uint16_t)(fcnt32 & 0xFFFF);

        uint32_t local_utc = (uint32_t)time(NULL);
        long utc_offset = (remote_utc > 1700000000 && local_utc > 1700000000) ? (long)remote_utc - (long)local_utc : 0;
        ESP_LOGI(TAG, "P2P v2 RETRANSMIT from node 0x%04X for DevAddr 0x%08lX (FCnt %lu, TTL %u, FCntDown %lu, "
                 "TLV %u, remote UTC %lu, offset %ld s)",
                 src, (unsigned long)rx_dev_addr, (unsigned long)fcnt32, ttl, (unsigned long)rx_fcnt_down,
                 tlv_len, (unsigned long)remote_utc, utc_offset);

        int matched_idx = -1;
        for (uint8_t i = 0; i < g_device_count; i++) {
            if (g_devices[i].enabled && g_devices[i].dev_addr == rx_dev_addr) { matched_idx = (int)i; break; }
        }
        if (matched_idx < 0) {
            s_rfd.unknown++;
            ESP_LOGW(TAG, "Ignored P2P RETRANSMIT from unknown DevAddr: 0x%08lX", (unsigned long)rx_dev_addr);
            Radio.RxBoosted(0); return;
        }

        lora_device_status_t *st = &s_device_status[matched_idx];
        st->last_seen_ms = now_ms;
        st->last_seen_ts = (uint32_t)time(NULL);
        st->last_rssi = rssi;
        st->last_snr = snr;
        st->last_fcnt = fcnt16;
        st->rx_count++;
        st->rx_count_p2p++;
        st->is_p2p_relayed = true;
        st->state = LORA_DEV_ST_ONLINE;

        /* Note: the RSSI/SNR here is the relay(src)->us link, not src->sensor, so it is not a
         * neighbour (src hears sensor) datum. Who hears which sensor comes from NEIGHBOUR beacons. */

        /* Shared downlink counter: adopt a higher value seen in the mesh (highest wins), persist it */
        if (rx_fcnt_down > g_devices[matched_idx].fcnt_down) {
            dl_persist_counter(matched_idx, rx_fcnt_down);
        }

        /* A peer already relayed this frame: drop any retransmit coordination we had for it (§3.3).
         * Done before the duplicate check, which may return early for a frame we decoded directly. */
        rtx_on_retransmit_received(rx_dev_addr, fcnt32);

        /* Apply the piggybacked time before the duplicate check (so a frame we also decoded directly
         * still yields its UTC). A valid piggyback UTC implies the sender had NTP-rooted time (the
         * send rule sends 0 otherwise), so it is adoptable without a provenance byte — but only to
         * upgrade a node that has nothing adoptable yet (NONE/ESTIMATED); a standalone TIME (which
         * carries tier/hop/ntp_ref) refines it afterwards. */
        if (remote_utc > 1700000000) {
            s_last_mesh_utc_ms = now_ms;   /* a RETRANSMIT carried UTC: suppresses a standalone TIME */
            s_time_help_due_ms = 0;        /* a time-holder is relaying: no need to offer ours */
            if (s_time_tier < TIME_TIER_MESH) {
                extern void time_service_apply_sync(uint32_t utc_sec, uint8_t flag);
                time_service_apply_sync(remote_utc, 0x01);
                time_quality_set(TIME_TIER_MESH, 0xFE, 0);   /* unknown hop/ref: weakest MESH */
                ESP_LOGI(TAG, "RTC & RP2040 synced via P2P retransmit UTC: %lu (tier MESH, hop unknown)",
                         (unsigned long)remote_utc);
            }
        } else if (s_time_tier >= TIME_TIER_MESH && s_time_help_due_ms == 0) {
            /* A peer relayed values but carried no time (UTC=0): it has no adoptable clock. We hold
             * one, so offer a prompt standalone TIME (jittered), instead of waiting out the ~1 h
             * fallback. Cleared as soon as any valid UTC appears on the mesh. */
            s_time_help_due_ms = now_ms + 300 + (esp_random() % 1200);
            ESP_LOGI(TAG, "Peer 0x%04X relayed without time -> scheduling a TIME offer", src);
        }

        if (is_duplicate_frame(rx_dev_addr, fcnt16)) {
            s_rfd.dup++;
            ESP_LOGI(TAG, "Duplicate P2P RETRANSMIT discarded (DevAddr 0x%08lX, FCnt %u)", (unsigned long)rx_dev_addr, fcnt16);
            Radio.RxBoosted(0); return;
        }
        add_duplicate_frame(rx_dev_addr, fcnt16);
        s_rfd.p2p++;
        dl_on_p2p_uplink(matched_idx, fcnt16);

        uint8_t decrypted_tlv[200] = {0};
        lora_mesh_cipher_v2(g_rf_cfg.mesh.aes_key, rx_dev_addr, fcnt32, &payload[25], tlv_len, decrypted_tlv);

        uint8_t synthetic_frame[256] = {0};
        synthetic_frame[0] = 0x40; /* Unconfirmed Data Up MHDR */
        memcpy(&synthetic_frame[1], &rx_dev_addr, 4);
        synthetic_frame[5] = 0x00;
        memcpy(&synthetic_frame[6], &fcnt16, 2);
        synthetic_frame[8] = fport;
        memcpy(&synthetic_frame[9], decrypted_tlv, tlv_len);
        size_t synthetic_len = 9 + tlv_len + 4; /* +4 dummy MIC bytes */

        int ret = rp2040_send_lora_raw_frame(rx_dev_addr, rssi, snr, synthetic_frame, (uint8_t)synthetic_len);
        if (ret > 0) {
            ESP_LOGI(TAG, "Forwarded decrypted P2P RETRANSMIT frame to RP2040 (DevAddr 0x%08lX)", (unsigned long)rx_dev_addr);
        }

        /* Propagate if TTL > 1 (carries our current shared FCntDown onward) */
        if (g_rf_cfg.mesh.enabled && ttl > 1) {
            uint32_t retransmit_delay = 1500 + (esp_random() % 1300);
            uint32_t retransmit_ts = now_ms + retransmit_delay;
            lora_model_enqueue_retransmit(rx_dev_addr, fcnt32, fport, ttl - 1,
                                          g_devices[matched_idx].fcnt_down, decrypted_tlv, tlv_len, retransmit_ts);
        }

        Radio.RxBoosted(0);
        return;
    }

    /* Legacy mesh v1 frame (old firmware, first byte = sync word): ignored on purpose during the v2
     * migration (OVERVIEW_DATAFLOW §3.2). The node relies on direct reception until every node is v2. */
    if (size >= 2 && payload[0] == (uint8_t)(g_rf_cfg.sync_word) &&
        (payload[1] == 0x01 || payload[1] == 0x02 || payload[1] == 0x03)) {
        s_rfd.unknown++;
        ESP_LOGW(TAG, "[P2P] legacy v1 frame ignored (type 0x%02X) - this node is on mesh format v2", payload[1]);
        Radio.RxBoosted(0);
        return;
    }

    /* 4. Direct LoRaWAN Sensor Uplink Processing */
    if (size >= 5) {
        uint32_t rx_dev_addr = ((uint32_t)payload[4] << 24) |
                               ((uint32_t)payload[3] << 16) |
                               ((uint32_t)payload[2] << 8)  |
                                (uint32_t)payload[1];

        const lora_device_config_t *matched = NULL;
        int matched_idx = -1;
        for (uint8_t i = 0; i < g_device_count; i++) {
            if (g_devices[i].enabled && g_devices[i].dev_addr == rx_dev_addr) {
                matched = &g_devices[i];
                matched_idx = (int)i;
                break;
            }
        }

        if (matched) {
            ESP_LOGI(TAG, "MATCH FOUND: Device '%s' (Decoder: %s)",
                     matched->device_name, matched->decoder);

            /* Update device runtime status */
            uint16_t fcnt_hint = (size >= 8) ? (payload[6] | (payload[7] << 8)) : 0;
            lora_device_status_t *st = &s_device_status[matched_idx];
            st->last_seen_ms = now_ms;
            st->last_seen_ts = (uint32_t)time(NULL);
            st->last_rssi = rssi;
            st->last_snr = snr;
            st->last_fcnt = fcnt_hint;
            st->rx_count++;
            st->is_p2p_relayed = false;
            st->state = LORA_DEV_ST_ONLINE;
            s_rfd.direct++;
            /* We hear this sensor directly: our own entry in the mesh neighbour table (physical
             * reception, independent of the MIC check that follows) and the source of our beacon. */
            record_neighbour(lora_model_own_node_id(), rx_dev_addr, rssi, snr);
        } else {
            s_rfd.unknown++;
            ESP_LOGW(TAG, "Ignored frame from unknown DevAddr: 0x%08lX", (unsigned long)rx_dev_addr);
            /* Discovery aid: a sender on our channel we have no device for (newest on top). */
            record_unknown(rx_dev_addr, true, rssi, snr, LORA_UNK_NO_DEVICE);
        }

        /* Dispatch RF Diagnostic Event to LVGL Display View */
        struct view_data_lora_diag diag_evt = {
            .rssi = rssi,
            .snr = snr,
            .noise_floor = s_last_noise_floor,
            .dev_addr = rx_dev_addr
        };
        if (matched) {
            strncpy(diag_evt.dev_name, matched->device_name, sizeof(diag_evt.dev_name) - 1);
        } else {
            snprintf(diag_evt.dev_name, sizeof(diag_evt.dev_name), "0x%08lX", (unsigned long)rx_dev_addr);
        }
        esp_event_post_to(view_event_handle, VIEW_EVENT_BASE, VIEW_EVENT_LORA_DIAG_DATA, &diag_evt, sizeof(diag_evt), portMAX_DELAY);

        /* Standard-conform LoRaWAN 1.0.x header parsing, MIC check, key selection & decryption */
        lorawan_uplink_hdr_t hdr;
        uint8_t fport = 0;
        uint32_t fcnt32 = 0;
        size_t frm_len = 0;
        size_t frm_idx = 0;
        bool mic_ok = false;

        if (matched) {
            if (!lorawan_parse_uplink(payload, size, &hdr)) {
                ESP_LOGW(TAG, "Device '%s': no valid LoRaWAN data uplink (MHDR 0x%02X, %u bytes, FCtrl 0x%02X) - ignored",
                         matched->device_name, payload[0], size, (size > 5) ? payload[5] : 0);
                Radio.RxBoosted(0);
                return;
            }
            fport = hdr.fport;
            frm_len = hdr.frm_len;
            frm_idx = hdr.frm_idx;

            /* Guard: If this node has no keys for this device, it is a listener/slave:
             * 1. Do NOT add to duplicate cache (otherwise the valid decrypted P2P Retransmit will be discarded!)
             * 2. Do NOT attempt decryption with all-zero keys
             * 3. Do NOT blind-retransmit encrypted ciphertext via P2P
             * 4. Do NOT forward garbage to RP2040 */
            if (!lora_device_can_decrypt(matched, fport)) {
                ESP_LOGI(TAG, "Device '%s' has no decryption keys (listener mode) - ignoring direct sensor frame, awaiting P2P retransmit",
                         matched->device_name);
                Radio.RxBoosted(0);
                return;
            }

            /* MIC check (NwkSKey) before the in-place decryption; it also yields the 32-bit FCnt */
            lora_device_status_t *st = &s_device_status[matched_idx];
            static const uint8_t zero_key[16] = {0};
            const char *mic_state;
            if (memcmp(matched->nwk_skey, zero_key, 16) == 0) {
                mic_state = "unchecked (no nwk_skey)";
                mic_ok = false;
                fcnt32 = ((uint32_t)st->fcnt_high << 16) | hdr.fcnt16;
            } else if (lorawan_verify_uplink(matched, st, payload, size, hdr.fcnt16, &fcnt32)) {
                mic_state = "ok";
                mic_ok = true;
            } else {
                s_rfd.mic_fail++;
                if (LORA_UPLINK_MIC_STRICT || st->mic_verified) {
                    ESP_LOGW(TAG, "Uplink MIC mismatch for '%s' (FCnt %u, %u bytes): corrupted frame or foreign device "
                             "with the same DevAddr - dropped", matched->device_name, hdr.fcnt16, size);
                    /* Keys do not fit: surface it in the discovery table so the operator can spot it. */
                    record_unknown(rx_dev_addr, true, rssi, snr, LORA_UNK_MIC_FAIL);
                    Radio.RxBoosted(0);
                    return;
                }
                ESP_LOGW(TAG, "Uplink MIC mismatch for '%s' (FCnt %u) and no uplink of this device verified since boot: "
                         "check nwk_skey in the device JSON - frame accepted unverified",
                         matched->device_name, hdr.fcnt16);
                mic_state = "MISMATCH (accepted, unverified)";
                fcnt32 = ((uint32_t)st->fcnt_high << 16) | hdr.fcnt16;
            }

            char fopts_hex[3 * 15 + 1] = "-";
            for (uint8_t i = 0; i < hdr.fopts_len; i++) {
                snprintf(&fopts_hex[3 * i], 4, "%s%02X", i ? " " : "", payload[8 + i]);
            }
            ESP_LOGI(TAG, "Uplink '%s': MHDR 0x%02X, FCtrl 0x%02X (ADR %u, ACK %u, FOptsLen %u), FOpts %s, FPort %s%u, "
                     "FCnt %lu, FRMPayload %u bytes, MIC %s",
                     matched->device_name, hdr.mhdr, hdr.fctrl, (hdr.fctrl >> 7) & 1, (hdr.fctrl >> 5) & 1,
                     hdr.fopts_len, fopts_hex, hdr.has_fport ? "" : "none ", fport, (unsigned long)fcnt32,
                     (unsigned)frm_len, mic_state);

            add_duplicate_frame(rx_dev_addr, hdr.fcnt16);

            if (frm_len > 0) {
                const lora_fport_config_t *fp_cfg = &matched->fport_cfg;
                bool is_custom = (fp_cfg->valid && fp_cfg->fport == fport);

                uint8_t enc_mode = is_custom ? fp_cfg->encryption_mode : 0; /* Default: 0 (full) */
                uint8_t cipher_offset = is_custom ? fp_cfg->cipher_offset : 0;
                
                if (enc_mode == 1) { /* None */
                    ESP_LOGI(TAG, "Bypassed AES decryption for unencrypted FPort %u", fport);
                } else if (enc_mode == 2) { /* Partial */
                    if (cipher_offset < frm_len) {
                        const uint8_t *key_to_use = (fp_cfg->key_type == 1) ? matched->nwk_skey : matched->app_skey;
                        size_t cipher_len = frm_len - cipher_offset;

                        lorawan_cipher_payload(key_to_use, rx_dev_addr, 0x00, fcnt32,
                                               &payload[frm_idx + cipher_offset], cipher_len, &payload[frm_idx + cipher_offset]);

                        ESP_LOGI(TAG, "Partially decrypted FRMPayload (FPort %u, Offset %u, %u bytes): %02X | %02X %02X %02X %02X",
                                 fport, cipher_offset, (unsigned)cipher_len,
                                 payload[frm_idx], payload[frm_idx + 1], payload[frm_idx + 2],
                                 payload[frm_idx + 3], payload[frm_idx + 4]);
                    }
                } else { /* Full (Standard LoRaWAN) */
                    const uint8_t *key_to_use = (fport == 0) ? matched->nwk_skey : matched->app_skey;
                    
                    lorawan_cipher_payload(key_to_use, rx_dev_addr, 0x00, fcnt32,
                                           &payload[frm_idx], frm_len, &payload[frm_idx]);

                    ESP_LOGI(TAG, "Decrypted FRMPayload (FPort %u, %u bytes): %02X %02X %02X %02X %02X",
                             fport, (unsigned)frm_len,
                             payload[frm_idx], payload[frm_idx + 1], payload[frm_idx + 2],
                             payload[frm_idx + 3], payload[frm_idx + 4]);
                }
            }
        }

        /* Decoder reaction: answer this uplink in its RX1 window (downlink job, no CLAIM, no random delay) */
        if (matched && matched->reaction.valid && frm_len > 0 && fport == matched->reaction.trigger_fport &&
            payload[frm_idx] == matched->reaction.trigger_prefix) {
            ESP_LOGI(TAG, "REACTION MATCH: Device '%s' triggered FPort %u (Prefix: 0x%02X)",
                     matched->device_name, fport, matched->reaction.trigger_prefix);
            dl_job_from_reaction(matched_idx);
        }

        /* Downlink jobs: ACK of the previous attempt, RX1 answer of a waiting job */
        if (matched) {
            dl_on_uplink(matched_idx, &hdr, fcnt32, mic_ok);
        }

        /* Enqueue P2P Mesh Retransmit broadcast or Standalone Time Broadcast */
        if (g_rf_cfg.mesh.enabled && matched && frm_len > 0) {
            if (g_rf_cfg.mesh.broadcast_ttl > 0) {
                /* CLAIM-coordinated retransmit (§3.3): the coordinator picks a slot, claims it and
                 * sends, or holds off if another node claims / relays the same frame first. */
                rtx_start(matched_idx, rx_dev_addr, fcnt32, fport, g_rf_cfg.mesh.broadcast_ttl,
                          g_devices[matched_idx].fcnt_down, &payload[frm_idx], frm_len);
            } else if (g_rf_cfg.time_cfg.p2p_sync_enabled) {
                /* If Retransmit is disabled (TTL=0), send a standalone time broadcast if we have a valid time */
                uint32_t current_utc = (uint32_t)time(NULL);
                if (current_utc >= 1700000000) {
                    enqueue_time_broadcast(current_utc);
                }
            }
        }

        /* Forward Decrypted Frame to RP2040 via UART (Cmd 0x36) */
        int ret = rp2040_send_lora_raw_frame(rx_dev_addr, rssi, snr, payload, (uint8_t)size);
        if (ret > 0) {
            ESP_LOGI(TAG, "Forwarded decrypted frame (DevAddr: 0x%08lX, %u bytes) to RP2040",
                     (unsigned long)rx_dev_addr, size);
        } else {
            ESP_LOGE(TAG, "Failed to send frame to RP2040!");
        }
    }

    Radio.RxBoosted(0);
}

static void OnRxTimeout(void) {
    ESP_LOGI(TAG, "SX1262 RX Timeout event");
    Radio.RxBoosted(0);
}

static void OnRxError(void) {
    ESP_LOGE(TAG, "SX1262 RX Error / CRC Mismatch event!");
    Radio.RxBoosted(0);
}

static void OnTxDone(void) {
    ESP_LOGI(TAG, "LoRa Packet TX completed successfully.");
    g_tx_in_progress = false;
    lora_model_restore_rx();
}

static void OnTxTimeout(void) {
    ESP_LOGE(TAG, "LoRa Packet TX Timeout!");
    g_tx_in_progress = false;
    lora_model_restore_rx();
}

static void OnCadDone(bool channelActivityDetected) {
    if (channelActivityDetected) {
        ESP_LOGW(TAG, "CAD detected active channel! Deferring P2P transmission.");
        /* Defer pending P2P frame by 50 ms */
        for (size_t i = 0; i < MAX_TX_QUEUE_SIZE; i++) {
            if (g_tx_queue[i].valid) {
                g_tx_queue[i].target_timestamp_ms += 50;
            }
        }
        g_tx_in_progress = false;
        Radio.RxBoosted(0);
    } else {
        ESP_LOGI(TAG, "CAD Clear! Channel free for transmission.");
    }
}

/* ── Public API Implementation ─────────────────────────────────────────── */

void lora_model_on_rp2040_cfg_received(const uint8_t *buf, size_t len) {
    ESP_LOGI(TAG, "CFG_RX: len=%u, expected_struct=%u", (unsigned)len, (unsigned)sizeof(lora_device_config_t));
    if (len < 2) return;

    uint8_t valid_cfg = buf[1];
    if (!valid_cfg) {
        ESP_LOGW(TAG, "RP2040 reported NO valid LoRa config available on MicroSD.");
        g_radio_active = false;
        return;
    }

    size_t expected_min = 2 + sizeof(lora_global_config_t) + 1;
    if (len < expected_min) {
        ESP_LOGE(TAG, "Truncated UART config packet (Got %u bytes, expected at least %u)", len, expected_min);
        return;
    }

    size_t idx = 2;
    memcpy(&g_rf_cfg, &buf[idx], sizeof(lora_global_config_t));
    idx += sizeof(lora_global_config_t);

    uint8_t expected_devices = buf[idx];

    /* Begin a new device-config stream. The live g_devices / alarm rules are left ACTIVE: the
     * incoming fragments are staged and only swapped in atomically once the full set has arrived
     * intact (lora_model_commit_staged_devices). A failed or mismatched stream thus never leaves
     * the device list empty — it keeps whatever was working before. */
    s_cfg_staging_expected = (expected_devices <= MAX_LORA_DEVICES) ? expected_devices : MAX_LORA_DEVICES;
    s_cfg_staging_active   = true;
    s_cfg_staging_abort    = false;
    memset(s_cfg_staging_bytes, 0, sizeof(s_cfg_staging_bytes));

    if (expected_devices == 0) {
        /* RP2040 genuinely reports no configured devices: commit the empty set now. */
        g_device_count = 0;
        memset(g_devices, 0, sizeof(g_devices));
        memset(s_device_status, 0, sizeof(s_device_status));
        alarm_evaluator_clear_rules();
        s_cfg_staging_active = false;
        ESP_LOGI(TAG, "RP2040 announced 0 devices: live device list cleared.");
    }

    /* Applied by lora_model_update() in the LoRa task */
    s_rf_apply_pending = true;

    /* Apply POSIX Timezone received from SD card globals.json */
    if (strlen(g_rf_cfg.time_cfg.posix_timezone) > 0) {
        setenv("TZ", g_rf_cfg.time_cfg.posix_timezone, 1);
        tzset();
        ESP_LOGI(TAG, "Applied POSIX Timezone from SD: %s", g_rf_cfg.time_cfg.posix_timezone);
    }

    /* Start SNTP if Wi-Fi is connected */
    sntp_service_start(g_rf_cfg.time_cfg.ntp_server);

    ESP_LOGI(TAG, "Globals loaded. Expecting %u streamed devices from RP2040...", expected_devices);
}

/* Swap the fully staged device set into the live model and rebuild runtime state atomically.
 * Called only once every announced device has been reassembled intact. */
static void lora_model_commit_staged_devices(void) {
    g_device_count = s_cfg_staging_expected;
    memcpy(g_devices, s_cfg_staging, sizeof(g_devices));
    memset(s_device_status, 0, sizeof(s_device_status));
    alarm_evaluator_clear_rules();

    for (uint8_t dev_idx = 0; dev_idx < g_device_count; dev_idx++) {
        const lora_device_config_t *dev = &g_devices[dev_idx];

        /* Initialize runtime status for watchdog tracking */
        lora_device_status_t *st = &s_device_status[dev_idx];
        st->dev_addr = dev->dev_addr;
        strlcpy(st->name, dev->device_name, sizeof(st->name));

        /* Nominal interval from device JSON "report_interval_sec" (RP2040 defaults it to 300 s) */
        st->interval_sec = (dev->report_interval_sec > 0) ? dev->report_interval_sec : 300;
        st->timeout_sec = (uint32_t)(st->interval_sec * 2.025f);
        st->state = LORA_DEV_ST_WAITING;
        st->last_seen_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);

        ESP_LOGI(TAG, "Loaded Streamed Device [%u/%u]: Name='%s', DevAddr=0x%08lX (Watchdog Timeout: %lu s)",
                 dev_idx + 1, g_device_count, dev->device_name, (unsigned long)dev->dev_addr,
                 (unsigned long)st->timeout_sec);

        /* Register dynamic thresholds for autonomous alarm evaluator */
        for (uint8_t t = 0; t < dev->threshold_count; t++) {
            const lora_threshold_config_t *th = &dev->thresholds[t];
            if (!th->valid) continue;

            /* If threshold is percentage-based, calculate physical value for live background evaluation */
            float eval_val, eval_hyst;
            lora_model_resolve_threshold(dev, th, &eval_val, &eval_hyst);

            alarm_eval_rule_t rule = {
                .dev_addr = dev->dev_addr,
                .severity = (alarm_severity_t)th->severity,
                .op = (threshold_op_t)th->op,
                .threshold_val = eval_val,
                .hysteresis_val = eval_hyst,
                .damping = th->damping,
                .buzzer_mode = th->buzzer_mode
            };
            strlcpy(rule.source_name, dev->device_name, sizeof(rule.source_name));
            strlcpy(rule.rule_id, th->rule_id, sizeof(rule.rule_id));
            strlcpy(rule.key, th->key, sizeof(rule.key));
            strlcpy(rule.needs, th->needs, sizeof(rule.needs));

            alarm_evaluator_register_rule(&rule);
        }
    }

    s_cfg_staging_active = false;
    s_cfg_staging_abort  = false;
    ESP_LOGI(TAG, "Committed %u streamed device(s) atomically.", g_device_count);
}

void lora_model_on_rp2040_device_received(const uint8_t *buf, size_t len) {
    if (len < LORA_DEV_CFG_FRAG_HDR) {
        ESP_LOGE(TAG, "Device fragment runt: got %u bytes", (unsigned)len);
        s_cfg_staging_abort = true;
        return;
    }

    uint8_t  wire_ver    = buf[1];
    uint8_t  dev_idx     = buf[2];
    uint8_t  total_devs  = buf[3];
    uint8_t  frag_idx    = buf[4];
    uint8_t  frag_count  = buf[5];
    uint16_t total_bytes = (uint16_t)buf[6] | ((uint16_t)buf[7] << 8);
    size_t   payload     = len - LORA_DEV_CFG_FRAG_HDR;

    if (!s_cfg_staging_active) {
        /* A fragment arrived without a preceding 0x35 stream start: ignore, keep the live set. */
        ESP_LOGW(TAG, "Device fragment with no active stream (dev %u) — ignored", dev_idx);
        return;
    }
    if (s_cfg_staging_abort) return; /* this stream already failed; wait for the next 0x35 */

    /* Wire-format / struct-size guard: catches a stale-flashed MCU on either side. A mismatch
     * no longer corrupts or empties the device list — the previous working set is kept. */
    if (wire_ver != LORA_DEV_CFG_WIRE_VER || total_bytes != sizeof(lora_device_config_t)) {
        ESP_LOGE(TAG, "Device-config WIRE MISMATCH (ver rp=%u esp=%u, size rp=%u esp=%u) — keeping "
                 "previous device set. Reflash BOTH MCUs from the same build.",
                 wire_ver, LORA_DEV_CFG_WIRE_VER,
                 (unsigned)total_bytes, (unsigned)sizeof(lora_device_config_t));
        s_cfg_staging_abort = true;
        return;
    }

    if (dev_idx >= MAX_LORA_DEVICES || dev_idx >= s_cfg_staging_expected ||
        total_devs > MAX_LORA_DEVICES || frag_count == 0 || frag_idx >= frag_count) {
        ESP_LOGE(TAG, "Device fragment bounds bad (dev %u/%u exp %u, frag %u/%u) — aborting stream",
                 dev_idx, total_devs, s_cfg_staging_expected, frag_idx, frag_count);
        s_cfg_staging_abort = true;
        return;
    }

    uint16_t off = (uint16_t)frag_idx * LORA_DEV_CFG_FRAG_PAYLOAD;
    if ((size_t)off + payload > sizeof(lora_device_config_t)) {
        ESP_LOGE(TAG, "Device fragment overflow (dev %u off %u + %u > %u) — aborting stream",
                 dev_idx, (unsigned)off, (unsigned)payload, (unsigned)sizeof(lora_device_config_t));
        s_cfg_staging_abort = true;
        return;
    }

    memcpy((uint8_t *)&s_cfg_staging[dev_idx] + off, &buf[LORA_DEV_CFG_FRAG_HDR], payload);
    uint16_t end = off + (uint16_t)payload;
    if (end > s_cfg_staging_bytes[dev_idx]) s_cfg_staging_bytes[dev_idx] = end;

    /* Commit only when every announced device has its full struct reassembled (in-order,
     * contiguous fragments over the reliable UART link). */
    for (uint8_t d = 0; d < s_cfg_staging_expected; d++) {
        if (s_cfg_staging_bytes[d] != sizeof(lora_device_config_t)) return;
    }
    lora_model_commit_staged_devices();
}

void lora_model_update(void) {
    uint32_t now_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);

    if (s_rf_apply_pending) {
        s_rf_apply_pending = false;
        lora_model_apply_rf_config();
    }

    if (g_radio_active) {
        /* SX1262 IRQ handling, only in this task (the DIO1 interrupt only sets IrqFired).
         * The register is also polled, because the DIO1 edge goes through the IO expander and can
         * be missed; RadioIrqProcess() reads, clears and dispatches exactly what it handles. */
        extern volatile bool IrqFired;
        int64_t irq_read_us = esp_timer_get_time();
        uint16_t irq = SX126xGetIrqStatus();
        int64_t irq_mid_us = (irq_read_us + esp_timer_get_time()) / 2;
        if (irq & IRQ_RX_DONE) {
            /* frame end lies between the previous and this status read (RX1 downlink reference) */
            s_rxdone_us = s_irq_poll_mid_us ? (s_irq_poll_mid_us + irq_mid_us) / 2 : irq_mid_us;
            s_rxdone_window_us = s_irq_poll_mid_us ? (uint32_t)(irq_mid_us - s_irq_poll_mid_us) : 0;
        }
        s_irq_poll_mid_us = irq_mid_us;
        if (irq != 0) {
            /* RadioIrqProcess() clears what it reads, so each set bit here is a new event */
            if (irq & IRQ_PREAMBLE_DETECTED) s_rfd.irq_preamble++;
            if (irq & IRQ_HEADER_VALID)      s_rfd.irq_hdr_ok++;
            if (irq & IRQ_HEADER_ERROR)      s_rfd.irq_hdr_err++;
            if (irq & IRQ_CRC_ERROR)         s_rfd.irq_crc_err++;
            if (irq & IRQ_RX_DONE)           s_rfd.irq_rx_done++;
            if (irq & IRQ_RX_TX_TIMEOUT)     s_rfd.irq_timeout++;
#if LORA_IRQ_TRACE_LOG
            ESP_LOGI(TAG, "RAW SX1262 IRQ: 0x%04X | Preamble:%d | SyncOk:%d | HdrOk:%d | HdrErr:%d | CrcErr:%d | RxDone:%d",
                     irq,
                     (irq & 0x0004) ? 1 : 0,  /* Bit 2: Preamble Detected */
                     (irq & 0x0008) ? 1 : 0,  /* Bit 3: SyncWord Valid */
                     (irq & 0x0010) ? 1 : 0,  /* Bit 4: Header Valid */
                     (irq & 0x0020) ? 1 : 0,  /* Bit 5: Header Error */
                     (irq & 0x0040) ? 1 : 0,  /* Bit 6: CRC Error */
                     (irq & 0x0002) ? 1 : 0   /* Bit 1: RX Done */
            );
#endif
        }
        /* Reception in progress (set first: a short frame can start and end within one poll) */
        if (irq & (IRQ_PREAMBLE_DETECTED | IRQ_HEADER_VALID)) {
            s_rx_busy = true;
            s_rx_busy_since_ms = now_ms;
        }
        if (irq & (IRQ_RX_DONE | IRQ_HEADER_ERROR | IRQ_CRC_ERROR | IRQ_RX_TX_TIMEOUT)) {
            s_rx_busy = false;
        }
        if (s_rx_busy && now_ms - s_rx_busy_since_ms > lora_max_frame_ms()) {
            s_rx_busy = false;   /* preamble without a header ends without any IRQ */
        }
        if (irq != 0 || IrqFired) {
            IrqFired = true;
            if (!(irq & IRQ_RX_DONE)) {
                /* RadioIrqProcess() reads the status again: a RxDone it finds now (seen for direct
                 * uplinks, DIO1 still flagged) happened between our read and this point */
                int64_t dispatch_us = esp_timer_get_time();
                s_rxdone_us = (irq_mid_us + dispatch_us) / 2;
                s_rxdone_window_us = (uint32_t)(dispatch_us - irq_mid_us);
            }
            Radio.IrqProcess();
        }

        /* TX watchdog: TxDone never arrived -> abort and return to RX */
        if (g_tx_in_progress && now_ms - s_tx_start_ms > LORA_TX_WATCHDOG_MS) {
            s_radio_recover_count++;
            ESP_LOGE(TAG, "TX watchdog: no TxDone after %u ms (IRQ 0x%04X), back to RX (recovery #%lu)",
                     (unsigned)(now_ms - s_tx_start_ms), SX126xGetIrqStatus(), (unsigned long)s_radio_recover_count);
            Radio.Standby();
            SX126xClearIrqStatus(0xFFFF);
            g_tx_in_progress = false;
            lora_model_restore_rx();
        }

        /* RX watchdog: outside of a transmission the chip must be receiving */
        static uint32_t last_rx_check = 0;
        if (!g_tx_in_progress && now_ms - last_rx_check >= LORA_RX_CHECK_PERIOD_MS) {
            last_rx_check = now_ms;
            RadioStatus_t st = SX126xGetStatus();
            if (st.Fields.ChipMode != SX126X_CHIP_MODE_RX) {
                s_radio_recover_count++;
                ESP_LOGW(TAG, "RX watchdog: SX1262 in chip mode %u instead of RX, restarting RX (recovery #%lu)",
                         (unsigned)st.Fields.ChipMode, (unsigned long)s_radio_recover_count);
                SX126xClearIrqStatus(0xFFFF);
                lora_model_restore_rx();
            }
        }

        /* Time broadcast handed over by another task (SNTP sync) */
        uint32_t pending_utc = __atomic_exchange_n(&s_pending_time_bcast_utc, 0, __ATOMIC_ACQ_REL);
        if (pending_utc != 0) {
            enqueue_time_broadcast(pending_utc);
        }

        /* Periodic NEIGHBOUR beacon: tell the mesh which sensors we hear directly (RSSI/SNR). Low
         * rate, jittered so nodes do not lock step; it carries no secrets beyond what the shared
         * key already protects. The proper gap-finding comes with the CLAIM slot protocol (stage 4). */
        {
            static uint32_t s_next_neigh_bcast_ms = 0;
            if (g_rf_cfg.mesh.enabled && now_ms >= s_next_neigh_bcast_ms) {
                if (s_next_neigh_bcast_ms != 0) {
                    enqueue_neighbour_beacon(now_ms + 200 + (esp_random() % 800));
                }
                s_next_neigh_bcast_ms = now_ms + LORA_NEIGH_BCAST_PERIOD_MS + (esp_random() % LORA_NEIGH_BCAST_JITTER_MS);
            }
        }

        /* Reactive TIME offer: a peer relayed values without a clock (UTC=0) and we hold adoptable
         * time -> send a standalone TIME now (jittered), instead of waiting out the ~1 h fallback.
         * Cleared when any valid mesh UTC is heard, so only one holder actually transmits. */
        if (g_rf_cfg.mesh.enabled && s_time_help_due_ms != 0 && now_ms >= s_time_help_due_ms) {
            s_time_help_due_ms = 0;
            uint32_t utc = (uint32_t)time(NULL);
            if (utc >= 1700000000 && s_time_tier >= TIME_TIER_MESH) {
                enqueue_time_broadcast(utc);
            }
        }

        /* Standalone TIME, decoupled from SNTP (§3.2 stage 5): an odd-period fallback that fires only
         * when no UTC has travelled the mesh (a RETRANSMIT piggybacks it) within the last hour. In
         * normal operation retransmits keep s_last_mesh_utc_ms fresh, so this almost never triggers. */
        {
            static uint32_t s_next_time_ms = 0;
            if (g_rf_cfg.mesh.enabled && now_ms >= s_next_time_ms) {
                if (s_next_time_ms != 0) {
                    uint32_t utc = (uint32_t)time(NULL);
                    bool mesh_has_utc = (s_last_mesh_utc_ms != 0) &&
                                        ((uint32_t)(now_ms - s_last_mesh_utc_ms) < LORA_TIME_SUPPRESS_MS);
                    if (utc >= 1700000000 && !mesh_has_utc) {
                        enqueue_time_broadcast(utc);
                    }
                }
                s_next_time_ms = now_ms + LORA_TIME_FALLBACK_MS + (esp_random() % 120000);
            }
        }

        /* Downlink jobs: console requests, RX1 transmission of an armed downlink */
        dl_take_request();
        dl_tx_service(now_ms);

        /* Re-announce active downlink jobs periodically so a peer keeps holding (DL_ANNOUNCE §3.2). */
        if (g_rf_cfg.mesh.enabled) {
            for (int di = 0; di < (int)g_device_count; di++) {
                dl_job_t *jj = &s_dl_job[di];
                if (jj->state == DL_IDLE) continue;
                /* Signed compare: announce_ms may be slightly in the future when the job was just
                 * created this iteration (now_ms was sampled before dl_take_request). */
                if ((int32_t)(now_ms - jj->announce_ms) < (int32_t)LORA_DL_ANNOUNCE_PERIOD_MS) continue;
                uint32_t iv = g_devices[di].report_interval_sec ? g_devices[di].report_interval_sec : 300;
                uint32_t ttl = iv * 2;
                if (ttl < LORA_DL_ANNOUNCE_TTL_MIN) ttl = LORA_DL_ANNOUNCE_TTL_MIN;
                if (ttl > LORA_DL_ANNOUNCE_TTL_MAX) ttl = LORA_DL_ANNOUNCE_TTL_MAX;
                if (enqueue_announce(g_devices[di].dev_addr, jj->prio, (uint16_t)ttl,
                                     now_ms + (esp_random() % 200))) {
                    jj->announce_ms = now_ms;
                }
            }
        }

        /* Retransmit coordination: advance CLAIM slots / held retransmits (§3.3 stage 4) */
        rtx_service(now_ms);

        /* Test frame injection (serial console): feed a built v2 frame into the RX path from this
         * task; skip while a real TX / RX is in progress so it never clobbers a live frame */
        if (s_test_rx_len && !g_tx_in_progress && !s_rx_busy) {
            uint16_t n = s_test_rx_len;
            ESP_LOGW(TAG, "[P2P-TEST] injecting a %u-byte frame into the RX path", n);
            OnRxDone(s_test_rx_buf, n, -80, 8);
            s_test_rx_len = 0;
        }

        /* Desensitized receiver: detection result of the 3 s samples, restart ladder */
        desense_poll(now_ms);

        /* Console RF diagnostics: one radio access per cycle */
        if (!g_tx_in_progress && !desense_active()) {
            rf_diag_step(now_ms);
        }

        /* Off-channel (scan or frequency override): no transmissions; frames due meanwhile are
         * dropped instead of being sent on a foreign frequency */
        if (!g_tx_in_progress && (s_diag_mode == RF_DIAG_SCAN || s_freq_override_hz != 0)) {
            for (size_t i = 0; i < MAX_TX_QUEUE_SIZE; i++) {
                if (g_tx_queue[i].valid && now_ms >= g_tx_queue[i].target_timestamp_ms) {
                    ESP_LOGW("lora_rf", "[RF] TX type %d dropped (off-channel diagnostics)", g_tx_queue[i].msg_type);
                    g_tx_queue[i].valid = false;
                }
            }
        }

        /* Process the P2P TX queue if no transmission is active and no RX1 downlink is armed (it must
         * not find the radio busy; a running desense ladder yields to it inside desense_poll; other
         * frames wait the few hundred ms it takes) */
        if (!g_tx_in_progress && !desense_active() && !s_dl_tx.armed) {
            int selected_idx = -1;
            for (size_t i = 0; i < MAX_TX_QUEUE_SIZE; i++) {
                if (g_tx_queue[i].valid && now_ms >= g_tx_queue[i].target_timestamp_ms) {
                    selected_idx = (int)i;
                    break;
                }
            }

            if (selected_idx >= 0) {
                lora_tx_frame_t *frame = &g_tx_queue[selected_idx];

                ESP_LOGI(TAG, "Transmitting Frame from TX Queue! Type: %d, DevAddr: 0x%08lX, IQ Inverted: %d",
                         frame->msg_type, (unsigned long)frame->dev_addr, frame->iq_inverted);

                g_tx_in_progress = true;
                s_tx_start_ms = now_ms;
                s_rx_busy = false;   /* a TX ends any reception */
                s_rfd.tx++;

                uint8_t bw_idx = 0;
                if (g_rf_cfg.rf_bandwidth_khz >= 500) bw_idx = 2;
                else if (g_rf_cfg.rf_bandwidth_khz >= 250) bw_idx = 1;

                uint8_t cr = g_rf_cfg.rf_coding_rate;
                if (cr > 4) cr = cr - 4;

                Radio.SetTxConfig(
                    MODEM_LORA,
                    frame->tx_power_dbm,
                    0,
                    bw_idx,
                    g_rf_cfg.rf_spreading_factor,
                    cr,
                    g_rf_cfg.rf_preamble_len,
                    false,
                    true,
                    0, 0,
                    frame->iq_inverted,
                    3000
                );

                Radio.Send(frame->raw_payload, frame->payload_len);
                frame->valid = false;
            }
        }

        /* RF diagnostics line */
        static uint32_t last_rf_diag = 0;
        if (now_ms - last_rf_diag >= LORA_RF_DIAG_PERIOD_MS) {
            last_rf_diag = now_ms;
            rf_diag_report(!g_tx_in_progress);
        }

        /* Heartbeat / Noise Floor Logging & UI Event */
        static uint32_t last_rssi_check = 0;
        if (now_ms - last_rssi_check >= 3000) {
            last_rssi_check = now_ms;
            s_last_noise_floor = Radio.Rssi(MODEM_LORA);
            if (!g_tx_in_progress && s_diag_mode != RF_DIAG_SCAN && s_freq_override_hz == 0 &&
                !desense_active()) {
                rf_diag_noise_sample(s_last_noise_floor, s_rx_busy);
                desense_sample(s_last_noise_floor, s_rx_busy);
            }

            struct view_data_lora_diag diag_evt = {
                .rssi = 0,
                .snr = 0,
                .noise_floor = s_last_noise_floor,
                .dev_addr = 0,
                .dev_name = ""
            };
            esp_event_post_to(view_event_handle, VIEW_EVENT_BASE, VIEW_EVENT_LORA_DIAG_DATA, &diag_evt, sizeof(diag_evt), portMAX_DELAY);
        }
    }

    /* Device Watchdog & Header Status Aggregator (Runs every 5 seconds) */
    static uint32_t last_watchdog_check = 0;
    if (now_ms - last_watchdog_check >= 5000) {
        last_watchdog_check = now_ms;

        if (g_device_count == 0 || !g_radio_active) {
            gui_header_update_lora(LORA_STATUS_UNINIT);
        } else {
            bool has_timeout = false;
            bool has_waiting = false;

            for (uint8_t i = 0; i < g_device_count; i++) {
                lora_device_status_t *st = &s_device_status[i];
                uint32_t elapsed_sec = (now_ms - st->last_seen_ms) / 1000;

                if (st->last_seen_ts == 0) {
                    /* Never received a packet since boot */
                    if (elapsed_sec > st->timeout_sec) {
                        st->state = LORA_DEV_ST_TIMEOUT;
                        has_timeout = true;
                    } else {
                        st->state = LORA_DEV_ST_WAITING;
                        has_waiting = true;
                    }
                } else {
                    /* Active tracking */
                    if (elapsed_sec > st->timeout_sec) {
                        st->state = LORA_DEV_ST_TIMEOUT;
                        has_timeout = true;
                    } else {
                        st->state = LORA_DEV_ST_ONLINE;
                    }
                }
            }

            /* Priority evaluation for header icon: Red (Timeout) > Orange (Waiting) > Green (Active) */
            if (has_timeout) {
                gui_header_update_lora(LORA_STATUS_TIMEOUT);
            } else if (has_waiting) {
                gui_header_update_lora(LORA_STATUS_WAITING);
            } else {
                gui_header_update_lora(LORA_STATUS_ACTIVE);
            }
        }
    }
}

size_t lora_model_get_device_status_count(void) {
    return g_device_count;
}

const lora_device_status_t* lora_model_get_device_status(size_t index) {
    if (index >= g_device_count) return NULL;
    return &s_device_status[index];
}

size_t lora_model_get_neighbour_count(void) {
    return s_neighbour_count;
}

const lora_neighbour_t* lora_model_get_neighbour(size_t index) {
    if (index >= s_neighbour_count) return NULL;
    return &s_neighbour_table[index];
}

size_t lora_model_get_unknown_count(void) {
    return s_unknown_count;
}

/* Index 0 = newest. The ring stores the newest at s_unknown_head and grows backwards. */
const lora_unknown_rx_t* lora_model_get_unknown(size_t index) {
    if (index >= s_unknown_count) return NULL;
    size_t slot = (s_unknown_head + MAX_LORA_UNKNOWN_RX - index) % MAX_LORA_UNKNOWN_RX;
    return &s_unknown_table[slot];
}

void lora_model_set_device_interval(uint32_t dev_addr, uint32_t interval_sec) {
    for (uint8_t i = 0; i < g_device_count; i++) {
        if (s_device_status[i].dev_addr == dev_addr) {
            s_device_status[i].interval_sec = (interval_sec > 0) ? interval_sec : 300;
            s_device_status[i].timeout_sec = (uint32_t)(s_device_status[i].interval_sec * 2.025f);
            ESP_LOGI(TAG, "Updated Watchdog interval for 0x%08lX: %lu s (Timeout: %lu s)",
                     (unsigned long)dev_addr, (unsigned long)s_device_status[i].interval_sec,
                     (unsigned long)s_device_status[i].timeout_sec);
            break;
        }
    }
}

lora_device_config_t* lora_model_get_device_by_addr(uint32_t dev_addr) {
    for (size_t i = 0; i < g_device_count; i++) {
        if (g_devices[i].enabled && g_devices[i].dev_addr == dev_addr) {
            return &g_devices[i];
        }
    }
    return NULL;
}

int lora_model_crossed_severity(uint32_t dev_addr, const char *key, float value, bool *has_thresholds) {
    if (has_thresholds) *has_thresholds = false;
    lora_device_config_t *dev = lora_model_get_device_by_addr(dev_addr);
    if (!dev || !key) return -1;

    int severity = -1;
    for (uint8_t t = 0; t < dev->threshold_count; t++) {
        const lora_threshold_config_t *th = &dev->thresholds[t];
        if (!th->valid || strcmp(th->key, key) != 0) continue;
        if (has_thresholds) *has_thresholds = true;

        float limit, hyst;
        lora_model_resolve_threshold(dev, th, &limit, &hyst);
        bool crossed = (th->op == 0) ? (value < limit) : (value > limit);
        /* Lower number = more severe (0 danger, 1 warning, 2 info) */
        if (crossed && (severity < 0 || th->severity < severity)) severity = th->severity;
    }
    return severity;
}

void lora_model_resolve_threshold(const lora_device_config_t *dev, const lora_threshold_config_t *th,
                                  float *out_val, float *out_hyst) {
    if (!dev || !th) return;

    float val = th->threshold_val;
    float hyst = th->hysteresis_val;

    if (th->is_percent) {
        /* Reference range: limits[key], else tank depth, else 0..100 */
        float ref_min = 0.0f;
        float ref_max = (dev->geometry.max_depth_cm > 0.0f) ? dev->geometry.max_depth_cm : 100.0f;
        for (uint8_t l = 0; l < dev->limit_count; l++) {
            if (dev->limits[l].valid && strcmp(dev->limits[l].key, th->key) == 0) {
                ref_min = dev->limits[l].val_min;
                ref_max = dev->limits[l].val_max;
                break;
            }
        }
        float span = ref_max - ref_min;
        val = ref_min + (th->threshold_val / 100.0f) * span;
        hyst = (th->hysteresis_val / 100.0f) * span;
    }

    if (out_val) *out_val = val;
    if (out_hyst) *out_hyst = fabsf(hyst);
}