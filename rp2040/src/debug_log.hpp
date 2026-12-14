/**
 * @file debug_log.hpp
 * @brief Zero-overhead domain-specific debug logging macros for RP2040.
 */

#ifndef DEBUG_LOG_HPP
#define DEBUG_LOG_HPP

#include <Arduino.h>

/* ── Non-blocking USB console ───────────────────────────────────────────────
 * Adafruit_USBD_CDC::write() spins while a terminal is "connected" (DTR set)
 * but does not read (e.g. picocom killed without dropping DTR). A blocked log
 * call inside g_comm_mutex stalls both cores and the UART link to the ESP32.
 * LogSerial writes only what fits into the USB FIFO and drops the rest; the
 * number of dropped bytes is reported once the host reads again.
 * Use LogSerial for all console output; Serial is only used for begin(). */
class NonBlockingLog : public Print {
public:
    size_t write(uint8_t c) override;
    size_t write(const uint8_t *buffer, size_t size) override;
    int availableForWrite() override;
    uint32_t droppedBytes() const { return _dropped; }

private:
    volatile uint32_t _dropped = 0;
};

extern NonBlockingLog LogSerial;

/* ── Debug domain switches ───────────────────────────────────────────────────
 * ONE place, ONE convention: #define NAME 0|1, #ifndef-guarded so a PlatformIO
 * build flag (-DNAME=1) overrides it without editing this file. ALWAYS test a
 * switch with #if NAME, never #ifdef: an undefined name is 0 in #if, so a file
 * that forgets to include this header degrades silently to "off".
 * This is the mirror of the ESP32 firmware's main/util/debug_log.h. */
#ifndef DEBUG_SD
#define DEBUG_SD        0
#endif
#ifndef DEBUG_LORA
#define DEBUG_LORA      0
#endif
#ifndef DEBUG_P2P
#define DEBUG_P2P       0
#endif
#ifndef DEBUG_LITTLEFS
#define DEBUG_LITTLEFS  0
#endif
#ifndef DEBUG_UART
#define DEBUG_UART      0
#endif
#ifndef DEBUG_I2C
#define DEBUG_I2C       0
#endif

/* UART link to the ESP32: counters + periodic summary on LogSerial (uart_link.cpp). */
#ifndef UART_LINK_DIAG
#define UART_LINK_DIAG            0
#endif
#ifndef UART_LINK_DIAG_PERIOD_MS
#define UART_LINK_DIAG_PERIOD_MS  30000U
#endif

/* ── Debug Print Macros ─────────────────────────────────────────────────── */

#if DEBUG_SD
    #define DBG_SD_PRINTF(fmt, ...) LogSerial.printf("[DBG_SD] " fmt "\r\n", ##__VA_ARGS__)
#else
    #define DBG_SD_PRINTF(fmt, ...) ((void)0)
#endif

#if DEBUG_LORA
    #define DBG_LORA_PRINTF(fmt, ...) LogSerial.printf("[DBG_LORA] " fmt "\r\n", ##__VA_ARGS__)
#else
    #define DBG_LORA_PRINTF(fmt, ...) ((void)0)
#endif

#if DEBUG_P2P
    #define DBG_P2P_PRINTF(fmt, ...) LogSerial.printf("[DBG_P2P] " fmt "\r\n", ##__VA_ARGS__)
#else
    #define DBG_P2P_PRINTF(fmt, ...) ((void)0)
#endif

#if DEBUG_UART
    #define DBG_UART_PRINTF(fmt, ...) LogSerial.printf("[DBG_UART] " fmt "\r\n", ##__VA_ARGS__)
#else
    #define DBG_UART_PRINTF(fmt, ...) ((void)0)
#endif

#if DEBUG_LITTLEFS
    #define DBG_LFS_PRINTF(fmt, ...) LogSerial.printf("[DBG_LFS] " fmt "\r\n", ##__VA_ARGS__)
#else
    #define DBG_LFS_PRINTF(fmt, ...) ((void)0)
#endif

#if DEBUG_I2C
    #define DBG_I2C_PRINTF(fmt, ...) LogSerial.printf("[DBG_I2C] " fmt "\r\n", ##__VA_ARGS__)
#else
    #define DBG_I2C_PRINTF(fmt, ...) ((void)0)
#endif


#endif /* DEBUG_LOG_HPP */