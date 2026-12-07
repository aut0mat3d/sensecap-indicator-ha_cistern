#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── Screen / navigation ──────────────────────────────────────────────────── */

enum start_screen {
    SCREEN_SENSECAP_LOG = 0,
    SCREEN_WIFI_CONFIG = 1,
    SCREEN_DISPLAY_MODAL = 2,
    SCREEN_BROKER_MODAL = 3,
};

/* ── WiFi ─────────────────────────────────────────────────────────────────── */

#define WIFI_SCAN_LIST_SIZE 15

struct view_data_wifi_st {
    bool    is_connected;
    bool    is_connecting;
    bool    is_network;
    char    ssid[32];
    int8_t  rssi;
};

struct view_data_wifi_config {
    char    ssid[32];
    uint8_t password[64];
    bool    have_password;
};

struct view_data_wifi_item {
    char    ssid[32];
    bool    auth_mode;
    int8_t  rssi;
};

struct view_data_wifi_list {
    bool                      is_connect;
    struct view_data_wifi_item connect;
    uint16_t                  cnt;
    struct view_data_wifi_item aps[WIFI_SCAN_LIST_SIZE];
};

struct view_data_wifi_connet_ret_msg {
    uint8_t ret; /* 0 = success, 1 = failure */
    char    msg[64];
};

/* ── Display ──────────────────────────────────────────────────────────────── */

struct view_data_display {
    int  brightness;        /* 0–100 */
    bool sleep_mode_en;
    int  sleep_mode_time_min;
};

/* ── Brightness control (day curve now; lux sensor reserved for Phase 3) ────────
 * Stored as its own versioned NVS blob ("bl_ctrl"), independent of view_data_display,
 * so the day-curve/sensor settings never disturb the legacy brightness blob.
 * mode == MANUAL keeps the classic behavior (the brightness slider rules). */

#define BL_CTRL_VERSION    1
#define BL_ANCHOR_COUNT    4     /* Morning, Noon, Evening, Night */

enum {
    BL_MODE_MANUAL   = 0,        /* Brightness follows the manual slider only */
    BL_MODE_SCHEDULE = 1,        /* Brightness follows the time-of-day curve */
    BL_MODE_SENSOR   = 2,        /* Brightness follows a lux datapoint (Phase 3) */
};

struct view_data_bl_anchor {
    bool     enabled;
    uint16_t min_of_day;         /* 0..1439 (local time) */
    uint8_t  pct;                /* 1..100 target brightness at this time */
};

struct view_data_bl_ctrl {
    uint8_t version;             /* BL_CTRL_VERSION */
    uint8_t mode;                /* BL_MODE_* */
    struct view_data_bl_anchor anchor[BL_ANCHOR_COUNT];  /* day curve (interpolated) */
    /* Phase 3 lux-sensor fields (reserved; written/used later) */
    uint16_t lux_min;
    uint16_t lux_max;
    uint8_t  sensor_bright_min;
    uint8_t  sensor_bright_max;
    uint8_t  stale_hours;
    /* Night display-off window (independent of the inactivity sleep; a button click wakes and keeps
     * the display on until the next window start). Fits the former _reserved[5] -> no version bump. */
    bool     night_off_enabled;
    uint16_t night_off_from;     /* local minute of day the display switches off */
    uint16_t night_off_to;       /* local minute of day normal operation resumes */
};

/* ── Time ─────────────────────────────────────────────────────────────────── */

struct view_data_time_cfg {
    bool   time_format_24;
    bool   auto_update;
    time_t time;
    bool   set_time;
    bool   auto_update_zone;
    int8_t zone;
    bool   daylight;
} __attribute__((packed));

/* ── Sensors ──────────────────────────────────────────────────────────────── */

struct sensor_data_average {
    float  data;
    time_t timestamp;
    bool   valid;
};

struct sensor_data_minmax {
    float  max;
    float  min;
    time_t timestamp;
    bool   valid;
};

#define SENSOR_TYPE_LIST                           \
    X(SCD41_SENSOR_CO2,      "SCD41_CO2")         \
    X(SGP40_SENSOR_TVOC,     "SGP40_TVOC")        \
    X(SHT41_SENSOR_TEMP,     "SHT41_TEMP")        \
    X(SHT41_SENSOR_HUMIDITY, "SHT41_HUMIDITY")

#define X(type, str) type,
enum sensor_data_type {
    SENSOR_TYPE_LIST ENUM_SENSOR_ALL
};
#undef X

struct view_data_sensor_data {
    enum sensor_data_type sensor_type;
    float                 value;
    uint32_t              dev_addr; /* 0 = Internal Display-Sensor, >0 = LoRa DevAddr */
};

struct view_data_sensor_history_data {
    enum sensor_data_type     sensor_type;
    struct sensor_data_average data_day[24];
    struct sensor_data_minmax  data_week[7];
    uint8_t                   resolution;
    float                     day_min;
    float                     day_max;
    float                     week_min;
    float                     week_max;
};

/* ── Telemetry Data Origin Tag ───────────────────────────────────────────── */
typedef enum {
    DATA_ORIGIN_LORA      = 0, /* External LoRaWAN / LoRa P2P node */
    DATA_ORIGIN_LOCAL_I2C = 1, /* Onboard or Grove I2C sensors */
    DATA_ORIGIN_MQTT      = 2, /* Inbound Home Assistant / MQTT broker values */
    DATA_ORIGIN_VIRTUAL   = 3  /* Calculated virtual values */
} data_origin_t;

/* ── LoRa Telemetry ------────────────────────────────────────────────────── */
#define VIEW_EVENT_LORA_TELEMETRY  (0x7F)

/* ── Newest archived value of a device key (answer to rp2040_request_last_value) ──
 * P: rp2040/rp2040.c (RES_LAST_VALUE 0x45)  C: widgets bound to (dev_addr, key), e.g. battery_icon
 * Payload: struct view_data_last_value */
#define VIEW_EVENT_ARCHIVE_LAST_VALUE  (0x7E)

struct view_data_last_value {
    uint32_t dev_addr;
    char     key[24];
    char     unit[12];
    bool     valid;                 /* false: no archived value for this key */
    float    value;
    uint32_t timestamp;             /* UTC of the value */
    uint32_t expected_interval_sec; /* expected update interval of the key (archive config) */
};

typedef enum {
    LORA_VAL_TYPE_FLOAT  = 0,
    LORA_VAL_TYPE_INT    = 1,
    LORA_VAL_TYPE_BOOL   = 2,
    LORA_VAL_TYPE_STRING = 3  /* Hex, Strings, Seriennummern, Firmware-Releases */
} lora_val_type_t;

struct view_data_lora_telemetry {
    data_origin_t   origin;    /* Data source tag */
    uint32_t        dev_addr;
    uint32_t        fcnt;
    lora_val_type_t val_type;
    uint8_t         context;   /* 0=Measurement, 1=Diagnostic, 2=History */
    bool            is_estimated; /* true = Replacement/Interpolated value */
    bool            is_alarm;     /* true = Active threshold violation */
    char            key[24];
    char            unit[12];
    union {
        float       f_val;
        int32_t     i_val;
        bool        b_val;
        char        str_val[32];
    } val;
};

/* ── LoRa Diagnostic Data ────────────────────────────────────────────────── */
#if CONFIG_LORA_ENABLE
struct view_data_lora_diag {
    int16_t  rssi;
    int8_t   snr;
    int16_t  noise_floor;
    uint32_t dev_addr;
    char     dev_name[32];
};
#endif

typedef enum {
    SD_STATE_UNCHECKED       = -1, /* Still unchecked / initialization pending */
    SD_STATE_MISMATCH        =  0, /* Validation failed: Wrong volume label or wrong device */
    SD_STATE_VALID_DEVICE    =  1, /* Belongs to this device, but no valid partitions */
    SD_STATE_VALID_FAT32     =  2, /* Belongs to device, FAT32 partition ready */
    SD_STATE_VALID_FAT32_LFS =  3  /* Belongs to device, FAT32 AND LittleFS partitions ready */
} sd_card_state_t;

/* ── SD-Card Info ───────────────────────────────────────────────────────── */

struct sd_card_info {
    bool is_present;
    bool is_usb_mounted;
    sd_card_state_t state;
    uint64_t total_mb;
    char volume_label[12];  /* Max 11 chars + null terminator for FAT32 */
    char expected_label[12];/* Generated from ESP32 MAC */
};

/* ── Event IDs (VIEW_EVENT_BASE) ─────────────────────────────────────────── */

/*
 * Event manifest for view_event_handle (VIEW_EVENT_BASE).
 *
 * Each entry documents:
 *   P  — producer(s)
 *   C  — consumer(s)
 *   Payload — data type posted with the event (NULL = no data)
 *   LVGL    — "lock required" = consumer must hold lv_port semaphore
 *
 * Bus: view_event_handle (main.c). Other buses: mqtt_app_event_handle,
 * ha_cfg_event_handle, cmd_cfg_event_handle.
 */
enum {
    /* P: wifi/wifi_model.c  C: wifi/wifi_view.c  Payload: uint8_t (enum start_screen) */
    VIEW_EVENT_SCREEN_START = 0,

    /* P: display/display_model.c  C: display/display_view.c  Payload: bool */
    VIEW_EVENT_TIME,

    /* P: wifi/wifi_model.c  C: mqtt/mqtt.c, wifi/wifi_view.c, ha/ha_mqtt.c */
    VIEW_EVENT_WIFI_ST,             /* struct view_data_wifi_st */

    /* P/C: TODO  Payload: char city[32] */
    VIEW_EVENT_CITY,

    /* P: sensor/sensor_model.c  C: sensor/sensor_view.c */
    VIEW_EVENT_SENSOR_DATA,         /* struct view_data_sensor_data */

    /* Trigger-only events (NULL payload) */
    VIEW_EVENT_SENSOR_TEMP_HISTORY,
    VIEW_EVENT_SENSOR_HUMIDITY_HISTORY,
    VIEW_EVENT_SENSOR_TVOC_HISTORY,
    VIEW_EVENT_SENSOR_CO2_HISTORY,

    /* P/C: TODO  Payload: struct view_data_sensor_history_data */
    VIEW_EVENT_SENSOR_DATA_HISTORY,

    /* P: wifi/wifi_model.c  C: wifi/wifi_view.c  Payload: struct view_data_wifi_list */
    VIEW_EVENT_WIFI_LIST,

    VIEW_EVENT_WIFI_LIST_START,     /* NULL — scan started */
    VIEW_EVENT_WIFI_LIST_REQ,       /* NULL — user requests scan */

    /* P: wifi/wifi_view.c  C: wifi/wifi_model.c  Payload: struct view_data_wifi_config */
    VIEW_EVENT_WIFI_CONNECT,

    /* P: wifi/wifi_model.c  C: wifi/wifi_view.c  Payload: struct view_data_wifi_connet_ret_msg */
    VIEW_EVENT_WIFI_CONNECT_RET,

    VIEW_EVENT_WIFI_CFG_DELETE,     /* NULL */

    /* P/C: TODO  Payload: struct view_data_time_cfg */
    VIEW_EVENT_TIME_CFG_UPDATE,
    VIEW_EVENT_TIME_CFG_APPLY,

    /* P: display/display_model.c, display/display_view.c  Payload: struct view_data_display */
    VIEW_EVENT_DISPLAY_CFG,

    VIEW_EVENT_BRIGHTNESS_UPDATE,   /* uint8_t brightness (0–100) */

    /* C: display/display_model.c  Payload: struct view_data_display */
    VIEW_EVENT_DISPLAY_CFG_APPLY,

    /* P: display/display_view.c  C: display/display_model.c  Payload: struct view_data_bl_ctrl
     * Brightness control (day curve / lux sensor mode). */
    VIEW_EVENT_BL_CTRL_APPLY,

    /* P: btn/btn.c  C: wifi/wifi_model.c, rp2040/rp2040.c  Payload: NULL */
    VIEW_EVENT_SHUTDOWN,

    /* C: wifi/wifi_model.c  Payload: NULL */
    VIEW_EVENT_FACTORY_RESET,

    /* P: btn/btn.c, display/display_model.c  Payload: bool (0=off, 1=on) */
    VIEW_EVENT_SCREEN_CTRL,

#if CONFIG_GUI_CONFIG_EXTERN
    /* P: settings_view.c  C: storage/sd_model.c  Payload: uint8_t (0=LittleFS only, 1=Full SD) */
    VIEW_EVENT_SD_FORMAT_REQ,

    /* P: storage/sd_model.c  C: settings_view.c  Payload: bool (true=success, false=failed) */
    VIEW_EVENT_SD_FORMAT_RET,

    /* P: sd_view.c  C: sd_model.c  Payload: NULL */
    VIEW_EVENT_SD_INFO_REQ,

    /* P: sd_model.c  C: sd_view.c  Payload: struct sd_card_info */
    VIEW_EVENT_SD_INFO_RET,

    /* P: sd_view.c  C: sd_model.c  Payload: bool (true=enable USB MSC, false=disable) */
    VIEW_EVENT_SD_USB_MOUNT_REQ,
#endif

#if CONFIG_LORA_ENABLE
    /* P: lora/lora_model.c  C: lora/lora_diag_view.c  Payload: struct view_data_lora_diag */
    VIEW_EVENT_LORA_DIAG_DATA,
#endif
    VIEW_EVENT_ALL,
};

#ifdef __cplusplus
}
#endif
