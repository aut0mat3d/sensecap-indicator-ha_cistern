#ifndef LORA_MODEL_H
#define LORA_MODEL_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "gui_header.h"
#include "rp2040.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MAX_LORA_DEVICES          16
#define MAX_LORA_NEIGHBOURS       16   /* (relay node, sensor) pairs tracked for the mesh neighbour view */
#define MAX_LORA_UNKNOWN_RX       8    /* ring buffer of undecodable / unconfigured senders (newest on top) */
#define MAX_TX_QUEUE_SIZE         8
#define DUP_CACHE_SIZE            16
#define MAX_THRESHOLDS_PER_DEVICE 8
#define MAX_DEVICE_OFFSETS        4
#define MAX_DEVICE_LIMITS         8
#define MAX_LUT_POINTS            16

/* ── Packed Mirror Structs matching RP2040 Layout ──────────────────────── */

typedef struct __attribute__((packed)) {
    uint8_t trigger_fport;      /* Trigger FPort match (e.g. 13) */
    uint8_t trigger_prefix;     /* Trigger byte prefix (e.g. 0x55) */
    bool    trigger_encrypted;  /* False if payload on trigger FPort is unencrypted */
    uint8_t target_fport;       /* Target FPort for downlink (e.g. 85) */
    uint8_t payload_len;        /* Length of payload_bytes */
    uint8_t payload_bytes[16];  /* Raw command bytes (e.g. FF 84 00) */
    uint8_t max_retries;        /* Maximum retries, e.g. 3 */
    bool    valid;              /* Whether reaction rule is active */
} lora_device_reaction_t;

typedef struct __attribute__((packed)) {
    uint8_t fport;           /* Target FPort (e.g. 13) */
    uint8_t encryption_mode; /* 0=full, 1=none, 2=partial */
    uint8_t cipher_offset;   /* Offset where AES CTR starts (e.g. 1) */
    uint8_t key_type;        /* 0=app_skey, 1=nwk_skey */
    uint8_t payload_offset;  /* Offset where parser starts reading TLV (e.g. 1) */
    bool    valid;           /* Rule active */
} lora_fport_config_t;

/* Downlink method of a sensor model (decoder JSON "downlink.method"). New vendors / reply schemes get
 * their own method value and parameters; keep identical to rp2040/src/lorasensors.hpp. */
#define LORA_DL_METHOD_NONE           0   /* sensor takes no downlinks (decoder: "none") */
#define LORA_DL_METHOD_LORAWAN_CLASS_A 1  /* reply in RX1 after an uplink (decoder: "lorawan_class_a", default) */

typedef struct __attribute__((packed)) {
    uint8_t  method;            /* LORA_DL_METHOD_* */
    uint16_t rx1_delay_ms;      /* RX1 opens this long after the uplink end (LoRaWAN RECEIVE_DELAY1: 1000) */
    uint8_t  fport;             /* default FPort of the vendor commands (0 = none given) */
    bool     confirmed;         /* Confirmed Data Down: the sensor sets ACK in its next uplink */
    uint8_t  preamble_symbols;  /* downlink preamble (LoRaWAN: 8) */
    int8_t   tx_power_dbm;      /* EU868 868.0-868.6 MHz: max 14 dBm ERP */
    uint8_t  max_retries;       /* confirmed: further attempts when the ACK is missing */
    bool     fcnt16;            /* true: sensor tracks FCntDown as 16 bit only (wrap at 65536); unverified, off by default */
} lora_downlink_profile_t;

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
    char    unit_system[16];
    char    volume_unit[16];
} tank_display_config_t;     /* layout must stay identical to rp2040/src/lorasensors.hpp */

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
    tank_geometry_t        geometry;     /* Synchronize layout with RP2040 lorasensors.hpp */
    tank_display_config_t  display_cfg;  /* Synchronize layout with RP2040 lorasensors.hpp */
    uint8_t                 threshold_count;
    lora_threshold_config_t thresholds[MAX_THRESHOLDS_PER_DEVICE];
    uint8_t                 offset_count;
    lora_offset_config_t    offsets[MAX_DEVICE_OFFSETS];
    uint8_t                 limit_count;
    lora_limit_config_t     limits[MAX_DEVICE_LIMITS];
    uint32_t                report_interval_sec; /* Configured sensor transmit interval (device JSON, 60..3600 s); keep layout identical to rp2040/src/lorasensors.hpp */
    lora_downlink_profile_t downlink;            /* From the decoder JSON "downlink" block */
} lora_device_config_t;

typedef struct {
    uint32_t dev_addr;
    uint16_t fcnt;
} lora_dup_entry_t;

typedef enum {
    LORA_DEV_ST_WAITING = 0,  /* Booted, awaiting first frame */
    LORA_DEV_ST_ONLINE  = 1,  /* Received within nominal interval * 2.025 */
    LORA_DEV_ST_TIMEOUT = 2   /* Watchdog expired (> interval * 2.025) */
} lora_dev_state_t;

/**
 * @brief Dynamic runtime status of a configured LoRaWAN sensor.
 */
typedef struct {
    uint32_t         dev_addr;
    char             name[32];
    uint32_t         interval_sec;     /* Nominal roundtrip interval from JSON */
    uint32_t         timeout_sec;      /* interval_sec * 2.025 (5% jitter + 2 cycles) */
    uint32_t         last_seen_ts;     /* Unix timestamp (for UI formatting) */
    uint32_t         last_seen_ms;     /* Monotonic system tick ms (for drift-free watchdog) */
    int16_t          last_rssi;
    int8_t           last_snr;
    uint16_t         last_fcnt;
    uint16_t         fcnt_high;        /* Upper 16 bits of the 32-bit uplink FCnt (only 16 bits are on air), resolved via the MIC */
    bool             mic_verified;     /* An uplink MIC of this device matched since boot / config reload (nwk_skey proven) */
    uint32_t         rx_count;
    uint32_t         rx_count_p2p;     /* Subset of rx_count that arrived via P2P relay (rest = direct) */
    bool             is_p2p_relayed;   /* True if last reception arrived via P2P Mesh */
    lora_dev_state_t state;
} lora_device_status_t;

/**
 * @brief Why a received frame could not be decoded into one of our configured devices
 *        (populates the UNKNOWN discovery table).
 */
typedef enum {
    LORA_UNK_NO_DEVICE = 0,  /* LoRaWAN uplink, but its DevAddr is not in our device config */
    LORA_UNK_MIC_FAIL  = 1,  /* configured DevAddr but the uplink MIC failed (wrong nwk_skey) */
    LORA_UNK_NOT_LORAWAN = 2 /* on-air frame that does not parse as a LoRaWAN uplink (no DevAddr) */
} lora_unknown_reason_t;

/**
 * @brief One entry of the UNKNOWN sender table: a sender on the channel we cannot decode.
 *
 * Ring buffer, newest on top (older entries are evicted). Its purpose is commissioning /
 * diagnostics: a new sensor whose keys do not match shows up here with its DevAddr, which tells
 * the operator it is a key/decoder mismatch and not a radio problem.
 */
typedef struct {
    uint32_t dev_addr;       /* LoRaWAN DevAddr (valid only if has_dev_addr) */
    bool     has_dev_addr;   /* false for a non-LoRaWAN / unparseable frame */
    uint32_t last_seen_ts;   /* Unix timestamp */
    uint32_t last_seen_ms;   /* Monotonic system tick ms */
    int16_t  last_rssi;
    int8_t   last_snr;
    uint32_t count;          /* how often this sender was seen */
    uint8_t  reason;         /* lora_unknown_reason_t */
    bool     valid;
} lora_unknown_rx_t;

/**
 * @brief One entry of the mesh NEIGHBOUR table: at what RSSI/SNR a given mesh node hears a given
 *        sensor directly. src_node == this node's own id (p2p_node_id) means our own direct
 *        reception; other src_node values come from received NEIGHBOUR beacons (P2P type 0x4).
 *        Replaces the misnamed v1 lora_p2p_peer_t (which, lacking a sender id, keyed by sensor only).
 */
typedef struct {
    uint16_t src_node;         /* relaying node id (SRC); 0 reserved / unused */
    uint32_t dev_addr;         /* sensor DevAddr this node hears */
    int16_t  last_rssi;        /* dBm at which src_node hears the sensor */
    int8_t   last_snr;         /* dB */
    uint32_t last_seen_ts;     /* Unix timestamp */
    uint32_t last_seen_ms;     /* Monotonic system tick ms */
    uint32_t packet_count;     /* observations folded into this entry */
    bool     valid;
} lora_neighbour_t;

/**
 * @brief Get total number of configured LoRa devices.
 */
size_t lora_model_get_device_status_count(void);

/**
 * @brief Get device status by index.
 * @return Pointer to status struct, or NULL if index out of bounds.
 */
const lora_device_status_t* lora_model_get_device_status(size_t index);

/**
 * @brief Get device configuration by DevAddr.
 * @param dev_addr Target device address.
 * @return Pointer to internal device config, or NULL if not found.
 */
lora_device_config_t* lora_model_get_device_by_addr(uint32_t dev_addr);

/**
 * @brief Resolve a threshold to physical units (single source of truth for percent thresholds).
 *
 * Absolute thresholds are returned unchanged. Percent thresholds are resolved against the
 * reference range of the threshold's key: limits[key] (val_min..val_max), else
 * 0..geometry.max_depth_cm, else 0..100.
 *
 * @param dev      Device owning the threshold.
 * @param th       Threshold to resolve.
 * @param out_val  Physical threshold value.
 * @param out_hyst Physical hysteresis (always >= 0).
 */
void lora_model_resolve_threshold(const lora_device_config_t *dev, const lora_threshold_config_t *th,
                                  float *out_val, float *out_hyst);

/**
 * @brief Most severe threshold of a device key that a value crosses (display evaluation:
 *        direction and resolved level, no hysteresis or damping).
 * @param has_thresholds Optional: set to true if the key has at least one threshold.
 * @return Severity of the crossed threshold (0 = danger, 1 = warning, 2 = info), -1 if none.
 */
int lora_model_crossed_severity(uint32_t dev_addr, const char *key, float value, bool *has_thresholds);

/**
 * @brief This node's own 16-bit mesh id (SRC), derived from the base MAC. Own direct receptions are
 *        stored in the neighbour table under this id.
 */
uint16_t lora_model_own_node_id(void);

/**
 * @brief Mesh NEIGHBOUR table: at what RSSI/SNR each node (incl. this one) hears each sensor.
 */
size_t lora_model_get_neighbour_count(void);
const lora_neighbour_t* lora_model_get_neighbour(size_t index);

/**
 * @brief UNKNOWN sender table (ring, newest first): senders on the channel we cannot decode.
 *        Index 0 is the most recently seen entry.
 */
size_t lora_model_get_unknown_count(void);
const lora_unknown_rx_t* lora_model_get_unknown(size_t index);

/**
 * @brief Test hook: build a valid v2 NEIGHBOUR beacon (real shared key) from the given entries and
 *        feed it into this node's own RX path, to exercise the beacon receive + merge path over the
 *        serial console without a second node. entries = count × {DevAddr(4), Rssi(int8), Snr(int8)}.
 */
void lora_model_test_inject_neighbour(uint16_t src_node, const uint8_t *entries, uint8_t count,
                                      bool corrupt_mac);

/**
 * @brief Test hook: build a valid v2 DL_ANNOUNCE (real shared key) and feed it into the RX path,
 *        as if node src_node announced its intent to downlink to dev_addr with the given priority
 *        and intent lifetime, so the downlink coordination can be exercised without a second node.
 */
void lora_model_test_inject_announce(uint16_t src_node, uint32_t dev_addr, uint8_t prio,
                                     uint16_t ttl_sec, bool corrupt_mac);

/**
 * @brief Test hook: build a valid v2 CLAIM (real shared key) and feed it into the RX path, as if
 *        node src_node claimed the retransmit slot for (dev_addr, fcnt32), so the retransmit
 *        coordination (hold-off) can be exercised without a second node.
 */
void lora_model_test_inject_claim(uint16_t src_node, uint32_t dev_addr, uint32_t fcnt32,
                                  uint8_t slot, bool corrupt_mac);

/**
 * @brief Update the nominal reporting interval for a specific device.
 * @param dev_addr Device address.
 * @param interval_sec Nominal interval in seconds.
 */
void lora_model_set_device_interval(uint32_t dev_addr, uint32_t interval_sec);

/**
 * @brief UART Packet Type for sending raw LoRa frames from ESP32 to RP2040.
 */
#define PKT_TYPE_LORA_RAW_FRAME 0x32

typedef enum {
    LORA_MODE_DISABLED = 0,
    LORA_MODE_P2P,
    LORA_MODE_MESH
} lora_mode_t;

/* Frames of the TX queue (P2P only; LoRaWAN downlinks use the timed RX1 slot of the downlink jobs) */
typedef enum {
    TX_TYPE_P2P_RETRANSMIT   = 2,
    TX_TYPE_P2P_TIME         = 3,
    TX_TYPE_P2P_NEIGHBOUR    = 4,
    TX_TYPE_P2P_ANNOUNCE     = 5,
    TX_TYPE_P2P_CLAIM        = 6
} lora_tx_type_t;

/**
 * @brief Structure for queued P2P transmissions.
 */
typedef struct {
    uint8_t        raw_payload[256];
    uint8_t        payload_len;
    uint32_t       target_timestamp_ms;
    bool           iq_inverted;
    uint8_t        tx_power_dbm;
    lora_tx_type_t msg_type;        /* P2P_RETRANSMIT, P2P_TIME */
    uint32_t       dev_addr;
    uint16_t       trigger_fcnt;
    bool           valid;
} lora_tx_frame_t;

/**
 * @brief Initializes the LoRa background FreeRTOS task.
 */
void lora_model_init(void);

/**
 * @brief Handles incoming UART packet 0x35 (PKT_TYPE_PUSH_LORA_CFG) from RP2040.
 * 
 * @param buf Raw UART payload buffer.
 * @param len Length of payload buffer in bytes.
 */
void lora_model_on_rp2040_cfg_received(const uint8_t *buf, size_t len);

void lora_model_on_rp2040_device_received(const uint8_t *buf, size_t len);

/**
 * @brief Driver worker called periodically to check IRQ registers, TX queue, and noise floor.
 */
void lora_model_update(void);

/**
 * @brief Prepares and enqueues a P2P RETRANSMIT broadcast packet (encrypted raw TLV payload).
 * 
 * @param dev_addr Target sensor device address.
 * @param fcnt Uplink frame counter.
 * @param fport Uplink FPort.
 * @param ttl Time-to-Live hop count.
 * @param raw_tlv Decrypted TLV bytes.
 * @param tlv_len Length of TLV payload.
 * @param target_ts_ms Target timestamp in milliseconds.
 * @return true if successfully enqueued.
 */
bool lora_model_enqueue_retransmit(uint32_t dev_addr, uint32_t fcnt32, uint8_t fport,
                                   uint8_t ttl, uint32_t fcnt_down, const uint8_t *raw_tlv, size_t tlv_len,
                                   uint32_t target_ts_ms);

/**
 * @brief Test hook: build a valid P2P mesh v2 RETRANSMIT (real shared key, CTR + CMAC) and feed it
 *        into this node's own RX path, so the v2 receive pipeline can be exercised over the serial
 *        console without a second node. corrupt_mac flips the MAC to test rejection. ttl > 1 also
 *        triggers an actual on-air re-retransmit (set ttl = 1 to keep it purely local).
 */
void lora_model_test_inject_retransmit(uint32_t dev_addr, uint32_t fcnt32, uint8_t fport, uint8_t ttl,
                                       uint32_t fcnt_down, const uint8_t *tlv, size_t tlv_len, bool corrupt_mac);

/* ── LoRaWAN downlinks (console / GUI) ─────────────────────────────────────
 * A request creates a downlink job for one device; it waits for the next direct uplink of that
 * sensor and is sent in its RX1 window (no P2P CLAIM, no random delay). Results are logged as
 * "[DL]" lines (tag lora_dl). Safe to call from any task: the LoRa task takes the request over.
 * A new job for the same device replaces a pending one. */
#define LORA_DL_MAX_PAYLOAD 51   /* EU868 DR0-DR2 (SF12-SF10) application payload limit */

typedef enum {
    LORA_DL_KEY_DEFAULT = 0,   /* FPort 0: NwkSKey, else AppSKey (LoRaWAN) */
    LORA_DL_KEY_APP,
    LORA_DL_KEY_NWK,
    LORA_DL_KEY_NONE,          /* FRMPayload not encrypted (non-standard, experiments) */
    LORA_DL_KEY_CUSTOM         /* given 128-bit key (experiments) */
} lora_dl_key_mode_t;

typedef struct {
    char               device[32];     /* device name (case-insensitive) or DevAddr in hex */
    uint8_t            fport;
    bool               fport_set;      /* false: FPort of the decoder downlink profile */
    uint8_t            payload[LORA_DL_MAX_PAYLOAD];
    uint8_t            len;
    lora_dl_key_mode_t key_mode;
    uint8_t            key[16];        /* LORA_DL_KEY_CUSTOM */
    int8_t             confirmed;      /* -1: profile, 0: unconfirmed, 1: confirmed */
    int8_t             guess;          /* -1/1: search for the sensor counter after 2 failures (confirmed only), 0: off */
    bool               fcnt_set;       /* false: FCntDown = this node's stored counter + 1 */
    uint32_t           fcnt_down;      /* explicit FCntDown when fcnt_set (also disables the search) */
    int16_t            retries;        /* -1: profile */
    int32_t            rx1_delay_ms;   /* -1: profile */
    int16_t            preamble;       /* -1: profile */
    int16_t            power_dbm;      /* LORA_DL_POWER_PROFILE: profile */
} lora_dl_request_t;

#define LORA_DL_POWER_PROFILE (-128)

/** Initializes a request with "use the profile" for every optional field */
void lora_model_dl_request_init(lora_dl_request_t *req);

/** Queues a downlink job (false: another console request is still being taken over) */
bool lora_model_request_downlink(const lora_dl_request_t *req);

/** Cancels the job of a device ("all" for every job) */
bool lora_model_request_downlink_cancel(const char *device);

/** Logs all downlink jobs */
bool lora_model_request_downlink_status(void);

/** Sets this node's stored downlink counter for a device and persists it (SD). Use after recovering
 *  a known value, or to correct it; the next downlink then uses this value + 1. */
bool lora_model_request_downlink_setcounter(const char *device, uint32_t fcnt_down);

/**
 * @brief Requests a Standalone P2P Time Broadcast frame.
 *
 * Safe to call from any task: the request is handed over to the LoRa task, which owns the TX queue
 * and the SX1262 and enqueues the frame on its next cycle. A newer request replaces a pending one.
 *
 * @param utc_timestamp Current UTC Unix timestamp.
 * @return true if the request was accepted (mesh enabled, valid timestamp).
 */
bool lora_model_enqueue_time_broadcast(uint32_t utc_timestamp);

/* ── Time provenance / quality ─────────────────────────────────────────────
 * The mesh only adopts time of tier >= MESH and never ESTIMATED/NONE, so a node running on an
 * SD-fallback guess (post-blackout) can never sync its peers (worst case 2). A node that had real
 * NTP and kept running (USV) stays NTP tier and leads the mesh (worst case 1). */
typedef enum {
    TIME_TIER_NONE      = 0,   /* no valid time: live view + alarms may run, archiving must not */
    TIME_TIER_ESTIMATED = 1,   /* SD-fallback guess: used locally, never propagated for sync */
    TIME_TIER_MESH      = 2,   /* adopted from a peer whose chain roots in real NTP */
    TIME_TIER_NTP       = 3,   /* our own SNTP (fresh, or free-running since it this power cycle) */
} lora_time_tier_t;

/** Mark our clock as freshly set by real NTP (SNTP). @p ntp_ref_utc = the sync time (origin ref). */
void lora_time_mark_ntp(uint32_t ntp_ref_utc);
/** Mark our clock as an SD-fallback estimate (never propagated to peers for sync). */
void lora_time_mark_estimated(void);
/** Current time tier (for the SNTP/SD-recovery guards). */
lora_time_tier_t lora_time_tier_get(void);

/* ── RF diagnostics (console) ──────────────────────────────────────────────
 * Safe to call from any task: the request is handed to the LoRa task, which owns the SX1262 and
 * runs it step by step (one radio access per cycle, never blocking). Results are logged with the
 * tag "lora_rf". A new request is refused (false) while another one is running. */

/** Measure the instantaneous RSSI `samples` times (one per LoRa cycle, ~10 ms) on the RX channel */
bool lora_model_request_rssi(uint16_t samples);

/**
 * @brief Step the receiver from start_hz to stop_hz and log the RSSI per step (`samples` readings
 *        each), then return to the RX channel. No transmissions while it runs.
 */
bool lora_model_request_scan(uint32_t start_hz, uint32_t stop_hz, uint32_t step_hz, uint16_t samples);

/**
 * @brief Receive on another frequency until called with 0 or the radio is reconfigured (not stored).
 *        While active nothing is transmitted (no P2P frames on a foreign channel).
 */
bool lora_model_request_freq_override(uint32_t freq_hz);

#define LORA_DIAG_FREQ_MIN_HZ   850000000UL
#define LORA_DIAG_FREQ_MAX_HZ   930000000UL
#define LORA_DIAG_SCAN_MAX_STEPS 400

#ifdef __cplusplus
}
#endif

#endif /* LORA_MODEL_H */