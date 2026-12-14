/**
 * @file main.cpp
 * @brief Fully non-blocking execution entry point for RP2040.
 * Core 0: Real-time Sensors, Alarm Engine & Non-blocking I2C
 * Core 1: UART Link & MicroSD Storage Engine
 * @copyright © 2024-2026, Seeed Studio / SenseCAP Cistern Extension
 */
/**
 * based on:
 * @file rp2040.ino
 * @date  01 March 2024
 * @author Spencer Yan
 *
 * @note :
 * Product Wiki:
 * https://wiki.seeedstudio.com/Sensor/SenseCAP/SenseCAP_Indicator/Get_started_with_SenseCAP_Indicator/
 * System Diagram:
 * https://files.seeedstudio.com/wiki/SenseCAP/SenseCAP_Indicator/SenseCAP_Indicator_6.png
 * Grove Ports:
 * https://files.seeedstudio.com/wiki/SenseCAP/SenseCAP_Indicator/grove.png
 *
 * @copyright © 2024, Seeed Studio
 */

#include "indicator_rp2040.hpp"
#include "uart_link.hpp"
#include "sdcard.hpp"
#include "lorasensors.hpp"
#include "data_storage.hpp"
#include "mesh_neighbours.hpp"
#include "console.hpp"
#include "sensor_detect.hpp"
#include "virtual_decoder.hpp"
#include "debug_log.hpp"
#include "pico/mutex.h"
#include <sys/time.h>

/* Mutex protecting shared UART (packetSerial), virtual decoder & data storage across cores */
static mutex_t g_comm_mutex;

/* Force Earle-Philhower core to allocate a dedicated 8KB stack for Core 1 */
bool core1_separate_stack = true;

PacketSerial packetSerial;
TelemetryQueue g_telemetry_tx_queue;

typedef enum {
    SYS_STATE_BOOT = 0,
    SYS_STATE_SD_CHECK,
    SYS_STATE_LOAD_CFG,
    SYS_STATE_STREAM_DEV_CFG,
    SYS_STATE_RUNNING,
    SYS_STATE_RELOAD_CFG
} system_state_t;

static system_state_t g_sys_state = SYS_STATE_BOOT;
static lora_global_config_t g_active_rf_cfg;

static bool has_sht41 = false;
static bool has_light = false;
static uint8_t g_esp32_mac[6] = {0};


/**
 * @brief Strictly validate the semantic integrity of an alarm entry.
 * @return true if all fields are within plausible specification, false otherwise.
 */
static bool is_valid_alarm_entry(const alarm_entry_t *entry) {
    if (!entry) return false;

    /* 1. Timestamp check: must be 0 (uptime fallback) or valid modern epoch (2017 - 2049) */
    if (entry->timestamp != 0 && (entry->timestamp < 1500000000UL || entry->timestamp > 2500000000UL)) {
        return false;
    }

    /* 2. Severity check: 0=DANGER, 1=WARNING, 2=INFO */
    if (entry->severity > 2) {
        return false;
    }

    /* 3. State check: 0=INCOMING, 1=GOING, 2=MUTED, 3=RETRIGGERED, 4=ACKNOWLEDGED */
    if (entry->state > 4) {
        return false;
    }

    /* 4. String validation: source must be null-terminated and not empty */
    bool source_null = false;
    for (size_t i = 0; i < ALARM_SOURCE_MAX_LEN; i++) {
        if (entry->source[i] == '\0') {
            source_null = true;
            break;
        }
    }
    if (!source_null || entry->source[0] == '\0') {
        return false;
    }

    /* 5. String validation: message must be null-terminated and not empty */
    bool msg_null = false;
    for (size_t i = 0; i < ALARM_MESSAGE_MAX_LEN; i++) {
        if (entry->message[i] == '\0') {
            msg_null = true;
            break;
        }
    }
    if (!msg_null || entry->message[0] == '\0') {
        return false;
    }

    return true;
}

/* ── Alarm history persistence (SD partition 1) ─────────────────────────── */

/* Staged upload state of /alarm_history.tmp (one upload at a time, chunk by chunk) */
static bool     s_save_active = false;
static uint8_t  s_save_expected_chunk = 0;
static uint8_t  s_save_total_chunks = 0;
static uint16_t s_staged_entries = 0;

/**
 * @brief Validate and stage one CMD_ALARM_SAVE chunk; commits the file on the last chunk.
 * @return true if the chunk was accepted (the ESP32 sends the next chunk only after this ack).
 */
static bool alarm_save_chunk(const uint8_t* buffer, size_t size) {
    if (size < 4) return false;

    uint8_t chunk_idx    = buffer[1];
    uint8_t total_chunks = buffer[2];
    uint8_t count        = buffer[3];
    size_t payload_len   = size - 4;

    /* Check 1: Verify exact byte payload length matches entry size */
    size_t expected_len = (size_t)count * sizeof(alarm_entry_t);
    if (payload_len != expected_len) {
        LogSerial.printf("RP2040: Alarm save chunk %u REJECTED (payload len %u != expected %u)\r\n",
                      chunk_idx, (unsigned)payload_len, (unsigned)expected_len);
        if (s_save_active) {
            sd_card_get_fs().remove("/alarm_history.tmp");
            s_save_active = false;
        }
        return false;
    }

    /* Check 2: Semantic validation of every entry inside this chunk */
    const alarm_entry_t* incoming_entries = reinterpret_cast<const alarm_entry_t*>(&buffer[4]);
    bool chunk_valid = true;
    for (uint8_t i = 0; i < count; i++) {
        if (!is_valid_alarm_entry(&incoming_entries[i])) {
            LogSerial.printf("RP2040: Alarm save chunk %u entry %u REJECTED (corrupt fields)\r\n", chunk_idx, i);
            chunk_valid = false;
            break;
        }
    }
    if (!chunk_valid) {
        if (s_save_active) {
            sd_card_get_fs().remove("/alarm_history.tmp");
            s_save_active = false;
        }
        return false;
    }

    /* Check 3: Strictly enforce chunk sequence */
    if (chunk_idx == 0) {
        s_save_active = true;
        s_save_expected_chunk = 1;
        s_save_total_chunks = total_chunks;
        s_staged_entries = count;

        File32 f = sd_card_get_fs().open("/alarm_history.tmp", O_WRITE | O_CREAT | O_TRUNC);
        if (f) {
            uint16_t entry_sz = sizeof(alarm_entry_t);
            uint16_t dummy_total = 0;
            f.write(reinterpret_cast<const uint8_t*>(&entry_sz), 2);
            f.write(reinterpret_cast<const uint8_t*>(&dummy_total), 2);
            if (payload_len > 0) {
                f.write(&buffer[4], payload_len);
            }
            f.close();
        } else {
            s_save_active = false;
            LogSerial.printf("RP2040: Failed to create /alarm_history.tmp\r\n");
            return false;
        }
    } else {
        if (!s_save_active || chunk_idx != s_save_expected_chunk || total_chunks != s_save_total_chunks) {
            LogSerial.printf("RP2040: Alarm save aborted: sequence mismatch (expected %u of %u, got %u of %u)\r\n",
                          s_save_expected_chunk, s_save_total_chunks, chunk_idx, total_chunks);
            if (s_save_active) {
                sd_card_get_fs().remove("/alarm_history.tmp");
                s_save_active = false;
            }
            return false;
        }

        File32 f = sd_card_get_fs().open("/alarm_history.tmp", O_WRITE | O_APPEND);
        if (f) {
            if (payload_len > 0) {
                f.write(&buffer[4], payload_len);
            }
            f.close();
            s_staged_entries += count;
            s_save_expected_chunk++;
        } else {
            sd_card_get_fs().remove("/alarm_history.tmp");
            s_save_active = false;
            return false;
        }
    }

    /* Final chunk: finalize total count and atomically commit file to SD */
    if (chunk_idx + 1 >= total_chunks && s_save_active) {
        File32 f = sd_card_get_fs().open("/alarm_history.tmp", O_RDWR);
        if (f) {
            f.seek(2);
            f.write(reinterpret_cast<const uint8_t*>(&s_staged_entries), 2);
            f.close();

            sd_card_get_fs().remove("/alarm_history.bin");
            sd_card_get_fs().rename("/alarm_history.tmp", "/alarm_history.bin");
            LogSerial.printf("RP2040: Atomically saved verified alarm history (%u entries, %u B each)\r\n",
                          s_staged_entries, (unsigned)sizeof(alarm_entry_t));
        } else {
            s_save_active = false;
            LogSerial.printf("RP2040: Failed to finalize /alarm_history.tmp\r\n");
            return false;
        }
        s_save_active = false;
    }
    return true;
}

/* Non-blocking alarm history streamer for CMD_ALARM_LOAD (driven by loop1) */
static File32   s_alarm_stream_file;
static bool     s_alarm_stream_active = false;
static uint16_t s_alarm_stream_total = 0;
static uint16_t s_alarm_stream_sent = 0;

static void alarm_stream_stop(void) {
    if (s_alarm_stream_file) s_alarm_stream_file.close();
    s_alarm_stream_active = false;
}

/**
 * @brief Start streaming the validated entries of /alarm_history.bin (a running stream restarts).
 */
static void alarm_stream_start(uint16_t total) {
    alarm_stream_stop();
    if (total > 255) total = 255; /* total_chunks is 8 bit (journal holds 50 entries) */

    s_alarm_stream_file = sd_card_get_fs().open("/alarm_history.bin", O_READ);
    if (!s_alarm_stream_file || !s_alarm_stream_file.seek(4)) {
        LogSerial.printf("RP2040: Alarm history streaming failed: cannot reopen file\r\n");
        alarm_stream_stop();
        return;
    }
    s_alarm_stream_total = total;
    s_alarm_stream_sent = 0;
    s_alarm_stream_active = true;
    LogSerial.printf("RP2040: Streaming %u verified alarms to ESP32...\r\n", total);
}

/**
 * @brief Send the next history entry if the link queue has room. Call with g_comm_mutex held (SD access).
 */
static void alarm_stream_step(void) {
    if (!s_alarm_stream_active) return;

    const size_t pkt_len = 4 + sizeof(alarm_entry_t);
    static_assert(4 + sizeof(alarm_entry_t) <= UART_LINK_MAX_PACKET,
                  "alarm history entry no longer fits one UART link packet: can_send() would stall forever");
    if (!uart_link_can_send(pkt_len)) return;

    alarm_entry_t entry;
    do {
        if (s_alarm_stream_file.read(&entry, sizeof(entry)) != (int)sizeof(entry)) {
            LogSerial.printf("RP2040: Alarm history streaming aborted after %u of %u entries (read error)\r\n",
                             s_alarm_stream_sent, s_alarm_stream_total);
            alarm_stream_stop();
            return;
        }
    } while (!is_valid_alarm_entry(&entry));

    uint8_t res_buf[4 + sizeof(alarm_entry_t)];
    res_buf[0] = static_cast<uint8_t>(PKT_TYPE_RES_ALARM_LOAD);
    res_buf[1] = static_cast<uint8_t>(s_alarm_stream_sent);
    res_buf[2] = static_cast<uint8_t>(s_alarm_stream_total);
    res_buf[3] = 1;
    memcpy(&res_buf[4], &entry, sizeof(entry));
    uart_link_send(res_buf, pkt_len);

    if (++s_alarm_stream_sent >= s_alarm_stream_total) {
        LogSerial.printf("RP2040: Alarm history streaming complete.\r\n");
        alarm_stream_stop();
    }
}

/* ── Core 1 UART Packet Handler ────────────────────────────────────────── */

static void handle_packet(const uint8_t* buffer, size_t size)
{
    /* Lock communication, virtual decoder and shared memory during packet processing */
    mutex_enter_blocking(&g_comm_mutex);

    switch (buffer[0]) {
        case PKT_TYPE_CMD_SHUTDOWN:
            LogSerial.printf("RP2040: Received PKT_TYPE_CMD_SHUTDOWN - turning off sensor power\r\n");
            sensor_power_off();
            break;

        case PKT_TYPE_CMD_POWER_ON:
            sensor_power_on();
            sensor_aht_init();
            has_sht41 = sensor_sht41_init();
            sensor_sgp40_init();
            sensor_scd4x_init();
            has_light = sensor_light_init();
            break;
        
        case PKT_TYPE_CMD_SYNC_TIME: {
            if (size >= 6) {
                uint32_t ts = 0;
                memcpy(&ts, &buffer[1], sizeof(ts));
                uint8_t flags = buffer[5];

                if (ts >= 1700000000UL) {
                    /* Capture the ESTIMATED->trusted edge before the clock jumps: the offset between
                     * the old estimated clock and the new real time is what back-dates the buffered
                     * samples. old_now < sentinel means we never had an estimate (nothing buffered). */
                    bool was_trusted = data_storage_time_is_trusted();
                    int64_t old_now = (int64_t)time(NULL);

                    struct timeval tv = { .tv_sec = (time_t)ts, .tv_usec = 0 };
                    settimeofday(&tv, NULL);
                    data_storage_set_time_valid(true, flags);
                    data_storage_save_time(ts); // <--- Auf LittleFS sichern!

                    if (!was_trusted && (flags & TIME_FLAG_ACCURATE) && old_now >= 1700000000LL) {
                        /* Trustworthy time arrived after an estimated phase: retro-fill the buffer. */
                        data_storage_retrofill_arm((int64_t)ts - old_now);
                    }

                    LogSerial.printf("RP2040: Time synchronized & saved! UTC: %lu, Source: %s\r\n",
                                  (unsigned long)ts,
                                  (flags & 0x01) ? "NTP/LoRa (Accurate)" : "RTC/Uptime (Estimated)");
                } else {
                    LogSerial.printf("RP2040: Ignored invalid time sync (%lu < 1700000000)\r\n", (unsigned long)ts);
                }
            }
            break;
        }

        case PKT_TYPE_CMD_GET_TIME: {
            uint32_t last_ts = data_storage_get_saved_time();
            uint8_t res_buf[5];
            res_buf[0] = static_cast<uint8_t>(PKT_TYPE_RES_TIME);
            memcpy(&res_buf[1], &last_ts, sizeof(last_ts));
            uart_link_send(res_buf, sizeof(res_buf));
            LogSerial.printf("RP2040: Sent stored LittleFS time (%lu) to ESP32\r\n", (unsigned long)last_ts);
            break;
        }

        case PKT_TYPE_CMD_BEEP_ON:
            beep_click(50);
            break;

        case PKT_TYPE_CMD_BEEP_OFF:
            alarm_set(0, 0);
            break;

        case PKT_TYPE_CMD_ALARM_SET: {
            if (size >= 5) {
                uint16_t tON_ms = buffer[1] | (buffer[2] << 8);
                uint16_t tOFF_ms = buffer[3] | (buffer[4] << 8);
                alarm_set(tON_ms, tOFF_ms);
                LogSerial.printf("RP2040: Alarm set -> tON=%u ms, tOFF=%u ms\r\n", tON_ms, tOFF_ms);
            }
            break;
        }

        case PKT_TYPE_CMD_ALARM_MUTE: {
            if (size >= 5) {
                uint32_t mute_sec;
                memcpy(&mute_sec, &buffer[1], sizeof(mute_sec));
                alarm_mute(mute_sec);
                LogSerial.printf("RP2040: Alarm muted for %lu s\r\n", (unsigned long)mute_sec);
            } else {
                alarm_mute(0);
                LogSerial.printf("RP2040: Alarm muted indefinitely\r\n");
            }
            break;
        }

        case PKT_TYPE_CMD_ALARM_REARM:
            alarm_rearm();
            LogSerial.printf("RP2040: Alarm re-armed\r\n");
            break;

        case PKT_TYPE_CMD_ALARM_SAVE: {
            /* Payload: [1] chunk_idx, [2] total_chunks, [3] count, [4..] entries.
             * Every chunk is acknowledged ([0] RES_ALARM_SAVE, [1] chunk_idx, [2] status);
             * the ESP32 sends the next chunk only after the ack (flow control). */
            uint8_t chunk_idx = (size >= 2) ? buffer[1] : 0;
            bool ok = alarm_save_chunk(buffer, size);
            uint8_t ack[3] = { static_cast<uint8_t>(PKT_TYPE_RES_ALARM_SAVE), chunk_idx, static_cast<uint8_t>(ok ? 1 : 0) };
            uart_link_send(ack, sizeof(ack));
            break;
        }

        case PKT_TYPE_CMD_ALARM_LOAD: {
            File32 f = sd_card_get_fs().open("/alarm_history.bin", O_READ);
            if (!f || f.size() < 4) {
                if (f) f.close();
                uint8_t res_buf[4] = { static_cast<uint8_t>(PKT_TYPE_RES_ALARM_LOAD), 0, 1, 0 };
                uart_link_send(res_buf, sizeof(res_buf));
                LogSerial.printf("RP2040: No alarm history on SD, dispatched empty response\r\n");
                break;
            }

            uint16_t file_entry_size = 0;
            uint16_t file_total_entries = 0;
            f.read(reinterpret_cast<uint8_t*>(&file_entry_size), 2);
            f.read(reinterpret_cast<uint8_t*>(&file_total_entries), 2);

            /* Check A: Purge completely incompatible legacy/corrupted files (e.g. old 62-byte fragments) */
            if (file_entry_size != sizeof(alarm_entry_t)) {
                f.close();
                sd_card_get_fs().remove("/alarm_history.bin");
                LogSerial.printf("RP2040: Purged incompatible alarm history file (entry_size %u != %u)\r\n",
                              file_entry_size, (unsigned)sizeof(alarm_entry_t));
                uint8_t res_buf[4] = { static_cast<uint8_t>(PKT_TYPE_RES_ALARM_LOAD), 0, 1, 0 };
                uart_link_send(res_buf, sizeof(res_buf));
                break;
            }

            /* Check B: Empty history */
            if (file_total_entries == 0) {
                f.close();
                uint8_t res_buf[4] = { static_cast<uint8_t>(PKT_TYPE_RES_ALARM_LOAD), 0, 1, 0 };
                uart_link_send(res_buf, sizeof(res_buf));
                LogSerial.printf("RP2040: Alarm history empty (0 entries), dispatched empty response\r\n");
                break;
            }

            /* Check C: Clamp to actual readable file size to prevent read overruns */
            uint32_t file_data_size = f.size() - 4;
            uint16_t max_readable = (uint16_t)(file_data_size / sizeof(alarm_entry_t));
            if (file_total_entries > max_readable) {
                file_total_entries = max_readable;
            }

            /* Pass 1: Scan and validate individual entries */
            uint16_t valid_count = 0;
            uint16_t corrupt_count = 0;
            alarm_entry_t test_entry;

            for (uint16_t i = 0; i < file_total_entries; i++) {
                if (f.read(&test_entry, sizeof(alarm_entry_t)) == sizeof(alarm_entry_t)) {
                    if (is_valid_alarm_entry(&test_entry)) {
                        valid_count++;
                    } else {
                        corrupt_count++;
                        LogSerial.printf("RP2040: Corrupt alarm entry detected at index %u\r\n", i);
                    }
                } else {
                    corrupt_count++;
                }
            }

            /* Self-healing: If corrupt entries were found, rewrite file keeping ONLY valid entries */
            if (corrupt_count > 0) {
                LogSerial.printf("RP2040: Self-healing history: pruning %u corrupt entries, keeping %u valid\r\n",
                              corrupt_count, valid_count);

                File32 f_heal = sd_card_get_fs().open("/alarm_history.tmp", O_WRITE | O_CREAT | O_TRUNC);
                if (f_heal) {
                    uint16_t entry_sz = sizeof(alarm_entry_t);
                    f_heal.write(reinterpret_cast<const uint8_t*>(&entry_sz), 2);
                    f_heal.write(reinterpret_cast<const uint8_t*>(&valid_count), 2);

                    f.seek(4);
                    for (uint16_t i = 0; i < file_total_entries; i++) {
                        if (f.read(&test_entry, sizeof(alarm_entry_t)) == sizeof(alarm_entry_t)) {
                            if (is_valid_alarm_entry(&test_entry)) {
                                f_heal.write(reinterpret_cast<const uint8_t*>(&test_entry), sizeof(alarm_entry_t));
                            }
                        }
                    }
                    f_heal.close();
                    f.close();

                    sd_card_get_fs().remove("/alarm_history.bin");
                    sd_card_get_fs().rename("/alarm_history.tmp", "/alarm_history.bin");

                    /* Reopen healed file for transmission */
                    f = sd_card_get_fs().open("/alarm_history.bin", O_READ);
                    if (f) f.seek(4);
                } else {
                    f.seek(4);
                }
            } else {
                f.seek(4);
            }

            /* Pass 2: Stream only verified valid entries to ESP32 */
            if (!f || valid_count == 0) {
                if (f) f.close();
                uint8_t res_buf[4] = { static_cast<uint8_t>(PKT_TYPE_RES_ALARM_LOAD), 0, 1, 0 };
                uart_link_send(res_buf, sizeof(res_buf));
                break;
            }

            /* Stream asynchronously from loop1 (alarm_stream_step): one entry per pass when the
             * link queue has room, no delay() while holding the communication mutex */
            f.close();
            alarm_stream_start(valid_count);
            break;
        }


        case PKT_TYPE_CMD_SET_ESP_MAC: {
            /* [1..6] MAC, [7..17] expected label, [18] 1 = label resync only (0 / missing = boot announce) */
            if (size >= 18) {
                memcpy(g_esp32_mac, &buffer[1], 6);
                char expected_label[12] = {0};
                memcpy(expected_label, &buffer[7], 11);
                bool changed = sd_card_set_expected_label(expected_label);
                bool resync_only = (size >= 19 && buffer[18] == 1);
                LogSerial.printf("Stored expected volume label from ESP32: %s (%s%s)\r\n", expected_label,
                                 resync_only ? "resync" : "boot announce", changed ? ", changed" : "");

                /* SAFE STATUS PUSH: status evaluation without re-initializing SPI/USB; the ESP32 gets
                 * the configuration after its boot or when the label changed, not on every resync */
                sd_card_trigger_status_push(!resync_only || changed);
            }
            break;
        }

        case PKT_TYPE_CMD_SD_GET_INFO: {
            uint8_t is_present = 0, is_usb_mounted = 0;
            int8_t state = SD_STATE_UNCHECKED;
            uint32_t capacity_mb = 0;
            char volume_label[12] = {0};

            sd_card_get_info(is_present, is_usb_mounted, state, capacity_mb, volume_label);

            uint8_t res_buf[24] = {0};
            res_buf[0] = static_cast<uint8_t>(PKT_TYPE_RES_SD_INFO);
            res_buf[1] = is_present;
            res_buf[2] = is_usb_mounted;
            res_buf[3] = static_cast<uint8_t>(state);
            memcpy(&res_buf[4], &capacity_mb, sizeof(capacity_mb));
            memcpy(&res_buf[8], volume_label, 11);

            uart_link_send(res_buf, 19);
            break;
        }

        case PKT_TYPE_CMD_READ_FILE: {
            /* Chunked file read (the ESP32 requests one chunk at a time, stop-and-wait):
             * Request:  [1..4] offset (uint32), [5..] path (not null-terminated)
             * Response: [1] status (1 = OK, 0 = not found / error), [2..3] chunk length (uint16),
             *           [4..7] total file size (uint32), [8..11] offset of this chunk (uint32),
             *           [12..] chunk data (max FILE_CHUNK_BYTES) */
            const size_t FILE_CHUNK_BYTES = 512;
            if (size < 6) break;

            uint32_t offset = 0;
            memcpy(&offset, &buffer[1], sizeof(offset));
            char file_path[128] = {0};
            size_t path_len = size - 5;
            if (path_len > sizeof(file_path) - 1) path_len = sizeof(file_path) - 1;
            memcpy(file_path, &buffer[5], path_len);
            file_path[path_len] = '\0';

            uint8_t res_buf[12 + FILE_CHUNK_BYTES];
            res_buf[0] = static_cast<uint8_t>(PKT_TYPE_RES_FILE_DATA);
            uint16_t chunk_len = 0;
            uint32_t total = 0;

            File32 f = sd_card_get_fs().open(file_path, O_READ);
            if (!f) {
                /* A missing /gui/lang/ file is an expected optional override - the builtin
                 * EN/DE strings cover the UI - so it is silenced; other missing files still log. */
                if (strncmp(file_path, "/gui/lang/", 10) != 0) {
                    LogSerial.printf("RP2040: File not found or read error: %s\r\n", file_path);
                }
                res_buf[1] = 0;
                memcpy(&res_buf[2], &chunk_len, sizeof(chunk_len));
                memcpy(&res_buf[4], &total, sizeof(total));
                memcpy(&res_buf[8], &offset, sizeof(offset));
                uart_link_send(res_buf, 12);
                break;
            }

            total = f.size();
            bool ok = true;
            if (offset < total) {
                ok = f.seek(offset);
                if (ok) {
                    int n = f.read(&res_buf[12], FILE_CHUNK_BYTES);
                    ok = (n >= 0);
                    chunk_len = (n > 0) ? (uint16_t)n : 0;
                }
            }
            f.close();

            res_buf[1] = ok ? 1 : 0;
            memcpy(&res_buf[2], &chunk_len, sizeof(chunk_len));
            memcpy(&res_buf[4], &total, sizeof(total));
            memcpy(&res_buf[8], &offset, sizeof(offset));
            uart_link_send(res_buf, 12 + chunk_len);
            if (offset == 0) {
                LogSerial.printf("RP2040: File request from ESP32: %s (%lu bytes)\r\n",
                                 file_path, (unsigned long)total);
            }
            break;
        }

        case PKT_TYPE_CMD_GET_LAST_VALUE: {
            /* Request:  [1..4] dev_addr, [5..20] key (char[16])
             * Response: [1..4] dev_addr, [5..20] key, [21] status (1 = value available),
             *           [22..25] value (float), [26..29] timestamp of the value (UTC),
             *           [30..33] expected interval of the key in seconds, [34..41] unit (char[8])
             * Source: the archive channel state (last real value, restored from LittleFS at boot) */
            if (size < 21) break;

            uint32_t dev_addr = 0;
            memcpy(&dev_addr, &buffer[1], 4);
            char key[17] = {0};
            memcpy(key, &buffer[5], 16);

            uint8_t res_buf[42] = {0};
            res_buf[0] = static_cast<uint8_t>(PKT_TYPE_RES_LAST_VALUE);
            memcpy(&res_buf[1], &dev_addr, 4);
            memcpy(&res_buf[5], key, 16);

            const lora_device_config_t *dev = lorasensors_find_device(dev_addr);
            if (dev) {
                char channel_key[64];
                snprintf(channel_key, sizeof(channel_key), "%08lX.%s.%s", (unsigned long)dev_addr, dev->decoder, key);
                const data_channel_config_t *cfg = data_storage_get_config(channel_key);
                const data_channel_state_t *st = data_storage_get_state(channel_key);
                if (cfg && st && st->has_last_value) {
                    res_buf[21] = 1;
                    memcpy(&res_buf[22], &st->last_value, 4);
                    memcpy(&res_buf[26], &st->last_rx_time, 4);
                    uint32_t interval = cfg->roundtrip_interval;
                    memcpy(&res_buf[30], &interval, 4);
                    strncpy((char *)&res_buf[34], cfg->unit, 8);
                }
            }
            uart_link_send(res_buf, sizeof(res_buf));
            break;
        }

        case PKT_TYPE_CMD_GET_CHART_DATA: {
            /* Payload layout:
             * [1]: req_id (uint8_t)
             * [2..5]: dev_addr (uint32_t)
             * [6..21]: key (char[16], null-terminated)
             * [22..25]: start_ts (uint32_t)
             * [26..29]: end_ts (uint32_t)
             * [30..33]: interval_sec (uint32_t)
             * [34..35]: max_points (uint16_t)
             * [36..39]: alarm_min (float)
             * [40..43]: alarm_max (float)
             * [44]:     alarm severity flags (CHART_ALARM_*_IS_WARNING), optional
             * [45]:     query mode (CHART_QUERY_MODE_GRID / CHART_QUERY_MODE_LTTB), optional
             */
            if (size < 44) {
                LogSerial.printf("[RP2040] CMD_GET_CHART_DATA error: packet too short (%u bytes)\r\n", (unsigned)size);
                break;
            }

            uint8_t  req_id       = buffer[1];
            uint32_t dev_addr     = 0;
            memcpy(&dev_addr, &buffer[2], 4);
            char key[16] = {0};
            memcpy(key, &buffer[6], 16);
            key[15] = '\0';

            uint32_t start_ts, end_ts, interval_sec;
            uint16_t max_points;
            float alarm_min, alarm_max;

            memcpy(&start_ts, &buffer[22], 4);
            memcpy(&end_ts, &buffer[26], 4);
            memcpy(&interval_sec, &buffer[30], 4);
            memcpy(&max_points, &buffer[34], 2);
            memcpy(&alarm_min, &buffer[36], 4);
            memcpy(&alarm_max, &buffer[40], 4);
            uint8_t alarm_flags = (size >= 45) ? buffer[44] : 0; /* missing: both levels danger */
            uint8_t query_mode = (size >= 46) ? buffer[45] : CHART_QUERY_MODE_GRID;

            /* Look up the device to get the decoder name for the channel key */
            const lora_device_config_t *dev = lorasensors_find_device(dev_addr);
            const char *decoder = dev ? dev->decoder : "EM500-SWL";

            char channel_key[64];
            snprintf(channel_key, sizeof(channel_key), "%08lX.%s.%s", (unsigned long)dev_addr, decoder, key);

            /*
            LogSerial.printf("[RP2040] Chart Query: Zone %u, Key: %s, Time: %lu..%lu, Step: %lu s, MaxPts: %u\r\n",
                          req_id, channel_key, (unsigned long)start_ts, (unsigned long)end_ts, 
                          (unsigned long)interval_sec, (unsigned)max_points);
*/
            uint32_t actual_interval = interval_sec;
            size_t pt_count = 0;
            chart_window_extremes_t extremes = {};
            chart_data_point_t *pts = (query_mode == CHART_QUERY_MODE_LTTB)
                ? data_storage_query_lttb(channel_key, start_ts, end_ts, max_points, alarm_min, alarm_max,
                                          alarm_flags, &actual_interval, &pt_count, &extremes)
                : data_storage_query_chart(channel_key, start_ts, end_ts, interval_sec, max_points, alarm_min,
                                           alarm_max, alarm_flags, &actual_interval, &pt_count);
/*
            LogSerial.printf("[RP2040] Chart Result: Zone %u returned %u points (actual step: %lu s)\r\n",
                          req_id, (unsigned)pt_count, (unsigned long)actual_interval);
*/            
            /* Response layout:
             * [0]: PKT_TYPE_RES_CHART_DATA (0x3C)
             * [1]: req_id (Zone ID)
             * [2]: status (0 = OK, 1 = Empty / Not Found)
             * [3..6]: actual_interval (uint32_t)
             * [7..8]: count (uint16_t)
             * [9..]: chart_data_point_t array (count * 9 Bytes)
             * LTTB mode only, after the points: chart_window_extremes_t (9 Bytes: min, max, valid),
             *   the extremes of all records in the window (receivers without it ignore the tail)
             */
            static uint8_t res_buf[9 + LTTB_MAX_POINTS * sizeof(chart_data_point_t) + sizeof(chart_window_extremes_t)];
            res_buf[0] = static_cast<uint8_t>(PKT_TYPE_RES_CHART_DATA);
            res_buf[1] = req_id;
            res_buf[2] = (pts && pt_count > 0) ? 0 : 1;
            memcpy(&res_buf[3], &actual_interval, 4);

            uint16_t safe_count = (pt_count > LTTB_MAX_POINTS) ? LTTB_MAX_POINTS : (uint16_t)pt_count;
            memcpy(&res_buf[7], &safe_count, 2);

            size_t payload_size = 9;
            if (pts && safe_count > 0) {
                size_t bytes_to_copy = safe_count * sizeof(chart_data_point_t);
                if (payload_size + bytes_to_copy <= sizeof(res_buf)) {
                    memcpy(&res_buf[payload_size], pts, bytes_to_copy);
                    payload_size += bytes_to_copy;
                }
            }
            if (query_mode == CHART_QUERY_MODE_LTTB && payload_size == 9 + safe_count * sizeof(chart_data_point_t)) {
                memcpy(&res_buf[payload_size], &extremes, sizeof(extremes));
                payload_size += sizeof(extremes);
            }

            uart_link_send(res_buf, payload_size);
/*            LogSerial.printf("[RP2040] Sent RES_CHART_DATA: %u bytes (status: %u)\r\n", 
                          (unsigned)payload_size, res_buf[2]);
*/
            if (pts) free(pts);
            break;
        }

        case PKT_TYPE_CMD_USB_MSC_TOGGLE: {
            uint8_t enable = (size >= 2) ? buffer[1] : 0;
            LogSerial.printf("USB MSC Toggle request: %d\r\n", enable);
            sd_card_msc_toggle(enable != 0);
            break;
        }

        case PKT_TYPE_CMD_SD_FORMAT: {
            uint8_t format_type = (size >= 2) ? buffer[1] : 0;
            char label_buf[12] = "SCAP_UNK";
            if (size >= 3) {
                size_t label_len = size - 2;
                if (label_len > 11) label_len = 11;
                memcpy(label_buf, &buffer[2], label_len);
                label_buf[label_len] = '\0';
            }

            LogSerial.printf("RP2040 Rx: Received PKT_TYPE_CMD_SD_FORMAT (type=%d, label=%s)\r\n", format_type, label_buf);
            bool format_success = sd_card_format_start(format_type, label_buf);
            
            // Send response back to ESP32-S3
            uint8_t res_buf[2] = {static_cast<uint8_t>(PKT_TYPE_RES_SD_FORMAT), format_success};
            uart_link_send(res_buf, sizeof(res_buf));
            break;
        }

        case PKT_TYPE_CMD_LORA_RAW_FRAME: {
            lorasensors_process_raw_frame(packetSerial, buffer, size);
            break;
        }

        case PKT_TYPE_CMD_SET_TIME_CFG: {
            if (size >= 73) {
                char tz_buf[64] = {0};
                char fmt_buf[8] = {0};
                memcpy(tz_buf, &buffer[1], 64);
                memcpy(fmt_buf, &buffer[65], 8);

                /* Apply runtime timezone change */
                setenv("TZ", tz_buf, 1);
                tzset();

                LogSerial.printf("RP2040: Applied & saved new time config (TZ: %s, Format: %s)\r\n", tz_buf, fmt_buf);
                save_time_config_to_sd(sd_card_get_fs(), tz_buf, fmt_buf);
            }
            break;
        }

        case PKT_TYPE_CMD_SET_THRESHOLD: {
            /* Payload structure from ESP32:
             * [1..4]:   dev_addr (uint32_t)
             * [5..20]:  rule_id (char[16], null-terminated)
             * [21]:     is_percent (uint8_t / bool)
             * [22..25]: threshold_val (float)
             * [26..29]: hysteresis_val (float)
             * [30]:     damping (uint8_t)
             * [31]:     severity (uint8_t)
             * [32]:     buzzer_mode (uint8_t)
             */
            if (size < 33) {
                LogSerial.printf("RP2040: CMD_SET_THRESHOLD payload too short (%u bytes)\r\n", (unsigned)size);
                uint8_t res_buf[2] = { static_cast<uint8_t>(PKT_TYPE_RES_SET_THRESHOLD), 0 };
                uart_link_send(res_buf, sizeof(res_buf));
                break;
            }

            uint32_t dev_addr = 0;
            memcpy(&dev_addr, &buffer[1], 4);

            char rule_id[17] = {0};
            memcpy(rule_id, &buffer[5], 16);
            rule_id[16] = '\0';

            bool is_percent = (buffer[21] != 0);

            float threshold_val = 0.0f;
            float hysteresis_val = 0.0f;
            memcpy(&threshold_val, &buffer[22], sizeof(float));
            memcpy(&hysteresis_val, &buffer[26], sizeof(float));

            uint8_t damping = buffer[30];
            uint8_t severity = buffer[31];
            uint8_t buzzer_mode = buffer[32];

            LogSerial.printf("RP2040: Rx CMD_SET_THRESHOLD: Dev=0x%08lX '%s' Val=%.2f Hyst=%.2f Pct=%d Damp=%u Sev=%u Buzz=%u\r\n",
                          (unsigned long)dev_addr, rule_id, threshold_val, hysteresis_val,
                          is_percent ? 1 : 0, damping, severity, buzzer_mode);

            bool success = lorasensors_save_threshold_to_sd(
                sd_card_get_fs(), dev_addr, rule_id,
                is_percent, threshold_val, hysteresis_val,
                damping, severity, buzzer_mode
            );

            /* Respond back to ESP32: [0x41, success] */
            uint8_t res_buf[2] = { static_cast<uint8_t>(PKT_TYPE_RES_SET_THRESHOLD), static_cast<uint8_t>(success ? 1 : 0) };
            uart_link_send(res_buf, sizeof(res_buf));
            break;
        }

        case PKT_TYPE_CMD_SET_OFFSET: {
            /* Payload structure from ESP32:
             * [1..4]:   dev_addr (uint32_t)
             * [5..20]:  key (char[16], null-terminated)
             * [21..24]: value (float)
             * [25..32]: unit (char[8], null-terminated)
             */
            if (size < 33) {
                LogSerial.printf("RP2040: CMD_SET_OFFSET payload too short (%u bytes)\r\n", (unsigned)size);
                uint8_t res_buf[2] = { static_cast<uint8_t>(PKT_TYPE_RES_SET_OFFSET), 0 };
                uart_link_send(res_buf, sizeof(res_buf));
                break;
            }

            uint32_t dev_addr = 0;
            memcpy(&dev_addr, &buffer[1], 4);

            char key[17] = {0};
            memcpy(key, &buffer[5], 16);
            key[16] = '\0';

            float value = 0.0f;
            memcpy(&value, &buffer[21], sizeof(float));

            char unit[9] = {0};
            memcpy(unit, &buffer[25], 8);
            unit[8] = '\0';

            LogSerial.printf("RP2040: Rx CMD_SET_OFFSET: Dev=0x%08lX Key='%s' Val=%.2f Unit='%s'\r\n",
                          (unsigned long)dev_addr, key, value, unit);

            bool success = lorasensors_save_offset_to_sd(
                sd_card_get_fs(), dev_addr, key, value, unit
            );

            /* Respond back to ESP32: [0x43, success] */
            uint8_t res_buf[2] = { static_cast<uint8_t>(PKT_TYPE_RES_SET_OFFSET), static_cast<uint8_t>(success ? 1 : 0) };
            uart_link_send(res_buf, sizeof(res_buf));
            break;
        }

        case PKT_TYPE_CMD_SET_FCNT_DOWN: {
            /* Payload: [1..4] dev_addr (uint32_t), [5..8] fcnt_down (uint32_t). Fire-and-forget. */
            if (size < 9) {
                LogSerial.printf("RP2040: CMD_SET_FCNT_DOWN payload too short (%u bytes)\r\n", (unsigned)size);
                break;
            }
            uint32_t dev_addr = 0, fcnt_down = 0;
            memcpy(&dev_addr, &buffer[1], 4);
            memcpy(&fcnt_down, &buffer[5], 4);
            lorasensors_save_fcnt_down_to_sd(sd_card_get_fs(), dev_addr, fcnt_down);
            break;
        }

        case PKT_TYPE_CMD_SET_GUI_PREF: {
            /* Payload: key(null-terminated) + value(null-terminated). Persists into
             * /gui/storage/prefs.json as a flat dotted key. Fire-and-forget. */
            if (size < 4) {
                LogSerial.printf("RP2040: CMD_SET_GUI_PREF payload too short (%u bytes)\r\n", (unsigned)size);
                break;
            }
            const char *key = (const char *)&buffer[1];
            size_t key_max = size - 1;
            size_t key_len = strnlen(key, key_max);
            if (key_len == 0 || key_len >= key_max) {   /* key must be non-empty and null-terminated */
                LogSerial.printf("RP2040: CMD_SET_GUI_PREF malformed key\r\n");
                break;
            }
            const char *value = key + key_len + 1;
            size_t val_max = size - 1 - (key_len + 1);
            size_t val_len = strnlen(value, val_max);
            if (val_len >= val_max && value[val_max > 0 ? val_max - 1 : 0] != '\0') {
                LogSerial.printf("RP2040: CMD_SET_GUI_PREF value not terminated\r\n");
                break;
            }
            lorasensors_save_gui_pref_to_sd(sd_card_get_fs(), key, value);
            break;
        }

        case PKT_TYPE_CMD_SET_MQTT_CFG: {
            /* Payload: /config/mqtt.json content as a null-terminated string. Write it atomically
             * (tmp + rename) and ack with status. The ESP32 reloads the bridge after the ack. */
            bool ok = false;
            if (size > 2) {
                const char *json = (const char *)&buffer[1];
                size_t jlen = strnlen(json, size - 1);
                if (jlen >= 2 && jlen < (size_t)(size - 1)) {   /* non-empty and null-terminated */
                    SdFat32 &sd = sd_card_get_fs();
                    sd.mkdir("/config", true);
                    File32 f = sd.open("/config/mqtt.tmp", O_WRITE | O_CREAT | O_TRUNC);
                    if (f) {
                        f.write((const uint8_t *)json, jlen);
                        f.close();
                        sd.remove("/config/mqtt.json");
                        ok = sd.rename("/config/mqtt.tmp", "/config/mqtt.json");
                        LogSerial.printf("RP2040: mqtt cfg saved (%u bytes) %s\r\n",
                                         (unsigned)jlen, ok ? "ok" : "ERR");
                    } else {
                        LogSerial.println("RP2040 Error: cannot open /config/mqtt.tmp for writing");
                    }
                } else {
                    LogSerial.printf("RP2040: CMD_SET_MQTT_CFG malformed (len %u)\r\n", (unsigned)size);
                }
            }
            uint8_t res_buf[2] = { static_cast<uint8_t>(PKT_TYPE_RES_SET_MQTT_CFG),
                                   static_cast<uint8_t>(ok ? 1 : 0) };
            uart_link_send(res_buf, sizeof(res_buf));
            break;
        }

        case PKT_TYPE_NEIGHBOUR_OBS: {
            /* Payload: [1..2] src_node, [3] count, then count×{dev_addr(4),rssi(i8),snr(i8)}, [..4] utc.
             * Cheap: fold into the RAM table only; the snapshot is persisted later from loop1. */
            if (size < 4) break;
            uint16_t src = 0;
            memcpy(&src, &buffer[1], 2);
            uint8_t count = buffer[3];
            size_t need = 4 + (size_t)count * 6 + 4;
            if (count == 0 || count > 20 || size < need) {
                LogSerial.printf("RP2040: NEIGHBOUR_OBS malformed (count %u, size %u)\r\n", count, (unsigned)size);
                break;
            }
            uint32_t utc = 0;
            memcpy(&utc, &buffer[4 + (size_t)count * 6], 4);
            for (uint8_t i = 0; i < count; i++) {
                const uint8_t *e = &buffer[4 + (size_t)i * 6];
                uint32_t da = 0;
                memcpy(&da, e, 4);
                mesh_neighbours_record(src, da, (int8_t)e[4], (int8_t)e[5], utc);
            }
            DBG_P2P_PRINTF("neighbour obs from 0x%04X: %u sensor(s)", src, count);
            break;
        }

        default:
            break;
    }

    mutex_exit(&g_comm_mutex);
}

/**
 * @brief PacketSerial callback (core 1): dispatch one packet and record its handling time.
 */
void onPacketReceived(const uint8_t* buffer, size_t size)
{
    if (size < 1) return;
    uint32_t t0 = micros();
    handle_packet(buffer, size);
    uart_link_diag_rx(buffer[0], size, micros() - t0);
}

/* ── Core 0 Setup & Loop (Real-time & Alarm Domain) ───────────────────── */

void setup()
{
    /* Initialize multi-core protection mutex first */
    mutex_init(&g_comm_mutex);

    /* 1. MUST BE CALLED BEFORE Serial.begin(): Registers USB MSC descriptors */
    sd_card_init();

    Serial.begin(115200);

    Serial1.setRX(17);
    Serial1.setTX(16);
    Serial1.setFIFOSize(4096); /* set Hardware-FIFO to max */
    Serial1.begin(921600);

    sensor_power_on();

    Wire.setSDA(20);
    Wire.setSCL(21);
    Wire.begin();

    // Initialize sensor detection (non-blocking I2C scan)
    sensor_detect_init();

    alarm_init();

    sensor_aht_init();
    has_sht41 = sensor_sht41_init();
    sensor_sgp40_init();
    sensor_scd4x_init();
    has_light = sensor_light_init();

    mutex_enter_blocking(&g_comm_mutex);
    mutex_exit(&g_comm_mutex);
}

static NonBlockingDelay aht_delay(2000);
static NonBlockingDelay sgp40_delay(3800);
static NonBlockingDelay scd4x_delay(3800);
static NonBlockingDelay light_delay(1000);

static AHTData   data_aht = {0};
static SPG40Data data_spg = {0};
static SCD4XData data_scd = {0};
static LightData data_light = {0};

static uint16_t SPG4x_compensationRh = 0x8000;
static uint16_t SPG4x_compensationT  = 0x6666;

static enum { SHT41_IDLE, SHT41_WAITING } sht41_state = SHT41_IDLE;
static uint32_t sht41_trigger_ms = 0;

void loop()
{
    /* 0. Non-blocking I2C sensor detection */
    sensor_detect_i2c_scan_step();
    sensor_detect_print_summary_periodic();  // Print summary every 31 seconds

    /* 1. Update Non-blocking Alarm State Machine */
    buzzer_update();

    /* 2. Sample CO2 Sensor (SCD41 - DevAddr 0x46) */
    if (sensor_detect_is_builtin_present("SCD41_CO2")) {
        if (scd4x_delay.check() && sensor_scd4x_get(data_scd)) {
            mutex_enter_blocking(&g_comm_mutex);
            lorasensors_dispatch_local(packetSerial, 0x46, "SCD41_CO2", static_cast<float>(data_scd.co2), "ppm");
            lorasensors_dispatch_local(packetSerial, 0x46, "SCD41_TEMP", data_scd.temperature, "°C");
            lorasensors_dispatch_local(packetSerial, 0x46, "SCD41_HUMIDITY", data_scd.humidity, "%");
            mutex_exit(&g_comm_mutex);
        }
    }

    /* 3. Sample VOC Sensor (SGP40 - DevAddr 0x47) */
    if (sensor_detect_is_builtin_present("SGP40_VOC")) {
        if (sgp40_delay.check() && sensor_sgp40_get(data_spg, SPG4x_compensationRh, SPG4x_compensationT)) {
            mutex_enter_blocking(&g_comm_mutex);
            lorasensors_dispatch_local(packetSerial, 0x47, "SGP40_TVOC_INDEX", static_cast<float>(data_spg.vocIndex), "");
            mutex_exit(&g_comm_mutex);
        }
    }

    /* 4. Non-blocking SHT41 (DevAddr 0x45) / AHT20 Temperature & Humidity */
    if (sensor_detect_is_builtin_present("SHT41_TEMP")) {
        if (sht41_state == SHT41_IDLE) {
            if (aht_delay.check()) {
                if (has_sht41 && sensor_sht41_trigger()) {
                    sht41_state = SHT41_WAITING;
                    sht41_trigger_ms = millis();
                }
            }
        } else if (sht41_state == SHT41_WAITING) {
            if (millis() - sht41_trigger_ms >= 15) {
                if (sensor_sht41_read(data_aht)) {
                    mutex_enter_blocking(&g_comm_mutex);
                    lorasensors_dispatch_local(packetSerial, 0x45, "SHT41_TEMP", data_aht.temperature, "°C");
                    lorasensors_dispatch_local(packetSerial, 0x45, "SHT41_HUMIDITY", data_aht.humidity, "%");
                    mutex_exit(&g_comm_mutex);

                    SPG4x_compensationRh = static_cast<uint16_t>(data_aht.humidity * 65535 / 100);
                    SPG4x_compensationT  = static_cast<uint16_t>((data_aht.temperature + 45) * 65535 / 175);
                }
                sht41_state = SHT41_IDLE;
            }
        }
    }

    /* 5. Sample Ambient Light Sensor (DevAddr 0x48) */
    if (sensor_detect_is_builtin_present("LIGHT_LUX")) {
        if (has_light && light_delay.check() && sensor_light_get(data_light)) {
            mutex_enter_blocking(&g_comm_mutex);
            lorasensors_dispatch_local(packetSerial, 0x48, "LIGHT_LUX", data_light.lux, "lux");
            mutex_exit(&g_comm_mutex);
        }
    }
}

/* ── Core 1 Setup & Loop (Communication & Storage Domain) ─────────────── */

/**
 * @brief SdFat file timestamps on the FAT32 partition (config files written back after GUI edits,
 *        alarm journal): real local time once the clock is valid, so changed files can be
 *        recognized on a PC (backups). Without a valid clock SdFat's default date is kept
 *        (1 January of the compile year).
 */
static void fat_date_time_cb(uint16_t* fat_date, uint16_t* fat_time, uint8_t* ms10)
{
    time_t now = ::time(NULL);
    if (!data_storage_is_time_valid() || now < 1700000000) {
        *fat_date = FS_DEFAULT_DATE;
        *fat_time = FS_DEFAULT_TIME;
        *ms10 = 0;
        return;
    }
    struct tm lt;
    localtime_r(&now, &lt); /* TZ from the global config on the SD card */
    *fat_date = FS_DATE(lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday);
    *fat_time = FS_TIME(lt.tm_hour, lt.tm_min, lt.tm_sec);
    *ms10 = (lt.tm_sec & 1) ? 100 : 0; /* FAT stores seconds in 2 s steps */
}

void setup1()
{
    FsDateTime::setCallback(fat_date_time_cb);

    packetSerial.setStream(&Serial1);
    packetSerial.setPacketHandler(&onPacketReceived);
    g_sys_state = SYS_STATE_BOOT;
    
    // Initialize data storage
    data_storage_init(&sd_card_get_fs());
    mesh_neighbours_load();

    // Initialize virtual decoder system & telemetry TX queue
    virtual_decoder_init();
    telemetry_tx_init();
    uart_link_init();
}

void loop1()
{
    /* 1. Universal UART Communication Task */
    packetSerial.update();
    /* Oversized packet: PacketSerial drops it and keeps the flag set until the next packet
     * marker, so only the rising edge is counted */
    static bool s_rx_overflow_seen = false;
    bool rx_overflow = packetSerial.overflow();
    if (rx_overflow && !s_rx_overflow_seen) {
        uart_link_diag_rx_overflow();
    }
    s_rx_overflow_seen = rx_overflow;

    /* 2. Move queued telemetry (8 ms pacing) into the link queue, then transmit at most one
     *    packet whose pacing slot has come (all ESP32-bound traffic leaves here) */
    telemetry_tx_process_queue(packetSerial);
    uart_link_process();

    /* 3. MicroSD Driver Worker (Card Detect ISR & Non-blocking Formatter) and
     *    pending alarm history stream (SD reads, one entry per pass) */
    mutex_enter_blocking(&g_comm_mutex);
    sd_card_update(packetSerial);
    alarm_stream_step();
    /* USB console commands and the paced archive dump (LittleFS reads, small steps) */
    console_poll();
    mutex_exit(&g_comm_mutex);

    /* 4. System State Machine */
    switch (g_sys_state) {
        case SYS_STATE_BOOT:
            LogSerial.printf("RP2040 Core 1: System Boot Sequence Started...\r\n");
            g_sys_state = SYS_STATE_SD_CHECK;
            break;

        case SYS_STATE_SD_CHECK: {
            uint8_t present = 0, usb_mounted = 0;
            int8_t state = SD_STATE_UNCHECKED;
            uint32_t capacity_mb = 0;
            char label[12] = {0};

            sd_card_get_info(present, usb_mounted, state, capacity_mb, label);

            if (present && state >= SD_STATE_VALID_FAT32) {
                g_sys_state = SYS_STATE_LOAD_CFG;
            } else {
                LogSerial.printf("RP2040: No valid SD card found. Signaling NO_CONFIG to ESP32-S3...\r\n");
                mutex_enter_blocking(&g_comm_mutex);
                lorasensors_push_globals(packetSerial, false);
                mutex_exit(&g_comm_mutex);
                g_sys_state = SYS_STATE_RUNNING;
            }
            break;
        }

        case SYS_STATE_LOAD_CFG: {
            LogSerial.printf("RP2040: Loading LoRa configuration files from MicroSD...\r\n");
            mutex_enter_blocking(&g_comm_mutex);
            bool success = lorasensors_load_all(sd_card_get_fs());
            /* Push only globals (0x35) first */
            lorasensors_push_globals(packetSerial, success);
            mutex_exit(&g_comm_mutex);
            
            if (success) {
                g_active_rf_cfg = lorasensors_get_globals();
                data_storage_load_devices(&sd_card_get_fs());
                /* Transition to non-blocking streaming state */
                g_sys_state = SYS_STATE_STREAM_DEV_CFG;
            } else {
                g_sys_state = SYS_STATE_RUNNING;
            }
            break;
        }

        case SYS_STATE_STREAM_DEV_CFG: {
            static NonBlockingDelay dev_stream_timer(15); /* 15 ms pacing between device chunks */
            static size_t   current_stream_idx = 0;
            static uint32_t wait_since_ms = 0;
            static bool     stall_logged = false;

            /* Next device only when the TX ring can take its whole burst (config fragments + MQTT
             * selection). uart_link_can_queue(), NOT can_send(): the burst is several packets and
             * exceeds one UART_LINK_MAX_PACKET, which can_send() always rejects (that silently froze
             * this state forever once lora_device_config_t grew). */
            if (dev_stream_timer.check()) {
                if (uart_link_can_queue(LORASENSORS_STREAM_CHUNK_SIZE)) {
                    wait_since_ms = 0;
                    stall_logged = false;
                    mutex_enter_blocking(&g_comm_mutex);
                    bool has_more = lorasensors_stream_single_device(packetSerial, current_stream_idx);
                    mutex_exit(&g_comm_mutex);

                    if (has_more) {
                        current_stream_idx++;
                    } else {
                        current_stream_idx = 0;
                        g_sys_state = SYS_STATE_RUNNING;
                        LogSerial.printf("RP2040: All device chunks streamed successfully.\r\n");
                    }
                } else {
                    /* Never stall silently: the ring is not draining (link to the ESP32 stuck). */
                    uint32_t now_ms = millis();
                    if (wait_since_ms == 0) wait_since_ms = now_ms;
                    if (!stall_logged && (now_ms - wait_since_ms) > 5000U) {
                        LogSerial.printf("RP2040: Device stream waiting >5 s for TX ring room (%u B needed) - link not draining?\r\n",
                                         (unsigned)LORASENSORS_STREAM_CHUNK_SIZE);
                        stall_logged = true;
                    }
                }
            }
            break;
        }

        case SYS_STATE_RUNNING: {
            /* Hot-Reload Trigger: Checked when SD card is inserted or unmounted from PC */
            if (sd_card_is_msc_active()) {
                /* USB MSC active: Pause SD config re-loads */
            } else if (sd_card_needs_config_reload()) {
                g_sys_state = SYS_STATE_RELOAD_CFG;
            }
            
            /* Data storage periodic tasks */
            static uint32_t last_bucket_check_ms = 0;
            static uint32_t last_hourly_hour = 0;
            static uint32_t last_daily_day = 0;
            uint32_t now_ms = millis();
            
            /* 1. Process RAM buckets every 1000ms: flushes to roundtrip.csv on wall-clock grid */
            if (now_ms - last_bucket_check_ms >= 1000) {
                last_bucket_check_ms = now_ms;
                mutex_enter_blocking(&g_comm_mutex);
                data_storage_process_buckets();
                mesh_neighbours_tick(now_ms);
                mutex_exit(&g_comm_mutex);
            }

            /* 2. Wall-clock based hourly and daily aggregation */
            time_t now_unix = time(NULL);
            if (now_unix >= 1700000000UL) {
                uint32_t cur_hour = (uint32_t)(now_unix / 3600);
                if (last_hourly_hour == 0) {
                    last_hourly_hour = cur_hour;
                } else if (cur_hour != last_hourly_hour) {
                    last_hourly_hour = cur_hour;
                    mutex_enter_blocking(&g_comm_mutex);
                    data_storage_aggregate_hourly();
                    mutex_exit(&g_comm_mutex);
                }

                /* Trigger daily aggregation at local midnight */
                struct tm ltm_now;
                localtime_r(&now_unix, &ltm_now);
                uint32_t cur_day = (uint32_t)ltm_now.tm_mday;

                if (last_daily_day == 0) {
                    last_daily_day = cur_day;
                } else if (cur_day != last_daily_day) {
                    last_daily_day = cur_day;
                    mutex_enter_blocking(&g_comm_mutex);
                    data_storage_aggregate_daily();
                    mutex_exit(&g_comm_mutex);
                }
            }
            
            break;
        }

        case SYS_STATE_RELOAD_CFG: {
            sd_card_clear_config_reload();
            LogSerial.printf("RP2040: SD card change or eject event! Re-evaluating configs...\r\n");

            uint8_t present = 0, usb_mounted = 0;
            int8_t state = SD_STATE_UNCHECKED;
            uint32_t capacity_mb = 0;
            char label[12] = {0};

            sd_card_get_info(present, usb_mounted, state, capacity_mb, label);

            if (present && state >= SD_STATE_VALID_FAT32) {
                mutex_enter_blocking(&g_comm_mutex);
                bool success = lorasensors_load_all(sd_card_get_fs());
                lorasensors_push_globals(packetSerial, success);
                mutex_exit(&g_comm_mutex);
                if (success) {
                    g_active_rf_cfg = lorasensors_get_globals();
                    /* Load data storage channels from SD JSONs into RAM registry */
                    data_storage_load_devices(&sd_card_get_fs());
                    /* Transition to streaming state to dispatch individual devices */
                    g_sys_state = SYS_STATE_STREAM_DEV_CFG;
                    break;
                }
            } else {
                /* Card was physically removed or unmounted mid-operation:
                   Maintain active RAM device & decoder tables so decoding continues! */
                LogSerial.printf("RP2040: SD card not available (%d). Maintaining active RAM device/decoder tables.\r\n", state);
            }

            g_sys_state = SYS_STATE_RUNNING;
            break;
        }
    }
}