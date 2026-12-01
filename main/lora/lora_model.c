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
#include <stdlib.h>
#include <math.h>
#include "rp2040.h"
#include "mbedtls/aes.h"
#include "mbedtls/cmac.h"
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
/* Radio (re)configuration requested by the UART task (0x35), applied by the LoRa task:
 * the SX1262 init takes ~250 ms (reset, calibration, TCXO start-up) and must neither block
 * UART reception nor touch the radio from a second task */
static volatile bool        s_rf_apply_pending = false;

static lora_dup_entry_t     s_dup_cache[DUP_CACHE_SIZE];
static uint8_t              s_dup_idx = 0;


/* ── Device & Peer Runtime Tracking Tables ──────────────────────────────── */

static lora_device_status_t s_device_status[MAX_LORA_DEVICES];
static lora_p2p_peer_t      s_peer_table[MAX_LORA_PEERS];
static size_t               s_peer_count = 0;

/**
 * @brief Record or refresh a P2P Mesh peer in the tracking table.
 */
static void _record_p2p_peer(uint32_t dev_addr, int16_t rssi, int8_t snr, uint8_t ttl) {
    uint32_t now_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    uint32_t now_utc = (uint32_t)time(NULL);

    /* Search existing entry for this relayed sensor stream */
    for (size_t i = 0; i < s_peer_count; i++) {
        if (s_peer_table[i].valid && s_peer_table[i].last_dev_relayed == dev_addr) {
            s_peer_table[i].last_seen_ms = now_ms;
            s_peer_table[i].last_seen_ts = now_utc;
            s_peer_table[i].last_rssi = rssi;
            s_peer_table[i].last_snr = snr;
            s_peer_table[i].last_ttl = ttl;
            s_peer_table[i].packet_count++;
            return;
        }
    }

    /* Allocate new peer slot */
    if (s_peer_count < MAX_LORA_PEERS) {
        size_t idx = s_peer_count++;
        s_peer_table[idx].last_dev_relayed = dev_addr;
        s_peer_table[idx].last_seen_ms = now_ms;
        s_peer_table[idx].last_seen_ts = now_utc;
        s_peer_table[idx].last_rssi = rssi;
        s_peer_table[idx].last_snr = snr;
        s_peer_table[idx].last_ttl = ttl;
        s_peer_table[idx].packet_count = 1;
        s_peer_table[idx].valid = true;
    }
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
    for (size_t i = 0; i < MAX_TX_QUEUE_SIZE; i++) {
        if (!g_tx_queue[i].valid) continue;
        if (downlink_only && g_tx_queue[i].msg_type != TX_TYPE_LORAWAN_DOWNLINK) continue;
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
        vTaskDelay(pdMS_TO_TICKS(10));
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
 * @brief P2P Mesh Payload Encryption/Decryption using AES-128 CTR Mode with Mesh Key
 */
static void lora_mesh_cipher_payload(const uint8_t *key, uint32_t dev_addr, uint16_t fcnt,
                                     const uint8_t *input, size_t size, uint8_t *output) {
    if (!key || !input || !output || size == 0) return;

    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    mbedtls_aes_setkey_enc(&aes, key, 128);

    uint8_t block_a[16] = {0};
    uint8_t s_block[16] = {0};

    block_a[0] = 0x4D; /* 'M' for Mesh */
    memcpy(&block_a[1], &dev_addr, 4);
    memcpy(&block_a[5], &fcnt, 2);

    size_t num_blocks = (size + 15) / 16;
    for (size_t b = 0; b < num_blocks; b++) {
        block_a[15] = (uint8_t)(b + 1);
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

void lora_model_purge_downlink_for_devaddr(uint32_t dev_addr) {
    for (size_t i = 0; i < MAX_TX_QUEUE_SIZE; i++) {
        if (g_tx_queue[i].valid && g_tx_queue[i].dev_addr == dev_addr &&
            g_tx_queue[i].msg_type == TX_TYPE_LORAWAN_DOWNLINK) {
            
            if (g_tx_queue[i].is_auto_reaction) {
                g_tx_queue[i].valid = false;
                ESP_LOGI(TAG, "PURGED auto-reaction downlink for DevAddr 0x%08lX", (unsigned long)dev_addr);
            } else {
                g_tx_queue[i].target_timestamp_ms = 0;
                ESP_LOGI(TAG, "DEFERRED manual command for DevAddr 0x%08lX to next RX1 window", (unsigned long)dev_addr);
            }
        }
    }
}

bool lora_model_enqueue_downlink(uint32_t dev_addr, uint8_t fport, uint32_t fcnt_down,
                                 const uint8_t *raw_cmd, size_t cmd_len,
                                 uint32_t target_ts_ms,
                                 const uint8_t *app_skey, const uint8_t *nwk_skey) {
    if (!raw_cmd || cmd_len == 0 || !app_skey || !nwk_skey) return false;

    int slot = -1;
    for (size_t i = 0; i < MAX_TX_QUEUE_SIZE; i++) {
        if (!g_tx_queue[i].valid) {
            slot = (int)i;
            break;
        }
    }

    if (slot < 0) {
        ESP_LOGE(TAG, "TX Queue Full! Cannot enqueue LoRaWAN downlink.");
        return false;
    }

    lora_tx_frame_t *frame = &g_tx_queue[slot];
    memset(frame, 0, sizeof(lora_tx_frame_t));

    /* 1. MHDR (Unconfirmed Data Down) */
    frame->raw_payload[0] = 0x60;

    /* 2. FHDR: DevAddr (4B) + FCtrl (1B) + FCnt (2B) */
    memcpy(&frame->raw_payload[1], &dev_addr, 4);
    frame->raw_payload[5] = 0x00; /* FCtrl */
    uint16_t fcnt16 = (uint16_t)(fcnt_down & 0xFFFF);
    memcpy(&frame->raw_payload[6], &fcnt16, 2);

    /* 3. FPort */
    frame->raw_payload[8] = fport;

    /* 4. Encrypt FRMPayload using AppSKey in Downlink direction (dir = 0x01) */
    lorawan_cipher_payload(app_skey, dev_addr, 0x01, fcnt_down, raw_cmd, cmd_len, &frame->raw_payload[9]);

    size_t msg_len = 9 + cmd_len;

    /* 5. Calculate MIC using NwkSKey in Downlink direction (dir = 0x01) */
    uint8_t mic[4];
    lorawan_calculate_mic(nwk_skey, dev_addr, 0x01, fcnt_down, frame->raw_payload, msg_len, mic);
    memcpy(&frame->raw_payload[msg_len], mic, 4);

    frame->payload_len = (uint8_t)(msg_len + 4);
    frame->target_timestamp_ms = target_ts_ms;
    frame->iq_inverted = true; /* Class A Downlinks use inverted IQ */
    frame->tx_power_dbm = 14;
    frame->msg_type = TX_TYPE_LORAWAN_DOWNLINK;
    frame->dev_addr = dev_addr;
    frame->trigger_fcnt = fcnt16;
    frame->is_auto_reaction = true;
    frame->valid = true;

    ESP_LOGI(TAG, "Enqueued LoRaWAN Downlink for DevAddr 0x%08lX (Target: %lu ms, %u bytes)",
             (unsigned long)dev_addr, (unsigned long)target_ts_ms, frame->payload_len);
    return true;
}

bool lora_model_enqueue_claim(uint32_t dev_addr, uint32_t target_ts_ms) {
    int slot = -1;
    for (size_t i = 0; i < MAX_TX_QUEUE_SIZE; i++) {
        if (!g_tx_queue[i].valid) {
            slot = (int)i;
            break;
        }
    }

    if (slot < 0) {
        ESP_LOGE(TAG, "TX Queue Full! Cannot enqueue CLAIM broadcast.");
        return false;
    }

    lora_tx_frame_t *frame = &g_tx_queue[slot];
    memset(frame, 0, sizeof(lora_tx_frame_t));

    /* P2P CLAIM Header: SyncWord (0x34) + Type 0x01 + DevAddr (4B) */
    frame->raw_payload[0] = (uint8_t)(g_rf_cfg.sync_word);
    frame->raw_payload[1] = 0x01; /* MsgType: P2P_CLAIM */
    memcpy(&frame->raw_payload[2], &dev_addr, 4);

    frame->payload_len = 6;
    frame->target_timestamp_ms = target_ts_ms;
    frame->iq_inverted = false; /* P2P uses normal IQ */
    frame->tx_power_dbm = 14;
    frame->msg_type = TX_TYPE_P2P_CLAIM;
    frame->dev_addr = dev_addr;
    frame->valid = true;

    ESP_LOGI(TAG, "Enqueued P2P CLAIM for DevAddr 0x%08lX (Target: %lu ms)",
             (unsigned long)dev_addr, (unsigned long)target_ts_ms);
    return true;
}

bool lora_model_enqueue_retransmit(uint32_t dev_addr, uint16_t fcnt, uint8_t fport,
                                   uint8_t ttl, const uint8_t *raw_tlv, size_t tlv_len,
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

    /* P2P RETRANSMIT Header (14 Bytes):
       Byte 0: SyncWord (e.g. 0x34)
       Byte 1: Type (0x02 = TX_TYPE_P2P_RETRANSMIT)
       Bytes 2..5: DevAddr (4B)
       Byte 6: TTL (4 bits)
       Bytes 7..8: FCnt (2B)
       Byte 9: FPort (1B)
       Bytes 10..13: UTC Timestamp (4B)
    */
    frame->raw_payload[0] = (uint8_t)(g_rf_cfg.sync_word);
    frame->raw_payload[1] = 0x02; /* TX_TYPE_P2P_RETRANSMIT */
    memcpy(&frame->raw_payload[2], &dev_addr, 4);
    frame->raw_payload[6] = ttl & 0x0F;
    memcpy(&frame->raw_payload[7], &fcnt, 2);
    frame->raw_payload[9] = fport;

    /* Insert current UTC timestamp (0 if RTC is not yet synced) */
    uint32_t current_utc = (uint32_t)time(NULL);
    if (current_utc < 1700000000) current_utc = 0;
    memcpy(&frame->raw_payload[10], &current_utc, 4);

    /* Encrypt raw TLV payload starting at byte 14 using Mesh AES key */
    lora_mesh_cipher_payload(g_rf_cfg.mesh.aes_key, dev_addr, fcnt, raw_tlv, tlv_len, &frame->raw_payload[14]);

    frame->payload_len = (uint8_t)(14 + tlv_len);
    frame->target_timestamp_ms = target_ts_ms;
    frame->iq_inverted = false; /* P2P Mesh uses normal IQ */
    frame->tx_power_dbm = 14;
    frame->msg_type = TX_TYPE_P2P_RETRANSMIT;
    frame->dev_addr = dev_addr;
    frame->trigger_fcnt = fcnt;
    frame->is_auto_reaction = false;
    frame->valid = true;

    ESP_LOGI(TAG, "Enqueued P2P RETRANSMIT for DevAddr 0x%08lX (TTL: %u, UTC: %lu, Target: %lu ms, %u bytes)",
             (unsigned long)dev_addr, ttl, (unsigned long)current_utc, (unsigned long)target_ts_ms, frame->payload_len);
    return true;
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

/* ── Standalone Time Broadcast Enqueue Helper ─────────────────────────── */

/* Runs in the LoRa task only (TX queue owner). Jitter comes from the ESP32 RNG: Radio.Random()
 * would switch the SX1262 to STDBY_RC with all radio IRQs disabled until the next RX/TX setup. */
static bool enqueue_time_broadcast(uint32_t utc_timestamp) {
    if (!g_rf_cfg.mesh.enabled || utc_timestamp < 1700000000) return false;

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

    frame->raw_payload[0] = (uint8_t)(g_rf_cfg.sync_word);
    frame->raw_payload[1] = 0x03; /* TX_TYPE_P2P_TIME */
    memcpy(&frame->raw_payload[2], &g_rf_cfg.mesh.network_id, 2);
    memcpy(&frame->raw_payload[4], &utc_timestamp, 4);

    frame->payload_len = 8;
    frame->target_timestamp_ms = xTaskGetTickCount() * portTICK_PERIOD_MS + 100 + (esp_random() % 500);
    frame->iq_inverted = false;
    frame->tx_power_dbm = 14;
    frame->msg_type = TX_TYPE_P2P_RETRANSMIT;
    frame->valid = true;

    ESP_LOGI(TAG, "Enqueued Standalone P2P Time Broadcast (UTC: %lu)", (unsigned long)utc_timestamp);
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
    ESP_LOGI(TAG, "LoRa Packet Received! Size: %u bytes | RSSI: %d dBm | SNR: %d dB", size, rssi, snr);

    /* 1. Check for incoming P2P CLAIM broadcast from another display (Type 0x01) */
    if (size == 6 && payload[0] == (uint8_t)(g_rf_cfg.sync_word) && payload[1] == 0x01) {
        uint32_t claimed_dev_addr = 0;
        memcpy(&claimed_dev_addr, &payload[2], 4);
        ESP_LOGI(TAG, "P2P CLAIM received from another display for DevAddr: 0x%08lX", (unsigned long)claimed_dev_addr);
        
        /* Purge our own pending downlink from queue to avoid collision or double-sending */
        lora_model_purge_downlink_for_devaddr(claimed_dev_addr);
        Radio.RxBoosted(0);
        return;
    }

    /* 2. Check for incoming Standalone P2P Time Broadcast (Type 0x03) */
    if (size == 8 && payload[0] == (uint8_t)(g_rf_cfg.sync_word) && payload[1] == 0x03) {
        uint16_t net_id = 0;
        memcpy(&net_id, &payload[2], 2);

        /* Verify matching Mesh Network ID */
        if (net_id == g_rf_cfg.mesh.network_id) {
            uint32_t remote_utc = 0;
            memcpy(&remote_utc, &payload[4], 4);

            /* Synchronize local RTC if time is valid and device is not synced via NTP */
            if (remote_utc > 1700000000 && !s_time_synced_via_ntp) {
                extern void time_service_apply_sync(uint32_t utc_sec, uint8_t flag);
                time_service_apply_sync(remote_utc, 0x01);
                ESP_LOGI(TAG, "RTC & RP2040 synced via P2P Time: %lu", (unsigned long)remote_utc);
            }
        }
        Radio.RxBoosted(0);
        return;
    }

    /* 3. Check for incoming P2P RETRANSMIT broadcast with piggybacked timestamp (Type 0x02) */
    if (size >= 14 && payload[0] == (uint8_t)(g_rf_cfg.sync_word) && payload[1] == 0x02) {
        uint32_t rx_dev_addr = 0;
        memcpy(&rx_dev_addr, &payload[2], 4);
        uint8_t ttl = payload[6] & 0x0F;
        uint16_t fcnt = payload[7] | (payload[8] << 8);
        uint8_t fport = payload[9];
        uint32_t remote_utc = 0;
        memcpy(&remote_utc, &payload[10], 4);
        size_t tlv_len = size - 14;

        /* Clock offset sender - receiver (both valid): shows whether master and listener agree */
        uint32_t local_utc = (uint32_t)time(NULL);
        long utc_offset = (remote_utc > 1700000000 && local_utc > 1700000000) ? (long)remote_utc - (long)local_utc : 0;
        ESP_LOGI(TAG, "P2P RETRANSMIT frame received for DevAddr: 0x%08lX (FCnt: %u, TTL: %u, Size: %u, "
                 "remote UTC %lu, offset %ld s)",
                 (unsigned long)rx_dev_addr, fcnt, ttl, (unsigned)tlv_len, (unsigned long)remote_utc, utc_offset);

        /* DevAddr whitelist check: only accept retransmitted frames for known enabled devices */
        int matched_idx = -1;
        for (uint8_t i = 0; i < g_device_count; i++) {
            if (g_devices[i].enabled && g_devices[i].dev_addr == rx_dev_addr) {
                matched_idx = (int)i;
                break;
            }
        }
        if (matched_idx < 0) {
            s_rfd.unknown++;
            ESP_LOGW(TAG, "Ignored P2P RETRANSMIT from unknown DevAddr: 0x%08lX", (unsigned long)rx_dev_addr);
            Radio.RxBoosted(0);
            return;
        }

        /* Update device runtime status and record P2P peer activity BEFORE duplicate check */
        lora_device_status_t *st = &s_device_status[matched_idx];
        st->last_seen_ms = now_ms;
        st->last_seen_ts = (uint32_t)time(NULL);
        st->last_rssi = rssi;
        st->last_snr = snr;
        st->last_fcnt = fcnt;
        st->rx_count++;
        st->is_p2p_relayed = true;
        st->state = LORA_DEV_ST_ONLINE;

        _record_p2p_peer(rx_dev_addr, rssi, snr, ttl);

        /* STEP 1: Process timestamp FIRST before evaluating duplicate cache */
        if (remote_utc > 1700000000 && !s_time_synced_via_ntp) {
            extern void time_service_apply_sync(uint32_t utc_sec, uint8_t flag);
            time_service_apply_sync(remote_utc, 0x01);
            ESP_LOGI(TAG, "RTC & RP2040 synced via P2P Time: %lu", (unsigned long)remote_utc);
        }

        /* STEP 2: Anti-looping duplicate telemetry check */
        if (is_duplicate_frame(rx_dev_addr, fcnt)) {
            s_rfd.dup++;
            ESP_LOGI(TAG, "Duplicate P2P RETRANSMIT telemetry frame discarded (DevAddr: 0x%08lX, FCnt: %u)",
                     (unsigned long)rx_dev_addr, fcnt);
            Radio.RxBoosted(0);
            return;
        }
        add_duplicate_frame(rx_dev_addr, fcnt);
        s_rfd.p2p++;

        /* STEP 3: Decrypt Mesh payload and construct synthetic LoRaWAN frame for RP2040 */
        uint8_t decrypted_tlv[200] = {0};
        if (tlv_len > sizeof(decrypted_tlv)) tlv_len = sizeof(decrypted_tlv);
        lora_mesh_cipher_payload(g_rf_cfg.mesh.aes_key, rx_dev_addr, fcnt, &payload[14], tlv_len, decrypted_tlv);

        uint8_t synthetic_frame[256] = {0};
        synthetic_frame[0] = 0x40; /* Unconfirmed Data Up MHDR */
        memcpy(&synthetic_frame[1], &rx_dev_addr, 4);
        synthetic_frame[5] = 0x00;
        memcpy(&synthetic_frame[6], &fcnt, 2);
        synthetic_frame[8] = fport;
        memcpy(&synthetic_frame[9], decrypted_tlv, tlv_len);
        size_t synthetic_len = 9 + tlv_len + 4; /* +4 dummy MIC bytes */

        /* Forward decrypted frame to RP2040 via UART (Cmd 0x36) */
        int ret = rp2040_send_lora_raw_frame(rx_dev_addr, rssi, snr, synthetic_frame, (uint8_t)synthetic_len);
        if (ret > 0) {
            ESP_LOGI(TAG, "Forwarded decrypted P2P RETRANSMIT frame to RP2040 (DevAddr: 0x%08lX)", (unsigned long)rx_dev_addr);
        }

        /* Propagate Mesh Frame if TTL > 1 */
        if (g_rf_cfg.mesh.enabled && ttl > 1) {
            // 1500 ms base delay ensures RX1 downlink is done; max 2800 ms ensures finish before packet 2
            uint32_t retransmit_delay = 1500 + (esp_random() % 1300);
            uint32_t retransmit_ts = now_ms + retransmit_delay;
            lora_model_enqueue_retransmit(rx_dev_addr, fcnt, fport, ttl - 1, decrypted_tlv, tlv_len, retransmit_ts);
        }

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
        } else {
            s_rfd.unknown++;
            ESP_LOGW(TAG, "Ignored frame from unknown DevAddr: 0x%08lX", (unsigned long)rx_dev_addr);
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
                fcnt32 = ((uint32_t)st->fcnt_high << 16) | hdr.fcnt16;
            } else if (lorawan_verify_uplink(matched, st, payload, size, hdr.fcnt16, &fcnt32)) {
                mic_state = "ok";
            } else {
                s_rfd.mic_fail++;
                if (LORA_UPLINK_MIC_STRICT || st->mic_verified) {
                    ESP_LOGW(TAG, "Uplink MIC mismatch for '%s' (FCnt %u, %u bytes): corrupted frame or foreign device "
                             "with the same DevAddr - dropped", matched->device_name, hdr.fcnt16, size);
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

        /* Generic JSON-driven reaction evaluation */
        if (matched && matched->reaction.valid && frm_len > 0 && fport == matched->reaction.trigger_fport) {
            if (payload[frm_idx] == matched->reaction.trigger_prefix) {
                ESP_LOGI(TAG, "REACTION MATCH: Device '%s' triggered FPort %u (Prefix: 0x%02X)",
                         matched->device_name, fport, matched->reaction.trigger_prefix);

                /* 1. Calculate random CLAIM delay between 30 ms and 700 ms */
                uint32_t claim_delay = 30 + (esp_random() % 670);
                uint32_t claim_ts = now_ms + claim_delay;

                /* 2. Enqueue P2P CLAIM broadcast */
                lora_model_enqueue_claim(rx_dev_addr, claim_ts);

                /* 3. Enqueue LoRaWAN Downlink with FCntDown = FCntUp from Sensor */
                uint32_t rx1_ts = now_ms + 980;
                lora_model_enqueue_downlink(rx_dev_addr, matched->reaction.target_fport, fcnt32,
                                            matched->reaction.payload_bytes, matched->reaction.payload_len,
                                            rx1_ts, matched->app_skey, matched->nwk_skey);
            }
        }

        /* Enqueue P2P Mesh Retransmit broadcast or Standalone Time Broadcast */
        if (g_rf_cfg.mesh.enabled && matched && frm_len > 0) {
            if (g_rf_cfg.mesh.broadcast_ttl > 0) {
                // 1500 ms base delay ensures RX1 downlink is done; max 2800 ms ensures finish before packet 2
                uint32_t retransmit_delay = 1500 + (esp_random() % 1300);
                uint32_t retransmit_ts = now_ms + retransmit_delay;
                lora_model_enqueue_retransmit(rx_dev_addr, (uint16_t)(fcnt32 & 0xFFFF), fport, g_rf_cfg.mesh.broadcast_ttl,
                                              &payload[frm_idx], frm_len, retransmit_ts);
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
            if (g_tx_queue[i].valid && g_tx_queue[i].msg_type != TX_TYPE_LORAWAN_DOWNLINK) {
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

    /* Reset device array and alarm evaluator in preparation for incoming streamed chunks */
    g_device_count = 0;
    memset(g_devices, 0, sizeof(g_devices));
    alarm_evaluator_clear_rules();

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

void lora_model_on_rp2040_device_received(const uint8_t *buf, size_t len) {
    if (len < 3 + sizeof(lora_device_config_t)) {
        ESP_LOGE(TAG, "Device chunk truncated: got %u bytes", (unsigned)len);
        return;
    }

    uint8_t dev_idx = buf[1];
    uint8_t total_devs = buf[2];

    if (dev_idx >= MAX_LORA_DEVICES) {
        ESP_LOGW(TAG, "Device index %u exceeds max limit (%d)", dev_idx, MAX_LORA_DEVICES);
        return;
    }

    /* Copy device configuration */
    memcpy(&g_devices[dev_idx], &buf[3], sizeof(lora_device_config_t));
    if (dev_idx + 1 > g_device_count) {
        g_device_count = dev_idx + 1;
    }

    const lora_device_config_t *dev = &g_devices[dev_idx];

    /* Initialize runtime status for watchdog tracking */
    lora_device_status_t *st = &s_device_status[dev_idx];
    memset(st, 0, sizeof(lora_device_status_t));
    st->dev_addr = dev->dev_addr;
    strlcpy(st->name, dev->device_name, sizeof(st->name));
    
    /* Nominal interval from device JSON "report_interval_sec" (RP2040 defaults it to 300 s) */
    st->interval_sec = (dev->report_interval_sec > 0) ? dev->report_interval_sec : 300;
    st->timeout_sec = (uint32_t)(st->interval_sec * 2.025f);
    st->state = LORA_DEV_ST_WAITING;
    st->last_seen_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);

    ESP_LOGI(TAG, "Loaded Streamed Device [%u/%u]: Name='%s', DevAddr=0x%08lX (Watchdog Timeout: %lu s)",
             dev_idx + 1, total_devs, dev->device_name, (unsigned long)dev->dev_addr, (unsigned long)st->timeout_sec);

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

        alarm_evaluator_register_rule(&rule);
    }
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
        uint16_t irq = SX126xGetIrqStatus();
        if (irq != 0) {
            /* RadioIrqProcess() clears what it reads, so each set bit here is a new event */
            if (irq & IRQ_PREAMBLE_DETECTED) s_rfd.irq_preamble++;
            if (irq & IRQ_HEADER_VALID)      s_rfd.irq_hdr_ok++;
            if (irq & IRQ_HEADER_ERROR)      s_rfd.irq_hdr_err++;
            if (irq & IRQ_CRC_ERROR)         s_rfd.irq_crc_err++;
            if (irq & IRQ_RX_DONE)           s_rfd.irq_rx_done++;
            if (irq & IRQ_RX_TX_TIMEOUT)     s_rfd.irq_timeout++;
            ESP_LOGI(TAG, "RAW SX1262 IRQ: 0x%04X | Preamble:%d | SyncOk:%d | HdrOk:%d | HdrErr:%d | CrcErr:%d | RxDone:%d",
                     irq,
                     (irq & 0x0004) ? 1 : 0,  /* Bit 2: Preamble Detected */
                     (irq & 0x0008) ? 1 : 0,  /* Bit 3: SyncWord Valid */
                     (irq & 0x0010) ? 1 : 0,  /* Bit 4: Header Valid */
                     (irq & 0x0020) ? 1 : 0,  /* Bit 5: Header Error */
                     (irq & 0x0040) ? 1 : 0,  /* Bit 6: CRC Error */
                     (irq & 0x0002) ? 1 : 0   /* Bit 1: RX Done */
            );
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

        /* Process TX Queue if no transmission is active (a running desense ladder yields to a due
         * downlink inside desense_poll; other frames wait the few hundred ms it takes) */
        if (!g_tx_in_progress && !desense_active()) {
            int selected_idx = -1;

            // Priority 1: Check for time-critical LoRaWAN Downlinks (RX1 slot)
            for (size_t i = 0; i < MAX_TX_QUEUE_SIZE; i++) {
                if (g_tx_queue[i].valid && g_tx_queue[i].msg_type == TX_TYPE_LORAWAN_DOWNLINK &&
                    now_ms >= g_tx_queue[i].target_timestamp_ms) {
                    selected_idx = (int)i;
                    break;
                }
            }

            // Priority 2: Check for P2P CLAIM announcements
            if (selected_idx < 0) {
                for (size_t i = 0; i < MAX_TX_QUEUE_SIZE; i++) {
                    if (g_tx_queue[i].valid && g_tx_queue[i].msg_type == TX_TYPE_P2P_CLAIM &&
                        now_ms >= g_tx_queue[i].target_timestamp_ms) {
                        selected_idx = (int)i;
                        break;
                    }
                }
            }

            // Priority 3: Regular P2P Retransmits & Time Broadcasts
            if (selected_idx < 0) {
                for (size_t i = 0; i < MAX_TX_QUEUE_SIZE; i++) {
                    if (g_tx_queue[i].valid && now_ms >= g_tx_queue[i].target_timestamp_ms) {
                        selected_idx = (int)i;
                        break;
                    }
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

size_t lora_model_get_peer_count(void) {
    return s_peer_count;
}

const lora_p2p_peer_t* lora_model_get_peer(size_t index) {
    if (index >= s_peer_count) return NULL;
    return &s_peer_table[index];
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