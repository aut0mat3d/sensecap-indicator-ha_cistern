/**
 * @file indicator_rp2040.hpp
 * @brief Umbrella header for RP2040 co-processor firmware.
 * @copyright © 2024-2026, Seeed Studio / SenseCAP Cistern Extension
 */
/**
 * based on:
 * @file utility.h
 * @date  29 February 2024

 * @author Spencer Yan
 *
 * @note Description of the file
 *
 * @copyright © 2024, Seeed Studio
 */

#pragma once

#include <Arduino.h>
#include <PacketSerial.h>
/* Upgrade PacketSerial internal buffer to 2048 B across RP2040 firmware */
typedef PacketSerial_<COBS, 0, 2048> PacketSerial2048;
#define PacketSerial PacketSerial2048

#include <SPI.h>
#include <SdFat.h>
#include <Wire.h>

/* RP2040 Hardware SPI1 Pin Definitions for MicroSD Card */
#define SD_PIN_DET  7
#define SD_PIN_SCK  10
#define SD_PIN_MOSI 11
#define SD_PIN_MISO 12
#define SD_PIN_CS   13

typedef enum {
    SD_STATE_UNCHECKED       = -1, /* Still unchecked / initialization pending */
    SD_STATE_MISMATCH        =  0, /* Validation failed: Wrong volume label or wrong device */
    SD_STATE_VALID_DEVICE    =  1, /* Belongs to this device, but no valid partitions */
    SD_STATE_VALID_FAT32     =  2, /* Belongs to device, FAT32 partition ready */
    SD_STATE_VALID_FAT32_LFS =  3  /* Belongs to device, FAT32 AND LittleFS partitions ready */
} sd_card_state_t;

/* Packet protocol types for UART communication with ESP32-S3 */
enum pkt_type {
    PKT_TYPE_NONE                 = 0x00,

    /* ── 0x20..0x2F: System & Identity ─────────────────────────────────── */
    PKT_TYPE_CMD_GET_SYS_INFO     = 0x20,
    PKT_TYPE_RES_SYS_INFO         = 0x21,
    PKT_TYPE_CMD_SET_ESP_MAC      = 0x22,  /* Payload: 6-byte raw MAC + 11-byte expected label */

    /* ── 0x30..0x4F: Storage, Configuration & File Management ─────────── */
    PKT_TYPE_CMD_SD_GET_INFO      = 0x30,  /* Request card size, presence & validation state */
    PKT_TYPE_RES_SD_INFO          = 0x31,  /* Response: present, usb_mounted, state, total_mb, label */
    PKT_TYPE_CMD_SD_FORMAT        = 0x32,  /* Request format (0=LittleFS, 1=Full SD) */
    PKT_TYPE_RES_SD_FORMAT        = 0x33,  /* Response: success (uint8_t) */
    PKT_TYPE_CMD_USB_MSC_TOGGLE   = 0x34,  /* Toggle USB Mass Storage Mode */
    PKT_TYPE_PUSH_LORA_CFG        = 0x35,  /* Globals & total device count */
    PKT_TYPE_CMD_LORA_RAW_FRAME   = 0x36,  /* Payload: DevAddr(4B) + RSSI(2B) + SNR(1B) + Size(1B) + Payload(NB) */
    PKT_TYPE_CMD_SET_TIME_CFG     = 0x37,  /* Payload: posix_tz[64] + time_format[8] */
    PKT_TYPE_CMD_READ_FILE        = 0x38,  /* Payload: offset(uint32_t) + path (chunked read) */
    PKT_TYPE_RES_FILE_DATA        = 0x39,  /* Payload: status(uint8_t) + chunk_len(uint16_t) + total(uint32_t) + offset(uint32_t) + data[] (max 512 B) */
    PKT_TYPE_CMD_SYNC_TIME        = 0x3A,  /* Payload: utc_ts(uint32_t) + flags(uint8_t) */
    PKT_TYPE_CMD_GET_CHART_DATA   = 0x3B,  /* Request: zone query from ESP32 */
    PKT_TYPE_RES_CHART_DATA       = 0x3C,  /* Response: packed array of chart_data_point_t */
    PKT_TYPE_CMD_GET_TIME         = 0x3D,  /* Request last saved UTC timestamp from LittleFS */
    PKT_TYPE_RES_TIME             = 0x3E,  /* Response: uint32_t last_utc */
    PKT_TYPE_PUSH_LORA_DEV        = 0x3F,  /* Streamed single device configuration chunk */
    PKT_TYPE_CMD_SET_THRESHOLD    = 0x40,  /* ESP32 -> RP2040: Patch threshold entry on SD */
    PKT_TYPE_RES_SET_THRESHOLD    = 0x41,  /* RP2040 -> ESP32: Status (uint8_t: 1=OK, 0=ERR) */
    PKT_TYPE_CMD_SET_OFFSET       = 0x42,  /* ESP32 -> RP2040: Patch offset entry on SD */
    PKT_TYPE_RES_SET_OFFSET       = 0x43,  /* RP2040 -> ESP32: Status (uint8_t: 1=OK, 0=ERR) */
    PKT_TYPE_CMD_GET_LAST_VALUE   = 0x44,  /* ESP32 -> RP2040: dev_addr(4) + key[16]: newest archived value */
    PKT_TYPE_RES_LAST_VALUE       = 0x45,  /* RP2040 -> ESP32: dev_addr, key[16], status, value, ts, expected interval, unit[8] */
    PKT_TYPE_PUSH_MQTT_DEV        = 0x46,  /* RP2040 -> ESP32: MQTT key selection of one device (after its 0x3F) */
    PKT_TYPE_CMD_SET_FCNT_DOWN    = 0x47,  /* ESP32 -> RP2040: dev_addr(4) + fcnt_down(4): persist downlink counter into the device JSON (FAT32) */
    PKT_TYPE_NEIGHBOUR_OBS        = 0x48,  /* ESP32 -> RP2040: src_node(2) + count(1) + count×{dev_addr(4),rssi(int8),snr(int8)} + utc(4): mesh neighbour observations to archive (LittleFS) */
    PKT_TYPE_CMD_SET_GUI_PREF     = 0x49,  /* ESP32 -> RP2040: key\0 + value\0: persist a GUI pref (flat dotted key) into /gui/storage/prefs.json (FAT32) */
    PKT_TYPE_CMD_SET_MQTT_CFG     = 0x4A,  /* ESP32 -> RP2040: mqtt.json content (string): write /config/mqtt.json (FAT32) */
    PKT_TYPE_RES_SET_MQTT_CFG     = 0x4B,  /* RP2040 -> ESP32: status (uint8_t: 1=OK, 0=ERR) */
    

    /* ── 0xA0..0xAF: Power, Hardware & Buzzer Control ─────────────────── */
    PKT_TYPE_CMD_COLLECT_INTERVAL = 0xA0,  /* uint32_t ms */
    PKT_TYPE_CMD_BEEP_ON          = 0xA1,  /* Legacy single beep click */
    PKT_TYPE_CMD_BEEP_OFF         = 0xA2,
    PKT_TYPE_CMD_SHUTDOWN         = 0xA3,
    PKT_TYPE_CMD_POWER_ON         = 0xA4,
    PKT_TYPE_CMD_RESCAN_GROVE     = 0xA5,
    PKT_TYPE_CMD_ALARM_SET        = 0xA6,  /* Payload: uint16_t tON_ms, uint16_t tOFF_ms */
    PKT_TYPE_CMD_ALARM_MUTE       = 0xA7,  /* Payload: uint32_t mute_sec (0=indefinite) */
    PKT_TYPE_CMD_ALARM_REARM      = 0xA8,  /* Payload: none */
    PKT_TYPE_CMD_ALARM_SAVE       = 0xA9,  /* Payload: chunk_idx(1B) + total_chunks(1B) + count(1B) + entries[] */
    PKT_TYPE_CMD_ALARM_LOAD       = 0xAA,  /* Request: trigger RP2040 to stream saved history */
    PKT_TYPE_RES_ALARM_LOAD       = 0xAB,  /* Response: chunk_idx(1B) + total_chunks(1B) + count(1B) + entries[] */
    PKT_TYPE_RES_ALARM_SAVE       = 0xAC,  /* Ack per save chunk: chunk_idx(1B) + status(1B: 1=OK, 0=ERR) */

    /* ── 0xB0..0xBF: Telemetry Data ────────────────────────────────────── */
    PKT_TYPE_LORA_TELEMETRY       = 0xBB,  /* External LoRa / LoRaWAN nodes */
    PKT_TYPE_LOCAL_TELEMETRY      = 0xBC   /* Onboard and Grove I2C sensors */
};

/* ── Device-config streaming wire format (0x3F fragments) ───────────────────
 * lora_device_config_t is streamed RP2040 -> ESP32 in fixed-size fragments so the
 * struct may grow past one UART_LINK_MAX_PACKET. Each 0x3F packet carries:
 *   [0] type  [1] wire_ver  [2] dev_idx  [3] total_devs
 *   [4] frag_idx  [5] frag_count  [6..7] total_bytes (uint16 LE = sizeof struct)
 *   [8..] fragment payload
 * The ESP32 reassembles into a staging buffer and commits the whole device set
 * atomically only once every fragment of every device has arrived intact, so a
 * truncated or size-mismatched stream can never leave the device list empty.
 * Bump LORA_DEV_CFG_WIRE_VER on any lora_device_config_t layout change. */
#define LORA_DEV_CFG_WIRE_VER      1
#define LORA_DEV_CFG_FRAG_HDR      8
#define LORA_DEV_CFG_FRAG_PAYLOAD  512

/* ── Alarm History Data Structures & Types ──────────────────────────────── */

#define ALARM_SOURCE_MAX_LEN   32
#define ALARM_MESSAGE_MAX_LEN  128

typedef enum {
    ALARM_STATE_INCOMING = 0,
    ALARM_STATE_GOING,
    ALARM_STATE_MUTED,
    ALARM_STATE_RETRIGGERED,
    ALARM_STATE_ACKNOWLEDGED
} alarm_state_t;

typedef enum {
    ALARM_SEVERITY_DANGER = 0,
    ALARM_SEVERITY_WARNING,
    ALARM_SEVERITY_INFO
} alarm_severity_t;

typedef struct __attribute__((packed)) {
    uint32_t timestamp;
    char     source[ALARM_SOURCE_MAX_LEN];
    char     message[ALARM_MESSAGE_MAX_LEN];
    uint32_t severity;        /* Matches 32-bit enum */
    uint32_t state;           /* Matches 32-bit enum */
    uint8_t  is_acknowledged;
    uint8_t  _pad[3];          /* 3 bytes padding for 4-byte boundary */
    uint32_t acknowledged_at;
    uint32_t triggered_count;
} alarm_entry_t;


/* Sensor Data Structures */
typedef struct {
    float humidity;
    float temperature;
} AHTData;

typedef struct {
    uint16_t srawVoc;
    int32_t  vocIndex;
} SPG40Data;

typedef struct {
    uint16_t co2;
    float    humidity;
    float    temperature;
} SCD4XData;

typedef struct {
    float lux;
    bool  valid;
} LightData;

/* Non-blocking Sensor Auto-Detection & Drivers */
void sensor_power_on(void);
void sensor_power_off(void);

void sensor_aht_init(void);
bool sensor_aht_get(AHTData& data);

bool sensor_sht41_init(void);
bool sensor_sht41_trigger(void);
bool sensor_sht41_read(AHTData& data);

void sensor_sgp40_init(void);
bool sensor_sgp40_get(SPG40Data& data, const uint16_t compensationRh, const uint16_t compensationT);

void sensor_scd4x_init(void);
bool sensor_scd4x_get(SCD4XData& data);

bool sensor_light_init(void);
bool sensor_light_get(LightData& data);

/* Non-blocking Cistern Alarm Engine */
void alarm_init(void);/* Extended LoRa Telemetry Helper with explicit DevAddr origin */
void lora_telemetry_send(PacketSerial& packetSerial, uint32_t dev_addr, uint8_t sensor_id, float data);
void alarm_set(uint16_t tON_ms, uint16_t tOFF_ms);
void alarm_mute(uint32_t mute_sec);
void alarm_rearm(void);
void beep_click(uint16_t duration_ms = 50);
void buzzer_update(void);

/* SD Card Management Functions (Core 1) */
void sd_card_init(void);
void sd_card_get_info(uint8_t &is_present, uint8_t &is_usb_mounted, int8_t &state, uint32_t &capacity_mb, char* volume_label);
bool sd_card_format(uint8_t format_type, const char* new_label);

/* Non-blocking Delay Helper */
class NonBlockingDelay {
   private:
    unsigned long previousMillis;
    unsigned long interval;

   public:
    NonBlockingDelay(unsigned long interval) : interval(interval), previousMillis(0) {}

    bool check()
    {
        unsigned long currentMillis = millis();
        if (currentMillis - previousMillis >= interval) {
            previousMillis = currentMillis;
            return true;
        }
        return false;
    }

    void setInterval(unsigned long newInterval) { interval = newInterval; }
};

/* Include non-blocking Telemetry TX Queue AFTER all enums and types are declared */
#include "telemetry_queue.hpp"

