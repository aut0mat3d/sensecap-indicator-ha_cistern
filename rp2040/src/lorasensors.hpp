/**
 * @file lorasensors.hpp
 * @brief MicroSD Config Parser & LoRa P2P Device Table Manager for RP2040.
 */

#ifndef LORASENSORS_HPP
#define LORASENSORS_HPP

#include <Arduino.h>
#include <SdFat.h>
#include <ArduinoJson.h>
#include <PacketSerial.h>
#include <stdint.h>
#include "indicator_rp2040.hpp"

#define MAX_LORA_DEVICES                16
#define MAX_LORA_DECODERS               8
#define MAX_RULES_PER_DECODER           16
#define MAX_LORA_COMMANDS_PER_DECODER   8
#define MAX_REACTIONS_PER_DECODER       4
#define MAX_LUT_POINTS                  16
#define MAX_THRESHOLDS_PER_DEVICE       8
#define MAX_DEVICE_OFFSETS              4
#define MAX_DEVICE_LIMITS               8
#define MAX_MQTT_KEYS                   10    /* keys per device in the "mqtt" block */

/* MQTT key selection flags (device JSON "mqtt" block, packet 0x46) */
#define MQTT_KEY_FLAG_VALUE             0x01  /* publish the value */
#define MQTT_KEY_FLAG_ALARM             0x02  /* publish the alarm state of the key */

/* Packet 0x46: [0] type, [1..4] dev_addr, [5] count, count x entry
 * entry: key[16], flags(1), expire_after_sec(uint32 LE) */
#define MQTT_PKT_ENTRY_SIZE             21
#define MQTT_PKT_MAX_SIZE               (6 + MAX_MQTT_KEYS * MQTT_PKT_ENTRY_SIZE)

/** MQTT selection of one key (RAM only, parsed from the device JSON "mqtt" block) */
typedef struct __attribute__((packed)) {
    char     key[16];
    uint8_t  flags;               /* MQTT_KEY_FLAG_* */
    uint32_t expire_after_sec;    /* explicit "expire_after_sec" (0 = derived from the expected interval) */
} lora_mqtt_key_t;

typedef struct {
    uint8_t         count;
    lora_mqtt_key_t keys[MAX_MQTT_KEYS];
} lora_mqtt_cfg_t;

typedef enum {
    TANK_TYPE_NONE = 0,
    TANK_TYPE_RECTANGLE,
    TANK_TYPE_CYLINDER_VERTICAL,
    TANK_TYPE_CYLINDER_HORIZONTAL,
    TANK_TYPE_CONE_FRUSTUM,
    TANK_TYPE_LUT
} tank_type_t;

typedef struct {
    float depth_cm;
    float liters;
} lut_point_t;

typedef struct __attribute__((packed)) {
    uint8_t     type;
    float       max_depth_cm;
    float       width_cm;
    float       length_cm;
    float       diameter_cm;
    float       dish_height_cm;
    float       bottom_diameter_cm;
    float       top_diameter_cm;
    float       height_cm;
    float       cone_compensation;
    lut_point_t lut[MAX_LUT_POINTS];
    uint8_t     lut_count;
} tank_geometry_t;

typedef struct __attribute__((packed)) {
    char     rule_id[16];          /* "alarm_low", "alarm_frate" */
    char     key[16];              /* "depth", "flowrate", "battery_soc" */
    char     unit[16];             /* Resolved unit: "%", "cm", "m³/h", "°C", etc. */
    bool     is_percent;           /* true = value_percent in JSON, false = absolute */
    uint8_t  severity;             /* 0=danger, 1=warning, 2=info */
    uint8_t  op;                   /* 0=less_than (<), 1=greater_than (>) */
    float    threshold_val;        /* Original value from JSON (e.g. 15.0 or -2.0) */
    float    hysteresis_val;       /* Original hysteresis from JSON (e.g. 3.0 or 0.4) */
    uint8_t  damping;              /* Damping cycles (e.g. 0 or 2) */
    uint8_t  buzzer_mode;          /* 0=intermittent, 1=continuous, 2=off */
    char     needs[16];            /* Gate: alarm armed only while this boolean channel != 0 ("" = ungated) */
    bool     valid;
} lora_threshold_config_t;

typedef struct __attribute__((packed)) {
    char    unit_system[16]; /* "metric" or "imperial" */
    char    volume_unit[16]; /* "liters", "m3", "gallons" */
} tank_display_config_t;     /* layout must stay identical to main/lora/lora_model.h */

typedef struct __attribute__((packed)) {
    bool     enabled;         /* Enable P2P Mesh features */
    char     device_id[16];   /* Node ID ("AUTO" or custom string) */
    uint16_t network_id;      /* Mesh Network ID (e.g. 0x4A6F) */
    uint8_t  aes_key[16];     /* 128-bit Mesh AES Encryption Key */
    uint8_t  broadcast_ttl;   /* Default TTL hop count */
} lora_mesh_config_t;

typedef struct __attribute__((packed)) {
    char language[8];         /* e.g. "de", "en" */
    char posix_timezone[64];  /* e.g. "CET-1CEST,M3.5.0,M10.5.0/3" */
    char time_format[8];      /* "24h" or "12h" */
    char ntp_server[32];      /* e.g. "pool.ntp.org" */
    bool p2p_sync_enabled;    /* Enable P2P time mesh */
} lora_time_config_t;

typedef struct __attribute__((packed)) {
    uint32_t           rf_frequency_hz;
    uint8_t            rf_spreading_factor;
    uint16_t           rf_bandwidth_khz;
    uint8_t            rf_coding_rate;
    uint8_t            rf_preamble_len;
    uint8_t            sync_word;
    lora_mesh_config_t mesh;
    lora_time_config_t time_cfg; /* Integrated System Time & Language Config */
} lora_global_config_t;

typedef struct __attribute__((packed)) {
    uint8_t trigger_fport;
    uint8_t trigger_prefix;
    bool    trigger_encrypted;
    uint8_t target_fport;
    uint8_t payload_len;
    uint8_t payload_bytes[16];
    uint8_t max_retries;
    bool    valid;
} lora_device_reaction_t;

/* Downlink method of a sensor model (decoder JSON "downlink.method"); keep identical to main/lora/lora_model.h */
#define LORA_DL_METHOD_NONE            0   /* "none": the sensor takes no downlinks */
#define LORA_DL_METHOD_LORAWAN_CLASS_A 1   /* "lorawan_class_a" (default): reply in RX1 after an uplink */

typedef struct __attribute__((packed)) {
    uint8_t  method;
    uint16_t rx1_delay_ms;
    uint8_t  fport;
    bool     confirmed;
    uint8_t  preamble_symbols;
    int8_t   tx_power_dbm;
    uint8_t  max_retries;
    bool     fcnt16;            /* true: sensor tracks FCntDown as 16 bit only (wrap at 65536); unverified, off by default */
} lora_downlink_profile_t;

typedef struct __attribute__((packed)) {
    uint8_t fport;
    uint8_t encryption_mode;
    uint8_t cipher_offset;
    uint8_t key_type;
    uint8_t payload_offset;
    bool    valid;
} lora_fport_config_t;

typedef struct __attribute__((packed)) {
    char  key[16];
    float value;
    char  unit[8];
    bool  valid;
} lora_offset_config_t;

typedef struct __attribute__((packed)) {
    char    key[16];
    float   val_min;
    float   val_max;
    uint8_t cap_min;
    uint8_t cap_max;
    bool    valid;
} lora_limit_config_t;

typedef struct __attribute__((packed)) {
    char                   device_name[32];
    char                   medium[16];
    bool                   enabled;
    uint32_t               dev_addr;
    char                   dev_sn[32];
    char                   dev_eui[32];
    uint8_t                nwk_skey[16];
    uint8_t                app_skey[16];
    char                   decoder[32];
    int32_t                raw_offset_mm;
    lora_device_reaction_t reaction;
    uint32_t               fcnt_down;
    lora_fport_config_t    fport_cfg;
    tank_geometry_t        geometry;
    tank_display_config_t  display_cfg;
    uint8_t                 threshold_count;
    lora_threshold_config_t thresholds[MAX_THRESHOLDS_PER_DEVICE];
    uint8_t                 offset_count;
    lora_offset_config_t    offsets[MAX_DEVICE_OFFSETS];
    uint8_t                 limit_count;
    lora_limit_config_t     limits[MAX_DEVICE_LIMITS];
    uint32_t                report_interval_sec; /* Configured sensor transmit interval (device JSON, 60..3600 s); keep layout identical to main/lora/lora_model.h */
    lora_downlink_profile_t downlink;            /* From the decoder JSON "downlink" block */
} lora_device_config_t;

typedef struct {
    uint8_t  fport;
    uint8_t  channel;
    uint8_t  type;
    uint16_t offset;
    uint8_t  length;
    char     key[24];
    char     unit[12];
    char     target_unit[12];
    char     datatype[16];
    char     target_type[12];
    char     context[16];
    float    scale;
    float   val_min;
    float   val_max;
    bool    has_bounds;
    int8_t  value_map_idx;        /* index into the shared enum value-map pool, -1 = none */
} decoder_rule_t;

typedef struct {
    char     key[32];
    uint8_t  fport;
    char     raw_hex[64];
    char     prefix[16];
    char     datatype[16];
    char     unit[12];
    uint32_t default_val;
    bool     is_dynamic;
} lora_command_t;

typedef struct {
    uint8_t trigger_fport;
    uint8_t trigger_prefix;
    bool    trigger_encrypted;
    char    action_command[32];
    uint8_t target_fport;
    char    timing_mode[16];
    uint8_t max_retries;
} lora_reaction_t;

typedef struct {
    char                name[32];
    char                format[16];
    decoder_rule_t      rules[MAX_RULES_PER_DECODER];
    uint8_t             rule_count;
    lora_command_t      commands[MAX_LORA_COMMANDS_PER_DECODER];
    uint8_t             command_count;
    lora_reaction_t     reactions[MAX_REACTIONS_PER_DECODER];
    uint8_t             reaction_count;
    lora_fport_config_t fport_cfg;
    lora_downlink_profile_t downlink;
    bool                valid;
} lora_decoder_t;

/* ── Public API ────────────────────────────────────────────────────────── */
/**
 * @brief Dispatch a raw measurement from an internal/Grove I2C sensor through 
 *        the offset engine, data storage, and virtual decoders.
 */
void lorasensors_dispatch_local(PacketSerial &ps, uint32_t dev_addr, 
                                const char* key, float raw_val, const char* unit);
                                
void lora_telemetry_send_dynamic(PacketSerial& ps, uint32_t dev_addr, uint32_t fcnt, 
                                 uint8_t val_type, uint8_t context, 
                                 const char* key, const char* unit, 
                                 const void* val_data, size_t val_len);

void lorasensors_push_globals(PacketSerial &ps, bool valid_cfg);
/**
 * @brief Stream one device to the ESP32: configuration (0x3F fragments) followed by its MQTT key
 *        selection (0x46). The caller checks uart_link_can_queue(LORASENSORS_STREAM_CHUNK_SIZE) first
 *        (a multi-packet burst: never uart_link_can_send(), which caps at one UART_LINK_MAX_PACKET).
 * @return true if more devices follow.
 */
bool lorasensors_stream_single_device(PacketSerial &ps, size_t dev_idx);

/* Number of 0x3F fragments one device config occupies on the wire. */
#define LORA_DEV_CFG_FRAG_COUNT   ((sizeof(lora_device_config_t) + LORA_DEV_CFG_FRAG_PAYLOAD - 1) / LORA_DEV_CFG_FRAG_PAYLOAD)

/* Worst-case TX-ring demand of one device burst, checked via uart_link_can_queue() before
 * streaming: every config fragment (payload + fragment header + 2-byte ring length prefix)
 * plus the device's MQTT selection packet and its own ring prefix. Asserted at compile time to
 * fit UART_LINK_TX_RING_BYTES, so the stream can never stall on size. */
#define LORASENSORS_STREAM_CHUNK_SIZE   (sizeof(lora_device_config_t) \
                                         + LORA_DEV_CFG_FRAG_COUNT * (LORA_DEV_CFG_FRAG_HDR + 2) \
                                         + MQTT_PKT_MAX_SIZE + 2)
bool lorasensors_load_all(SdFat32 &sd);
const lora_global_config_t& lorasensors_get_globals(void);
const lora_device_config_t* lorasensors_find_device(uint32_t dev_addr);
size_t lorasensors_get_device_count(void);
void lorasensors_process_raw_frame(PacketSerial &ps, const uint8_t *buffer, size_t size);
const lora_command_t* lorasensors_find_command(const char* decoder_name, const char* cmd_key);
size_t lorasensors_build_command_payload(const lora_command_t* cmd, uint32_t val, uint8_t* out_bytes, size_t max_len);


/**
 * @brief Atomically patch a specific sensor offset in a device's JSON on SD card
 *        and synchronize internal RAM structures without requiring a reboot.
 *
 * @param sd Reference to mounted Fat32 filesystem
 * @param dev_addr Target device address
 * @param key Telemetry key (e.g. "depth")
 * @param value Numeric offset value
 * @param unit Engineering unit string (e.g. "mm", "cm")
 * @return true on success, false if device not found or write failed
 */
bool lorasensors_save_offset_to_sd(SdFat32 &sd, uint32_t dev_addr, const char *key,
                                   float value, const char *unit);

/**
 * @brief Persist a sensor's LoRaWAN downlink frame counter into its device JSON on FAT32.
 *        One counter per device; survives a reboot so downlinks stay within MAX_FCNT_GAP.
 */
bool lorasensors_save_fcnt_down_to_sd(SdFat32 &sd, uint32_t dev_addr, uint32_t fcnt_down);

/**
 * @brief Persist a GUI preference into /gui/storage/prefs.json on FAT32 (general GUI settings store,
 *        flat dotted keys, e.g. "cistern_view.horiz_bargraph.bar_scale_mode"="foc"). Other keys are
 *        preserved. This is a GUI store, not a device config.
 */
bool lorasensors_save_gui_pref_to_sd(SdFat32 &sd, const char *key, const char *value);

/**
 * @brief Atomically patch a specific threshold rule in a device's JSON on SD card
 *        and synchronize internal RAM structures without requiring a reboot.
 *
 * @param sd Reference to mounted Fat32 filesystem
 * @param dev_addr Target device address
 * @param rule_id Unique threshold identifier (e.g. "alarm_low")
 * @param is_percent True if value should be written as value_percent
 * @param threshold_val Numeric threshold value
 * @param hysteresis_val Numeric hysteresis value
 * @param damping Damping filter cycles
 * @param severity Severity enum (0=danger, 1=warning, 2=info)
 * @param buzzer_mode Buzzer enum (0=intermittent, 1=continuous, 2=off)
 * @return true on success, false if device/rule not found or write failed
 */
bool lorasensors_save_threshold_to_sd(SdFat32 &sd, uint32_t dev_addr, const char *rule_id,
                                      bool is_percent, float threshold_val, float hysteresis_val,
                                      uint8_t damping, uint8_t severity, uint8_t buzzer_mode);

#endif /* LORASENSORS_HPP */