#ifndef DEBUG_LOG_H
#define DEBUG_LOG_H

#include "esp_log.h"

/* ═══════════════════════════════════════════════════════════════════════════
 * Central debug-output configuration — ESP32-S3 firmware.
 *
 * ONE place, ONE convention: every switch is `#define NAME 0|1`, wrapped in
 * `#ifndef` so a build flag (`idf.py -D NAME=1`, or add_compile_definitions)
 * overrides it without editing this file. ALWAYS test a switch with `#if NAME`,
 * never `#ifdef`: an undefined name evaluates to 0 in `#if`, so a file that
 * forgets to include this header degrades silently to "off", never to a wrong
 * "on" or a hard error.
 *
 * NOTE: ordinary ESP_LOGx output is NOT gated here. It is controlled by the
 * ESP-IDF log level — globally via CONFIG_LOG_DEFAULT_LEVEL (menuconfig), or at
 * runtime per tag via esp_log_level_set("TAG", ESP_LOG_DEBUG). These switches
 * exist only for the extra, high-volume diagnostic blocks that must stay
 * compiled out of a normal build.
 *
 * The RP2040 firmware has the mirror of this file in rp2040/src/debug_log.hpp.
 * ═══════════════════════════════════════════════════════════════════════════ */

/* ── LVGL render timing summary, periodic [RENDER] line (lv_port.c) ─────────
 * Compiles out the measurement and the print together (nothing else consumes it). */
#ifndef LV_PORT_RENDER_DIAG
#define LV_PORT_RENDER_DIAG            0
#endif
#ifndef LV_PORT_RENDER_DIAG_PERIOD_MS
#define LV_PORT_RENDER_DIAG_PERIOD_MS  30000
#endif

/* ── UART link to the RP2040: periodic [LINK] statistics (rp2040.c) ──────────
 * One switch gates BOTH the counter collection and the periodic summary print.
 * (Formerly split into RP2040_LINK_DIAG for collection and UART_LINK_DIAG for
 * the print, which left the stats being gathered but never shown.) */
#ifndef UART_LINK_DIAG
#define UART_LINK_DIAG                 0
#endif
#ifndef UART_LINK_DIAG_PERIOD_MS
#define UART_LINK_DIAG_PERIOD_MS       30000
#endif

/* ── SX1262 radio statistics, periodic "[RF] 30s: ..." line (lora_model.c) ──
 * Gates ONLY the periodic summary print. The radio-side work of the report (board diag counter
 * reset, sync-word / health read that also clears SX1262 device errors) and the event lines
 * (noise floor learned, noise episode start/end, frequency override) stay active regardless. */
#ifndef LORA_RF_DIAG_LOG
#define LORA_RF_DIAG_LOG               0
#endif

/* ── SX1262 per-interrupt trace, "RAW SX1262 IRQ: ..." line (lora_model.c) ──
 * One line per radio interrupt (several per received frame). Gates only the print; the IRQ
 * counters feeding the [RF] statistics keep counting. */
#ifndef LORA_IRQ_TRACE_LOG
#define LORA_IRQ_TRACE_LOG             0
#endif

/* ── Sensor model / Grove-I2C comm tracing (sensor_model.c, rp2040.c) ────── */
#ifndef SENSOR_MODEL_DEBUG
#define SENSOR_MODEL_DEBUG             1
#endif
#ifndef SENSOR_COMM_DEBUG
#define SENSOR_COMM_DEBUG              0
#endif
#ifndef VIEW_DEBUG
#define VIEW_DEBUG                     0
#endif

/* ── Domain log macros (wrap ESP_LOGx, off by default) ───────────────────── */
#ifndef DEBUG_LORA
#define DEBUG_LORA                     0
#endif
#ifndef DEBUG_UART
#define DEBUG_UART                     0
#endif
#ifndef DEBUG_P2P
#define DEBUG_P2P                      0
#endif
#ifndef DEBUG_SLOWESTHANDLERS
#define DEBUG_SLOWESTHANDLERS          0
#endif

#if DEBUG_LORA
    #define DBG_LORA_LOGI(tag, fmt, ...) ESP_LOGI(tag, fmt, ##__VA_ARGS__)
    #define DBG_LORA_LOGW(tag, fmt, ...) ESP_LOGW(tag, fmt, ##__VA_ARGS__)
    #define DBG_LORA_LOGE(tag, fmt, ...) ESP_LOGE(tag, fmt, ##__VA_ARGS__)
#else
    #define DBG_LORA_LOGI(tag, fmt, ...) ((void)0)
    #define DBG_LORA_LOGW(tag, fmt, ...) ((void)0)
    #define DBG_LORA_LOGE(tag, fmt, ...) ((void)0)
#endif

#if DEBUG_UART
    #define DBG_UART_LOGI(tag, fmt, ...) ESP_LOGI(tag, fmt, ##__VA_ARGS__)
#else
    #define DBG_UART_LOGI(tag, fmt, ...) ((void)0)
#endif

#if DEBUG_P2P
    #define DBG_P2P_LOGI(tag, fmt, ...) ESP_LOGI(tag, fmt, ##__VA_ARGS__)
#else
    #define DBG_P2P_LOGI(tag, fmt, ...) ((void)0)
#endif

#endif /* DEBUG_LOG_H */
