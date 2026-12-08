#include "cmd.h"
#include "esp_log.h"
#include "argtable3/argtable3.h"
#include "esp_console.h"

#include "mqtt_bridge.h"
#include "storage_nvs.h"
#include "indicator_util.h"

#include "rp2040.h"
#include "lora_model.h"
#include "view_data.h"
#include "chart_query_scheduler.h"
#include "alarm_model.h"
#include "alarm_view.h"
#include "bsp_lcd.h"
#include "screenshot.h"
#include "display_model.h"
#include "settings_view.h"
#include "lora_diag_view.h"
#include "sd_view.h"
#include "key_detail_view.h"
#include "device_config_controller.h"
#include "lvgl.h"
#include "esp_lcd_panel_rgb.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lvgl_port.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static const char *TAG = "CMD_RESP";

#define PROMPT_STR "Indicator"

ESP_EVENT_DEFINE_BASE(CMD_CFG_EVENT_BASE);
esp_event_loop_handle_t cmd_cfg_event_handle;

/* ── MQTT ──────────────────────────────────────────────────────────────── */

static int cmd_mqtt_status(int argc, char **argv) {
    (void)argc;
    (void)argv;
    mqtt_bridge_print_status();
    printf("\nBroker settings: %s on the SD card; published keys: \"mqtt\" block of each device JSON.\n",
           MQTT_BRIDGE_CONFIG_PATH);
    return 0;
}

static void register_mqtt_status(void) {
    const esp_console_cmd_t cmd = {
        .command = "mqtt",
        .help    = "Show MQTT configuration (from /config/mqtt.json), connection state and published entities",
        .hint    = NULL,
        .func    = &cmd_mqtt_status,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&cmd));
}

/* ── Telemetry & Historical Debugging Commands ─────────────────────────── */

static int cmd_telem_inject(int argc, char **argv) {
    if (argc < 4) {
        printf("Usage: telem_inject <dev_hex> <key> <val> [unit]\n");
        return 1;
    }

    uint32_t dev_addr = (uint32_t)strtoul(argv[1], NULL, 16);
    const char *key = argv[2];
    float val = strtof(argv[3], NULL);
    const char *unit = (argc >= 5) ? argv[4] : "";

    struct view_data_lora_telemetry telem = {0};
    telem.origin = DATA_ORIGIN_LORA;
    telem.dev_addr = dev_addr;
    telem.fcnt = 0;
    telem.val_type = LORA_VAL_TYPE_FLOAT;
    telem.val.f_val = val;
    telem.context = 0; /* Measurement */
    strlcpy(telem.key, key, sizeof(telem.key));
    strlcpy(telem.unit, unit, sizeof(telem.unit));

    esp_event_post_to(view_event_handle, VIEW_EVENT_BASE,
                      VIEW_EVENT_LORA_TELEMETRY, &telem,
                      sizeof(telem), portMAX_DELAY);

    printf("Injected: DevAddr=0x%08lX, Key='%s', Val=%.2f %s\n",
           (unsigned long)dev_addr, key, val, unit);
    return 0;
}

static void register_telem_inject(void) {
    const esp_console_cmd_t cmd = {
        .command = "telem_inject",
        .help    = "Inject telemetry value directly into event loop and UI",
        .hint    = "<dev_hex> <key> <val> [unit]",
        .func    = &cmd_telem_inject,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&cmd));
}

static int cmd_chart_poll(int argc, char **argv) {
    if (argc < 4) {
        printf("Usage: chart_poll <dev_hex> <key> <zone_0_to_2>\n");
        return 1;
    }

    uint32_t dev_addr = (uint32_t)strtoul(argv[1], NULL, 16);
    const char *key = argv[2];
    uint8_t zone_idx = (uint8_t)atoi(argv[3]);

    if (zone_idx > 2) {
        printf("Error: zone must be 0 (7d), 1 (24h), or 2 (55m)\n");
        return 1;
    }

    bool ok = chart_query_scheduler_trigger_poll(dev_addr, key, zone_idx);
    printf("Chart poll for 0x%08lX '%s' Zone %u: %s\n",
           (unsigned long)dev_addr, key, zone_idx, ok ? "ENQUEUED" : "FAILED (Not found)");
    return ok ? 0 : 1;
}

static void register_chart_poll(void) {
    const esp_console_cmd_t cmd = {
        .command = "chart_poll",
        .help    = "Trigger historical query via FIFO scheduler",
        .hint    = "<dev_hex> <key> <zone_0_to_2>",
        .func    = &cmd_chart_poll,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&cmd));
}

static int cmd_alarm_mute(int argc, char **argv) {
    uint32_t sec = 7200; /* Default: 2 hours */
    if (argc >= 2) {
        sec = (uint32_t)strtoul(argv[1], NULL, 10);
    }

    alarm_mute(sec);
    alarm_buzzer_stop();

    if (sec == 0) {
        printf("Alarms muted permanently.\n");
    } else {
        printf("Alarms muted for %lu seconds (%lu minutes).\n", 
               (unsigned long)sec, (unsigned long)(sec / 60));
    }
    return 0;
}

static void register_alarm_mute(void) {
    const esp_console_cmd_t cmd = {
        .command = "alarm_mute",
        .help    = "Mute alarm buzzer (default: 7200s, 0=indefinite)",
        .hint    = "[seconds]",
        .func    = &cmd_alarm_mute,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&cmd));
}

static int cmd_alarm_ack(int argc, char **argv) {
    alarm_view_acknowledge_all();
    printf("All active alarms acknowledged.\n");
    return 0;
}

static void register_alarm_ack(void) {
    const esp_console_cmd_t cmd = {
        .command = "alarm_ack",
        .help    = "Acknowledge all active alarms and stop buzzer",
        .hint    = NULL,
        .func    = &cmd_alarm_ack,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&cmd));
}

/* ── Display diagnostics: lcd_restart / lcd_rgb_reinit ────────────────── */
/*
 * Used while the ~15 px horizontal display shift is visible, to locate where it lives:
 *  - lcd_restart: resynchronizes only the ESP32 side (GDMA + LCD FIFO restart at the next VSYNC),
 *                 the panel is not touched. Fixes the image -> shift is in the ESP32 data stream.
 *  - (panel reset + re-init was tested on 2026-11-17 and did NOT fix the shift; it is not offered
 *    as a command because the panel's 3-wire SPI shares GPIO41/48 with the SX1262 SPI bus and
 *    re-running lcd_panel_st7701s_init() at runtime takes these pins away from the radio)
 *  - lcd_rgb_reinit: full stop/reset/start of the ESP32 LCD engine. Fixes the image while
 *                 lcd_restart does not -> the engine/FIFO lost alignment in the driver's
 *                 restart path (ESP32-S3 restart workaround) or during an underrun.
 */
static int cmd_lcd_restart(int argc, char **argv) {
    esp_lcd_panel_handle_t panel = bsp_lcd_get_panel_handle();
    if (!panel) {
        printf("No LCD panel handle\n");
        return 1;
    }
    esp_err_t err = esp_lcd_rgb_panel_restart(panel);
    printf("RGB stream restart requested (applied at next VSYNC): %s\n", esp_err_to_name(err));
    return err == ESP_OK ? 0 : 1;
}

static int cmd_lcd_rgb_reinit(int argc, char **argv) {
    esp_lcd_panel_handle_t panel = bsp_lcd_get_panel_handle();
    if (!panel) {
        printf("No LCD panel handle\n");
        return 1;
    }
    /* Full restart of the ESP32 LCD engine (stop, reset, FIFO reset, bounce prefill, DMA start,
     * engine start) - unlike lcd_restart, which only restarts GDMA/FIFO while the engine keeps
     * running. Rendering is paused meanwhile so LVGL does not swap frame buffers in between. */
    lvgl_port_lock(0);
    esp_err_t err = esp_lcd_panel_init(panel);
    lvgl_port_unlock();
    printf("RGB engine fully restarted: %s\n", esp_err_to_name(err));
    return err == ESP_OK ? 0 : 1;
}

extern void broker_view_scrolltest(void);
static int cmd_scrolltest(int argc, char **argv) {
    broker_view_scrolltest();
    printf("scrolltest running ~24s; check the next [RENDER] line for scroll fps\n");
    return 0;
}

static int cmd_screenshot(int argc, char **argv) {
    int step = 1;
    if (argc >= 2) {
        step = atoi(argv[1]);
        if (step < 1) step = 1;
    }
    int rc = screenshot_dump_console(step);
    if (rc != 0) {
        printf("screenshot not started (%d) - busy or out of memory\n", rc);
        return 1;
    }
    printf("screenshot started (step %d); SHOT_BEGIN..SHOT_END follows in the log, "
           "decode with scripts/decode_screenshot.py\n", step);
    return 0;
}

/* ── Command: goto ─────────────────────────────────────────────────────────
 * Navigate the GUI to a named page from the console, so a screenshot (or a
 * future PC helper tool) can reach any page without a finger on the panel.
 * Builtin pages are full-screen modals; the openers must run in LVGL context,
 * so they are dispatched via lv_async_call (registered under the LVGL lock).
 * The screen-enum pages reuse the same VIEW_EVENT_SCREEN_START path as the
 * settings tiles. Device-bound pages target the cistern sensor. */

#define GOTO_CISTERN_DEV_ADDR 0x05975DC9u

static void goto_cb_settings(void *d)  { (void)d; settings_view_show_tile(0); }
static void goto_cb_settings2(void *d) { (void)d; settings_view_show_tile(1); }
static void goto_cb_lora(void *d)      { (void)d; lora_diag_view_show(); }
static void goto_cb_alarm(void *d)     { (void)d; alarm_view_show(); }
static void goto_cb_sd(void *d)        { (void)d; sd_view_show(); }
static void goto_cb_thresholds(void *d){ device_config_controller_open_thresholds((uint32_t)(uintptr_t)d); }

static void goto_cb_leveldetail(void *d) {
    (void)d;
    /* Mirrors the cistern horiz-bargraph short-click: flow rate + level, 24 h. */
    key_detail_opts_t opts = {
        .dev_addr = GOTO_CISTERN_DEV_ADDR,
        .trends = {
            { .key = "flowrate", .include_zero = true },
            { .key = "depth",    .include_zero = false },
        },
        .trend_count = 2,
        .preset_idx  = KEY_DETAIL_PRESET_24H,
    };
    key_detail_view_show_ex(&opts);
}

static void goto_cb_battery(void *d) {
    (void)d;
    key_detail_view_show(GOTO_CISTERN_DEV_ADDR, "battery_soc");
}

static void goto_async(lv_async_cb_t cb, void *arg) {
    lvgl_port_lock(portMAX_DELAY);
    lv_async_call(cb, arg);
    lvgl_port_unlock();
}

static void goto_post_screen(uint8_t screen) {
    esp_event_post_to(view_event_handle, VIEW_EVENT_BASE, VIEW_EVENT_SCREEN_START,
                      &screen, sizeof(screen), portMAX_DELAY);
}

static int cmd_goto(int argc, char **argv) {
    if (argc < 2) {
        printf("usage: goto <page>\n"
               "  pages: cistern, settings, settings2, lora, alarm, sd,\n"
               "         thresholds, leveldetail, battery, display, broker, wifi\n"
               "  then run 'screenshot' once the page has settled.\n");
        return 1;
    }
    const char *p = argv[1];
    if      (!strcmp(p, "settings"))    goto_async(goto_cb_settings, NULL);
    else if (!strcmp(p, "settings2"))   goto_async(goto_cb_settings2, NULL);
    else if (!strcmp(p, "lora"))        goto_async(goto_cb_lora, NULL);
    else if (!strcmp(p, "alarm"))       goto_async(goto_cb_alarm, NULL);
    else if (!strcmp(p, "sd"))          goto_async(goto_cb_sd, NULL);
    else if (!strcmp(p, "thresholds"))  goto_async(goto_cb_thresholds, (void *)(uintptr_t)GOTO_CISTERN_DEV_ADDR);
    else if (!strcmp(p, "leveldetail")) goto_async(goto_cb_leveldetail, NULL);
    else if (!strcmp(p, "battery"))     goto_async(goto_cb_battery, NULL);
    else if (!strcmp(p, "display"))     goto_post_screen(SCREEN_DISPLAY_MODAL);
    else if (!strcmp(p, "broker"))      goto_post_screen(SCREEN_BROKER_MODAL);
    else if (!strcmp(p, "wifi"))        goto_post_screen(SCREEN_WIFI_CONFIG);
    else if (!strcmp(p, "cistern")) {
        printf("'cistern' is the start page; press Back on any open page to return, "
               "or reboot. Nothing to open.\n");
        return 0;
    } else {
        printf("unknown page '%s' (try: goto)\n", p);
        return 1;
    }
    printf("goto %s dispatched; wait ~0.5 s, then run 'screenshot'\n", p);
    return 0;
}

/* ── Commands: display_get / display_set ────────────────────────────────────
 * Read and set everything the Display settings page controls, over the console,
 * as parseable key=value lines, for a PC helper tool. Sets go through the same
 * VIEW_EVENT_*_APPLY events the GUI posts (validation / persist / live apply). */

static uint16_t hhmm_to_min(const char *s) {
    int v = atoi(s);            /* "0600" -> 600, "2330" -> 2330 (decimal) */
    int h = v / 100, m = v % 100;
    if (h < 0) h = 0; if (h > 23) h = 23;
    if (m < 0) m = 0; if (m > 59) m = 59;
    return (uint16_t)(h * 60 + m);
}

static int cmd_display_get(int argc, char **argv) {
    (void)argc; (void)argv;
    struct view_data_bl_ctrl c;  display_bl_ctrl_get(&c);
    struct view_data_display d;  _display_cfg_get(&d);
    uint8_t cur = display_bl_current_target();
    float lux = 0.0f; uint32_t luxdev = 0, luxage = 0;
    bool luxok = display_bl_lux_source(&lux, &luxdev, &luxage);

    printf("\nDISPLAY_BEGIN\n");
    printf("mode=%u\n", c.mode);                               /* 0 manual, 1 schedule, 2 sensor */
    printf("manual_pct=%d\n", d.brightness);
    printf("sleep_en=%d sleep_min=%d\n", d.sleep_mode_en ? 1 : 0, d.sleep_mode_time_min);
    for (int i = 0; i < BL_ANCHOR_COUNT; i++) {
        printf("anchor%d en=%d time=%02u%02u pct=%u\n", i, c.anchor[i].enabled ? 1 : 0,
               c.anchor[i].min_of_day / 60, c.anchor[i].min_of_day % 60, c.anchor[i].pct);
    }
    printf("nightoff en=%d from=%02u%02u to=%02u%02u\n", c.night_off_enabled ? 1 : 0,
           c.night_off_from / 60, c.night_off_from % 60, c.night_off_to / 60, c.night_off_to % 60);
    printf("lux lux_min=%u lux_max=%u bright_min=%u bright_max=%u stale_h=%u\n",
           c.lux_min, c.lux_max, c.sensor_bright_min, c.sensor_bright_max, c.stale_hours);
    printf("lux_source avail=%d dev=0x%08lX value=%.1f age_s=%lu\n",
           luxok ? 1 : 0, (unsigned long)luxdev, (double)lux, (unsigned long)luxage);
    printf("current_pct=%u\n", cur);
    printf("DISPLAY_END\n");
    return 0;
}

static int cmd_display_set(int argc, char **argv) {
    if (argc < 3) {
        printf("usage: display_set <key> <value...>\n"
               "  mode <0|1|2>                          (0 manual, 1 schedule/auto, 2 sensor)\n"
               "  manual <pct 1..100>                   manual brightness\n"
               "  sleep <0|1> [minutes]                 inactivity sleep on/off (+ timeout)\n"
               "  anchor <0..3> <0|1> <hhmm> <pct>      day-curve anchor: enabled, time, percent\n"
               "  nightoff <0|1> <hhmm_from> <hhmm_to>  night display-off window\n"
               "  lux <lmin> <lmax> <bmin> <bmax> <staleh>  sensor-mode mapping (Phase 3)\n");
        return 1;
    }
    const char *key = argv[1];

    if (!strcmp(key, "mode")) {
        int m = atoi(argv[2]);
        if (m < 0 || m > 2) { printf("mode must be 0..2\n"); return 1; }
        struct view_data_bl_ctrl c; display_bl_ctrl_get(&c); c.mode = (uint8_t)m;
        esp_event_post_to(view_event_handle, VIEW_EVENT_BASE, VIEW_EVENT_BL_CTRL_APPLY, &c, sizeof(c), portMAX_DELAY);
    } else if (!strcmp(key, "manual")) {
        int p = atoi(argv[2]); if (p < 1) p = 1; if (p > 100) p = 100;
        struct view_data_display d; _display_cfg_get(&d); d.brightness = p;
        esp_event_post_to(view_event_handle, VIEW_EVENT_BASE, VIEW_EVENT_DISPLAY_CFG_APPLY, &d, sizeof(d), portMAX_DELAY);
    } else if (!strcmp(key, "sleep")) {
        struct view_data_display d; _display_cfg_get(&d);
        d.sleep_mode_en = (atoi(argv[2]) != 0);
        if (argc >= 4) d.sleep_mode_time_min = atoi(argv[3]);
        esp_event_post_to(view_event_handle, VIEW_EVENT_BASE, VIEW_EVENT_DISPLAY_CFG_APPLY, &d, sizeof(d), portMAX_DELAY);
    } else if (!strcmp(key, "anchor")) {
        if (argc < 6) { printf("usage: display_set anchor <0..3> <0|1> <hhmm> <pct>\n"); return 1; }
        int i = atoi(argv[2]);
        if (i < 0 || i >= BL_ANCHOR_COUNT) { printf("anchor index must be 0..%d\n", BL_ANCHOR_COUNT - 1); return 1; }
        struct view_data_bl_ctrl c; display_bl_ctrl_get(&c);
        c.anchor[i].enabled    = (atoi(argv[3]) != 0);
        c.anchor[i].min_of_day = hhmm_to_min(argv[4]);
        int p = atoi(argv[5]); if (p < 1) p = 1; if (p > 100) p = 100; c.anchor[i].pct = (uint8_t)p;
        esp_event_post_to(view_event_handle, VIEW_EVENT_BASE, VIEW_EVENT_BL_CTRL_APPLY, &c, sizeof(c), portMAX_DELAY);
    } else if (!strcmp(key, "nightoff")) {
        if (argc < 5) { printf("usage: display_set nightoff <0|1> <hhmm_from> <hhmm_to>\n"); return 1; }
        struct view_data_bl_ctrl c; display_bl_ctrl_get(&c);
        c.night_off_enabled = (atoi(argv[2]) != 0);
        c.night_off_from    = hhmm_to_min(argv[3]);
        c.night_off_to      = hhmm_to_min(argv[4]);
        esp_event_post_to(view_event_handle, VIEW_EVENT_BASE, VIEW_EVENT_BL_CTRL_APPLY, &c, sizeof(c), portMAX_DELAY);
    } else if (!strcmp(key, "lux")) {
        if (argc < 7) { printf("usage: display_set lux <lmin> <lmax> <bmin> <bmax> <staleh>\n"); return 1; }
        struct view_data_bl_ctrl c; display_bl_ctrl_get(&c);
        c.lux_min           = (uint16_t)atoi(argv[2]);
        c.lux_max           = (uint16_t)atoi(argv[3]);
        c.sensor_bright_min = (uint8_t)atoi(argv[4]);
        c.sensor_bright_max = (uint8_t)atoi(argv[5]);
        c.stale_hours       = (uint8_t)atoi(argv[6]);
        esp_event_post_to(view_event_handle, VIEW_EVENT_BASE, VIEW_EVENT_BL_CTRL_APPLY, &c, sizeof(c), portMAX_DELAY);
    } else {
        printf("unknown key '%s' (try: display_set)\n", key);
        return 1;
    }
    printf("display_set %s applied\n", key);
    return 0;
}

static void register_lcd_diag(void) {
    const esp_console_cmd_t display_get_cmd = {
        .command = "display_get",
        .help    = "Print all Display settings (mode, brightness, sleep, day-curve anchors, night-off, "
                   "lux config + lux source status) as key=value lines for a PC tool",
        .hint    = NULL,
        .func    = &cmd_display_get,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&display_get_cmd));

    const esp_console_cmd_t display_set_cmd = {
        .command = "display_set",
        .help    = "Set a Display setting: mode|manual|sleep|anchor|nightoff|lux (run without args for usage)",
        .hint    = NULL,
        .func    = &cmd_display_set,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&display_set_cmd));

    const esp_console_cmd_t goto_cmd = {
        .command = "goto",
        .help    = "Navigate the GUI to a named page (settings, lora, alarm, sd, thresholds, "
                   "leveldetail, battery, display, broker, wifi, settings2) for screenshots/tooling",
        .hint    = NULL,
        .func    = &cmd_goto,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&goto_cmd));

    const esp_console_cmd_t scrolltest_cmd = {
        .command = "scrolltest",
        .help    = "Diagnostics: open broker modal and auto-scroll ~24s to measure scroll render fps",
        .hint    = NULL,
        .func    = &cmd_scrolltest,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&scrolltest_cmd));

    const esp_console_cmd_t screenshot_cmd = {
        .command = "screenshot",
        .help    = "Capture the active screen (RGB888) and stream it base64 to the console; "
                   "optional arg = pixel step (1=full, 2=half res). Decode with scripts/decode_screenshot.py",
        .hint    = NULL,
        .func    = &cmd_screenshot,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&screenshot_cmd));

    const esp_console_cmd_t rgb_reinit_cmd = {
        .command = "lcd_rgb_reinit",
        .help    = "Diagnostics: full restart of the ESP32 RGB LCD engine (stop/reset/start), panel untouched",
        .hint    = NULL,
        .func    = &cmd_lcd_rgb_reinit,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&rgb_reinit_cmd));

    const esp_console_cmd_t restart_cmd = {
        .command = "lcd_restart",
        .help    = "Diagnostics: restart the ESP32 RGB stream (GDMA/FIFO) at the next VSYNC, panel untouched",
        .hint    = NULL,
        .func    = &cmd_lcd_restart,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&restart_cmd));

}

/* ── Command: lora_inject ──────────────────────────────────────────────── */

static int cmd_lora_inject(int argc, char **argv) {
    if (argc < 3) {
        printf("\nUsage:\n");
        printf("  lora_inject <dev_hex> [fport] <hex_payload>\n\n");
        printf("Examples:\n");
        printf("  lora_inject 05975DC9 13 5503770100   (Explicit FPort 13)\n");
        printf("  lora_inject 05975DC9 5503770100      (Default FPort 13)\n");
        printf("  lora_inject 05975DC9 13 5503770A00   (10 cm raw + 95 cm offset = 105 cm)\n\n");
        return 1;
    }

    uint32_t dev_addr = (uint32_t)strtoul(argv[1], NULL, 16);
    uint8_t fport = 13;
    const char *hex_str = NULL;

    if (argc >= 4) {
        fport = (uint8_t)strtoul(argv[2], NULL, 0);
        hex_str = argv[3];
    } else {
        hex_str = argv[2];
    }

    if (strncmp(hex_str, "0x", 2) == 0 || strncmp(hex_str, "0X", 2) == 0) {
        hex_str += 2;
    }

    size_t hex_len = strlen(hex_str);
    if (hex_len == 0 || hex_len % 2 != 0) {
        printf("Error: hex_payload must have an even number of hex characters.\n");
        return 1;
    }

    size_t frm_len = hex_len / 2;
    if (frm_len > 180) {
        printf("Error: Payload length (%u bytes) exceeds maximum limit (180 bytes).\n", (unsigned)frm_len);
        return 1;
    }

    /* Construct standard LoRaWAN PHY frame (13 overhead bytes + decrypted payload) */
    uint8_t phy_payload[200] = {0};
    static uint16_t s_inject_fcnt = 1000;

    phy_payload[0] = 0x40; /* MHDR: Unconfirmed Data Up */
    phy_payload[1] = (uint8_t)(dev_addr & 0xFF);
    phy_payload[2] = (uint8_t)((dev_addr >> 8) & 0xFF);
    phy_payload[3] = (uint8_t)((dev_addr >> 16) & 0xFF);
    phy_payload[4] = (uint8_t)((dev_addr >> 24) & 0xFF);
    phy_payload[5] = 0x00; /* FCtrl */

    s_inject_fcnt++;
    phy_payload[6] = (uint8_t)(s_inject_fcnt & 0xFF);
    phy_payload[7] = (uint8_t)((s_inject_fcnt >> 8) & 0xFF);
    phy_payload[8] = fport;

    for (size_t i = 0; i < frm_len; i++) {
        char byte_buf[3] = { hex_str[i * 2], hex_str[i * 2 + 1], '\0' };
        phy_payload[9 + i] = (uint8_t)strtoul(byte_buf, NULL, 16);
    }

    /* 4 dummy MIC bytes */
    phy_payload[9 + frm_len + 0] = 0xAA;
    phy_payload[9 + frm_len + 1] = 0xBB;
    phy_payload[9 + frm_len + 2] = 0xCC;
    phy_payload[9 + frm_len + 3] = 0xDD;

    uint8_t phy_len = (uint8_t)(9 + frm_len + 4);

    int ret = rp2040_send_lora_raw_frame(dev_addr, -45, 9, phy_payload, phy_len);
    if (ret > 0) {
        printf("LoRa frame injected to RP2040: DevAddr=0x%08lX, FPort=%u, Payload=%u bytes, FCnt=%u\n",
               (unsigned long)dev_addr, fport, (unsigned)frm_len, s_inject_fcnt);
        return 0;
    } else {
        printf("Error: Failed to transmit UART frame to RP2040 co-processor.\n");
        return 1;
    }
}

static void register_lora_inject(void) {
    const esp_console_cmd_t cmd = {
        .command = "lora_inject",
        .help    = "Inject decrypted LoRa payload into RP2040 decoder cascade",
        .hint    = "<dev_hex> [fport] <hex_payload>",
        .func    = &cmd_lora_inject,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&cmd));
}

/* ── LoRa RF diagnostics ───────────────────────────────────────────────── */

/* Parse a frequency in MHz ("868.3") into Hz; false if not a number */
static bool parse_mhz(const char *txt, uint32_t *out_hz) {
    char *end = NULL;
    double mhz = strtod(txt, &end);
    if (!end || end == txt || *end != '\0' || mhz <= 0.0) return false;
    *out_hz = (uint32_t)(mhz * 1e6 + 0.5);
    return true;
}

static int cmd_lora_rssi(int argc, char **argv) {
    long samples = (argc >= 2) ? strtol(argv[1], NULL, 10) : 20;
    if (samples < 1 || samples > 1000) {
        printf("Usage: lora_rssi [samples 1..1000] (default 20, one per ~10 ms)\n");
        return 1;
    }
    if (!lora_model_request_rssi((uint16_t)samples)) {
        printf("Refused: radio not active or another RF diagnostic is running.\n");
        return 1;
    }
    printf("RSSI measurement started; result in the log (tag lora_rf).\n");
    return 0;
}

static int cmd_lora_scan(int argc, char **argv) {
    uint32_t start_hz, stop_hz;
    if (argc < 4 || !parse_mhz(argv[1], &start_hz) || !parse_mhz(argv[2], &stop_hz)) {
        printf("Usage: lora_scan <start_mhz> <stop_mhz> <step_khz> [samples per step, default 10]\n"
               "       e.g. lora_scan 863 870 25\n");
        return 1;
    }
    long step_khz = strtol(argv[3], NULL, 10);
    long samples = (argc >= 5) ? strtol(argv[4], NULL, 10) : 10;
    if (step_khz < 5 || samples < 1 || samples > 100) {
        printf("step_khz >= 5, samples 1..100\n");
        return 1;
    }
    if (!lora_model_request_scan(start_hz, stop_hz, (uint32_t)step_khz * 1000U, (uint16_t)samples)) {
        printf("Refused: radio not active, another RF diagnostic is running, range outside %lu..%lu MHz "
               "or more than %d steps.\n",
               (unsigned long)(LORA_DIAG_FREQ_MIN_HZ / 1000000UL), (unsigned long)(LORA_DIAG_FREQ_MAX_HZ / 1000000UL),
               LORA_DIAG_SCAN_MAX_STEPS);
        return 1;
    }
    printf("Scan started (no transmissions meanwhile); results in the log (tag lora_rf).\n");
    return 0;
}

static int cmd_lora_freq(int argc, char **argv) {
    uint32_t hz = 0;
    if (argc < 2 || (strcmp(argv[1], "off") != 0 && !parse_mhz(argv[1], &hz))) {
        printf("Usage: lora_freq <mhz>|off   receive on another frequency until 'off' or a config reload;\n"
               "       nothing is transmitted meanwhile (P2P retransmits are dropped)\n");
        return 1;
    }
    if (!lora_model_request_freq_override(hz)) {
        printf("Refused: radio not active, RF diagnostic running or frequency outside %lu..%lu MHz.\n",
               (unsigned long)(LORA_DIAG_FREQ_MIN_HZ / 1000000UL), (unsigned long)(LORA_DIAG_FREQ_MAX_HZ / 1000000UL));
        return 1;
    }
    printf(hz ? "RX frequency override requested.\n" : "Back to the configured frequency requested.\n");
    return 0;
}

static void register_lora_rf_diag(void) {
    const esp_console_cmd_t rssi_cmd = {
        .command = "lora_rssi",
        .help    = "Measure the RSSI on the current RX channel (min/avg/max in the log)",
        .hint    = "[samples]",
        .func    = &cmd_lora_rssi,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&rssi_cmd));
    const esp_console_cmd_t scan_cmd = {
        .command = "lora_scan",
        .help    = "Step the receiver over a frequency range and log the RSSI per step",
        .hint    = "<start_mhz> <stop_mhz> <step_khz> [samples]",
        .func    = &cmd_lora_scan,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&scan_cmd));
    const esp_console_cmd_t freq_cmd = {
        .command = "lora_freq",
        .help    = "Temporarily receive on another frequency (TX suppressed), 'off' = configured channel",
        .hint    = "<mhz>|off",
        .func    = &cmd_lora_freq,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&freq_cmd));
}

/* ── LoRaWAN downlinks ──────────────────────────────────────────────────── */

/* Hex string ("FF28FF", optional "0x") into bytes; false on odd length, bad digit or overflow */
static bool parse_hex_bytes(const char *txt, uint8_t *out, size_t max, size_t *len) {
    if (txt[0] == '0' && (txt[1] == 'x' || txt[1] == 'X')) txt += 2;
    size_t n = strlen(txt);
    if (n % 2 != 0 || n / 2 > max) return false;
    for (size_t i = 0; i < n / 2; i++) {
        if (!isxdigit((unsigned char)txt[2 * i]) || !isxdigit((unsigned char)txt[2 * i + 1])) return false;
        char b[3] = { txt[2 * i], txt[2 * i + 1], '\0' };
        out[i] = (uint8_t)strtoul(b, NULL, 16);
    }
    *len = n / 2;
    return true;
}

static bool parse_long(const char *txt, long min, long max, long *out) {
    char *end = NULL;
    long v = strtol(txt, &end, 0);
    if (!end || end == txt || *end != '\0' || v < min || v > max) return false;
    *out = v;
    return true;
}

static void lora_dl_usage(void) {
    printf("Usage:\n"
           "  lora_dl <device> <fport|-> <hex|-> [options]   queue a downlink; sent in RX1 of the next direct uplink\n"
           "  lora_dl status                                 log all downlink jobs\n"
           "  lora_dl cancel <device|all>\n"
           "  lora_dl fcntset <device> <counter>             set this node's stored downlink counter (persisted to SD)\n"
           "  <device>: name from the device JSON or DevAddr in hex; fport '-' = decoder profile, hex '-' = empty\n"
           "Options (default: decoder JSON \"downlink\" profile):\n"
           "  confirmed | unconfirmed      confirmed: ACK expected in the next uplink, retried otherwise\n"
           "  noguess                      do not search for the sensor counter after 2 failures\n"
           "  key=app|nwk|none|<32 hex>    FRMPayload key (default: FPort 0 nwk_skey, else app_skey)\n"
           "  fcnt=<n>                     force this FCntDown (default: stored counter + 1; disables the search)\n"
           "  retries=<0..10>  delay=<300..15000 ms>  preamble=<6..64>  power=<-9..22 dBm>\n"
           "  (EU868 868.0-868.6 MHz: max 14 dBm ERP, 1 %% duty cycle)\n"
           "Examples (Milesight EM500, FPort 85):\n"
           "  lora_dl 05975DC9 85 FF28FF confirmed      report status (ACK = sensor heard us)\n"
           "  lora_dl 05975DC9 85 FF035802              report interval 600 s (u16 LE)\n"
           "  lora_dl fcntset 05975DC9 10002            seed the counter after an SD swap / first use\n"
           "Results: [DL] lines in the log (tag lora_dl).\n");
}

static int cmd_lora_dl(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "status") == 0) {
        if (!lora_model_request_downlink_status()) {
            printf("Busy: the previous downlink request is still being taken over, try again.\n");
            return 1;
        }
        printf("Downlink jobs: see the [DL] lines in the log.\n");
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "cancel") == 0) {
        if (argc < 3) {
            lora_dl_usage();
            return 1;
        }
        if (!lora_model_request_downlink_cancel(argv[2])) {
            printf("Busy: the previous downlink request is still being taken over, try again.\n");
            return 1;
        }
        printf("Cancel requested; result in the log.\n");
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "fcntset") == 0) {
        char *end = NULL;
        unsigned long v = (argc >= 4) ? strtoul(argv[3], &end, 0) : 0;
        if (argc < 4 || !end || end == argv[3] || *end != '\0') {
            printf("Usage: lora_dl fcntset <device> <counter>   (set this node's stored downlink counter)\n");
            return 1;
        }
        if (!lora_model_request_downlink_setcounter(argv[2], (uint32_t)v)) {
            printf("Busy: the previous downlink request is still being taken over, try again.\n");
            return 1;
        }
        printf("Counter set requested; result in the log.\n");
        return 0;
    }
    if (argc < 4) {
        lora_dl_usage();
        return 1;
    }

    lora_dl_request_t req;
    lora_model_dl_request_init(&req);
    strlcpy(req.device, argv[1], sizeof(req.device));

    long v;
    if (strcmp(argv[2], "-") != 0) {
        if (!parse_long(argv[2], 0, 255, &v)) {
            printf("Invalid FPort '%s' (0..255 or '-').\n", argv[2]);
            return 1;
        }
        req.fport = (uint8_t)v;
        req.fport_set = true;
    }
    size_t len = 0;
    if (strcmp(argv[3], "-") != 0 && !parse_hex_bytes(argv[3], req.payload, LORA_DL_MAX_PAYLOAD, &len)) {
        printf("Invalid payload '%s' (hex, at most %d bytes).\n", argv[3], LORA_DL_MAX_PAYLOAD);
        return 1;
    }
    req.len = (uint8_t)len;

    for (int i = 4; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "confirmed") == 0) {
            req.confirmed = 1;
        } else if (strcmp(a, "unconfirmed") == 0) {
            req.confirmed = 0;
        } else if (strcmp(a, "noguess") == 0) {
            req.guess = 0;
        } else if (strncmp(a, "key=", 4) == 0) {
            const char *k = a + 4;
            size_t klen = 0;
            if (strcmp(k, "app") == 0) req.key_mode = LORA_DL_KEY_APP;
            else if (strcmp(k, "nwk") == 0) req.key_mode = LORA_DL_KEY_NWK;
            else if (strcmp(k, "none") == 0) req.key_mode = LORA_DL_KEY_NONE;
            else if (parse_hex_bytes(k, req.key, sizeof(req.key), &klen) && klen == sizeof(req.key)) {
                req.key_mode = LORA_DL_KEY_CUSTOM;
            } else {
                printf("Invalid key '%s' (app, nwk, none or 32 hex digits).\n", k);
                return 1;
            }
        } else if (strncmp(a, "fcnt=", 5) == 0) {
            char *end = NULL;
            unsigned long f = strtoul(a + 5, &end, 0);
            if (!end || end == a + 5 || *end != '\0') {
                printf("Invalid fcnt '%s'.\n", a + 5);
                return 1;
            }
            req.fcnt_set = true;
            req.fcnt_down = (uint32_t)f;
        } else if (strncmp(a, "retries=", 8) == 0 && parse_long(a + 8, 0, 10, &v)) {
            req.retries = (int16_t)v;
        } else if (strncmp(a, "delay=", 6) == 0 && parse_long(a + 6, 300, 15000, &v)) {
            req.rx1_delay_ms = (int32_t)v;
        } else if (strncmp(a, "preamble=", 9) == 0 && parse_long(a + 9, 6, 64, &v)) {
            req.preamble = (int16_t)v;
        } else if (strncmp(a, "power=", 6) == 0 && parse_long(a + 6, -9, 22, &v)) {
            req.power_dbm = (int16_t)v;
        } else {
            printf("Invalid option '%s'.\n", a);
            lora_dl_usage();
            return 1;
        }
    }

    if (!lora_model_request_downlink(&req)) {
        printf("Busy: the previous downlink request is still being taken over, try again.\n");
        return 1;
    }
    printf("Downlink requested; result in the log ([DL], tag lora_dl).\n");
    return 0;
}

/* Build a valid P2P mesh v2 RETRANSMIT (real shared key) and feed it into this node's RX path, to
 * test the v2 receive pipeline without a second node. */
static int cmd_lora_p2p_inject(int argc, char **argv) {
    if (argc < 7) {
        printf("Usage: lora_p2p_inject <devaddr_hex> <fcnt32> <fport> <ttl> <fcnt_down> <hex_tlv> [corruptmac]\n"
               "  Builds a v2 RETRANSMIT with the configured p2p_mesh.aes_key (CTR + CMAC) and injects it\n"
               "  into the RX path. ttl=1 stays local; ttl>1 also triggers a real on-air re-retransmit.\n"
               "  'corruptmac' flips the MAC to test rejection.\n"
               "  Example: lora_p2p_inject 05975DC9 24500 85 1 10005 0377730000\n");
        return 1;
    }
    char *end = NULL;
    uint32_t dev_addr = strtoul(argv[1], &end, 16);
    if (!end || *end != '\0') { printf("Invalid devaddr '%s'\n", argv[1]); return 1; }
    uint32_t fcnt32 = strtoul(argv[2], &end, 0);
    if (!end || *end != '\0') { printf("Invalid fcnt32 '%s'\n", argv[2]); return 1; }
    long fport, ttl; unsigned long fcnt_down;
    if (!parse_long(argv[3], 0, 255, &fport)) { printf("Invalid fport '%s'\n", argv[3]); return 1; }
    if (!parse_long(argv[4], 1, 15, &ttl)) { printf("Invalid ttl '%s' (1..15)\n", argv[4]); return 1; }
    fcnt_down = strtoul(argv[5], &end, 0);
    if (!end || *end != '\0') { printf("Invalid fcnt_down '%s'\n", argv[5]); return 1; }
    uint8_t tlv[200]; size_t tlv_len = 0;
    if (!parse_hex_bytes(argv[6], tlv, sizeof(tlv), &tlv_len) || tlv_len == 0) {
        printf("Invalid hex_tlv '%s'\n", argv[6]);
        return 1;
    }
    bool corrupt = (argc >= 8 && strcmp(argv[7], "corruptmac") == 0);
    lora_model_test_inject_retransmit(dev_addr, fcnt32, (uint8_t)fport, (uint8_t)ttl,
                                      (uint32_t)fcnt_down, tlv, tlv_len, corrupt);
    printf("Injected; result in the log (tag lora_model / lora_dl).\n");
    return 0;
}

static void register_lora_p2p_inject(void) {
    const esp_console_cmd_t cmd = {
        .command = "lora_p2p_inject",
        .help    = "Inject a built P2P mesh v2 RETRANSMIT into the RX path (test the v2 receive pipeline)",
        .hint    = "<devaddr> <fcnt32> <fport> <ttl> <fcnt_down> <hex_tlv> [corruptmac]",
        .func    = &cmd_lora_p2p_inject,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&cmd));
}

/* ── lora_rx: dump the local observation tables (known / unknown / neighbours) ────────────────── */

static const char* unk_reason_text(uint8_t r) {
    switch (r) {
        case LORA_UNK_NO_DEVICE:   return "no device (unconfigured DevAddr)";
        case LORA_UNK_MIC_FAIL:    return "MIC fail (wrong nwk_skey)";
        case LORA_UNK_NOT_LORAWAN: return "not LoRaWAN";
        default:                   return "?";
    }
}

static int cmd_lora_rx(int argc, char **argv) {
    uint32_t now = (uint32_t)time(NULL);
    bool all = (argc < 2);
    bool want_known   = all || strcmp(argv[1], "known") == 0;
    bool want_unknown = all || strcmp(argv[1], "unknown") == 0;
    bool want_neigh   = all || strcmp(argv[1], "neighbours") == 0 || strcmp(argv[1], "neighbors") == 0;
    if (!want_known && !want_unknown && !want_neigh) {
        printf("Usage: lora_rx [known|unknown|neighbours]\n");
        return 1;
    }

    if (want_known) {
        size_t n = lora_model_get_device_status_count();
        printf("KNOWN devices (we decode) [%u]:\n", (unsigned)n);
        for (size_t i = 0; i < n; i++) {
            const lora_device_status_t *d = lora_model_get_device_status(i);
            if (!d) continue;
            uint32_t p2p = d->rx_count_p2p;
            uint32_t direct = (d->rx_count >= p2p) ? d->rx_count - p2p : 0;
            long age = d->last_seen_ts ? (long)now - (long)d->last_seen_ts : -1;
            printf("  0x%08lX %-16s rssi %d snr %d  rx %lu (direct %lu / p2p %lu)  state %d  last %lds ago\n",
                   (unsigned long)d->dev_addr, d->name, d->last_rssi, d->last_snr,
                   (unsigned long)d->rx_count, (unsigned long)direct, (unsigned long)p2p, d->state, age);
        }
    }
    if (want_unknown) {
        size_t n = lora_model_get_unknown_count();
        printf("UNKNOWN senders (newest first) [%u]:\n", (unsigned)n);
        for (size_t i = 0; i < n; i++) {
            const lora_unknown_rx_t *u = lora_model_get_unknown(i);
            if (!u) continue;
            long age = u->last_seen_ts ? (long)now - (long)u->last_seen_ts : -1;
            if (u->has_dev_addr) {
                printf("  0x%08lX rssi %d snr %d  x%lu  %s  last %lds ago\n",
                       (unsigned long)u->dev_addr, u->last_rssi, u->last_snr,
                       (unsigned long)u->count, unk_reason_text(u->reason), age);
            } else {
                printf("  (no DevAddr)  rssi %d snr %d  x%lu  %s  last %lds ago\n",
                       u->last_rssi, u->last_snr, (unsigned long)u->count, unk_reason_text(u->reason), age);
            }
        }
    }
    if (want_neigh) {
        uint16_t self = lora_model_own_node_id();
        size_t n = lora_model_get_neighbour_count();
        printf("NEIGHBOURS (node hears sensor) [%u], self=0x%04X:\n", (unsigned)n, self);
        for (size_t i = 0; i < n; i++) {
            const lora_neighbour_t *v = lora_model_get_neighbour(i);
            if (!v) continue;
            long age = v->last_seen_ts ? (long)now - (long)v->last_seen_ts : -1;
            printf("  node 0x%04X%s hears 0x%08lX  rssi %d snr %d  x%lu  last %lds ago\n",
                   v->src_node, (v->src_node == self) ? "(self)" : "", (unsigned long)v->dev_addr,
                   v->last_rssi, v->last_snr, (unsigned long)v->packet_count, age);
        }
    }
    return 0;
}

static void register_lora_rx(void) {
    const esp_console_cmd_t cmd = {
        .command = "lora_rx",
        .help    = "Dump local observation tables: KNOWN (decoded devices), UNKNOWN senders (ring), NEIGHBOURS (who hears which sensor)",
        .hint    = "[known|unknown|neighbours]",
        .func    = &cmd_lora_rx,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&cmd));
}

/* ── lora_p2p_neighbour: inject a v2 NEIGHBOUR beacon into the RX path (standalone test) ───────── */

static int cmd_lora_p2p_neighbour(int argc, char **argv) {
    if (argc < 3) {
        printf("Usage: lora_p2p_neighbour <src_node_hex> <devaddr:rssi:snr> [more...] [corruptmac]\n"
               "  Builds a v2 NEIGHBOUR beacon with the configured p2p_mesh.aes_key (CMAC) and injects it\n"
               "  into the RX path, as if a node 'src_node' announced the sensors it hears.\n"
               "  Example: lora_p2p_neighbour A534 05975DC9:-95:7 01020304:-110:-3\n");
        return 1;
    }
    char *end = NULL;
    uint32_t src = strtoul(argv[1], &end, 16);
    if (!end || *end != '\0' || src > 0xFFFF) { printf("Invalid src_node '%s'\n", argv[1]); return 1; }

    uint8_t entries[20 * 6];
    uint8_t count = 0;
    bool corrupt = false;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "corruptmac") == 0) { corrupt = true; continue; }
        if (count >= 20) { printf("too many entries (max 20)\n"); return 1; }
        char buf[64];
        strncpy(buf, argv[i], sizeof(buf) - 1);
        buf[sizeof(buf) - 1] = '\0';
        char *da_s = strtok(buf, ":");
        char *r_s  = strtok(NULL, ":");
        char *s_s  = strtok(NULL, ":");
        if (!da_s || !r_s || !s_s) { printf("Invalid entry '%s' (want devaddr:rssi:snr)\n", argv[i]); return 1; }
        uint32_t da = strtoul(da_s, &end, 16); if (!end || *end != '\0') { printf("bad devaddr '%s'\n", da_s); return 1; }
        long r = strtol(r_s, &end, 10);        if (!end || *end != '\0') { printf("bad rssi '%s'\n", r_s); return 1; }
        long s = strtol(s_s, &end, 10);        if (!end || *end != '\0') { printf("bad snr '%s'\n", s_s); return 1; }
        int8_t r8 = (r < -128) ? -128 : ((r > 127) ? 127 : (int8_t)r);
        memcpy(&entries[count * 6], &da, 4);
        entries[count * 6 + 4] = (uint8_t)r8;
        entries[count * 6 + 5] = (uint8_t)(int8_t)s;
        count++;
    }
    if (count == 0) { printf("no entries given\n"); return 1; }
    lora_model_test_inject_neighbour((uint16_t)src, entries, count, corrupt);
    printf("Injected NEIGHBOUR beacon; result in the log (tag lora_model).\n");
    return 0;
}

static void register_lora_p2p_neighbour(void) {
    const esp_console_cmd_t cmd = {
        .command = "lora_p2p_neighbour",
        .help    = "Inject a built P2P mesh v2 NEIGHBOUR beacon into the RX path (test the beacon receive + merge)",
        .hint    = "<src_node> <devaddr:rssi:snr> [more...] [corruptmac]",
        .func    = &cmd_lora_p2p_neighbour,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&cmd));
}

/* ── lora_p2p_announce: inject a v2 DL_ANNOUNCE into the RX path (test downlink coordination) ───── */

static int cmd_lora_p2p_announce(int argc, char **argv) {
    if (argc < 5) {
        printf("Usage: lora_p2p_announce <src_node_hex> <devaddr_hex> <prio> <ttl_sec> [corruptmac]\n"
               "  Builds a v2 DL_ANNOUNCE with the configured mesh key and injects it, as if node\n"
               "  'src_node' announced a downlink intent to the sensor. If this node has a pending\n"
               "  downlink to the same sensor, a higher prio (tie: lower src) makes us hold.\n"
               "  Example: lora_p2p_announce B123 05975DC9 200 180\n");
        return 1;
    }
    char *end = NULL;
    uint32_t src = strtoul(argv[1], &end, 16);
    if (!end || *end != '\0' || src > 0xFFFF) { printf("Invalid src_node '%s'\n", argv[1]); return 1; }
    uint32_t dev_addr = strtoul(argv[2], &end, 16);
    if (!end || *end != '\0') { printf("Invalid devaddr '%s'\n", argv[2]); return 1; }
    long prio, ttl;
    if (!parse_long(argv[3], 0, 255, &prio)) { printf("Invalid prio '%s' (0..255)\n", argv[3]); return 1; }
    if (!parse_long(argv[4], 1, 65535, &ttl)) { printf("Invalid ttl_sec '%s'\n", argv[4]); return 1; }
    bool corrupt = (argc >= 6 && strcmp(argv[5], "corruptmac") == 0);
    lora_model_test_inject_announce((uint16_t)src, dev_addr, (uint8_t)prio, (uint16_t)ttl, corrupt);
    printf("Injected DL_ANNOUNCE; result in the log (tag lora_model / lora_dl).\n");
    return 0;
}

static void register_lora_p2p_announce(void) {
    const esp_console_cmd_t cmd = {
        .command = "lora_p2p_announce",
        .help    = "Inject a built P2P mesh v2 DL_ANNOUNCE into the RX path (test downlink coordination / hold)",
        .hint    = "<src_node> <devaddr> <prio> <ttl_sec> [corruptmac]",
        .func    = &cmd_lora_p2p_announce,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&cmd));
}

/* ── lora_p2p_claim: inject a v2 CLAIM into the RX path (test retransmit hold-off) ─────────────── */

static int cmd_lora_p2p_claim(int argc, char **argv) {
    if (argc < 4) {
        printf("Usage: lora_p2p_claim <src_node_hex> <devaddr_hex> <fcnt32> [slot] [corruptmac]\n"
               "  Builds a v2 CLAIM with the configured mesh key and injects it, as if node 'src_node'\n"
               "  claimed the retransmit of (devaddr, fcnt32). If we are coordinating a retransmit of\n"
               "  that exact frame, we hold off.\n"
               "  Example: lora_p2p_claim B123 05975DC9 24500 0\n");
        return 1;
    }
    char *end = NULL;
    uint32_t src = strtoul(argv[1], &end, 16);
    if (!end || *end != '\0' || src > 0xFFFF) { printf("Invalid src_node '%s'\n", argv[1]); return 1; }
    uint32_t dev_addr = strtoul(argv[2], &end, 16);
    if (!end || *end != '\0') { printf("Invalid devaddr '%s'\n", argv[2]); return 1; }
    uint32_t fcnt32 = strtoul(argv[3], &end, 0);
    if (!end || *end != '\0') { printf("Invalid fcnt32 '%s'\n", argv[3]); return 1; }
    long slot = 0;
    if (argc >= 5 && strcmp(argv[4], "corruptmac") != 0 && !parse_long(argv[4], 0, 255, &slot)) {
        printf("Invalid slot '%s'\n", argv[4]); return 1;
    }
    bool corrupt = (argc >= 5 && strcmp(argv[argc - 1], "corruptmac") == 0);
    lora_model_test_inject_claim((uint16_t)src, dev_addr, fcnt32, (uint8_t)slot, corrupt);
    printf("Injected CLAIM; result in the log (tag lora_model).\n");
    return 0;
}

static void register_lora_p2p_claim(void) {
    const esp_console_cmd_t cmd = {
        .command = "lora_p2p_claim",
        .help    = "Inject a built P2P mesh v2 CLAIM into the RX path (test retransmit hold-off)",
        .hint    = "<src_node> <devaddr> <fcnt32> [slot] [corruptmac]",
        .func    = &cmd_lora_p2p_claim,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&cmd));
}

static void register_lora_dl(void) {
    const esp_console_cmd_t cmd = {
        .command = "lora_dl",
        .help    = "Queue a LoRaWAN downlink (sent in RX1 of the next direct uplink), status, cancel",
        .hint    = "<device> <fport|-> <hex|-> [confirmed] [noguess] [key=..] [fcnt=..] [retries=..] [delay=..] [preamble=..] [power=..] | status | cancel <device|all> | fcntset <device> <n>",
        .func    = &cmd_lora_dl,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&cmd));
}

/* ── Console REPL Lifecycle ────────────────────────────────────────────── */

int indicator_cmd_init(void) {
    esp_console_repl_t       *repl        = NULL;
    esp_console_repl_config_t repl_config = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    repl_config.prompt                    = PROMPT_STR "> ";
    repl_config.max_cmdline_length        = 1024;

    esp_event_loop_args_t cmd_event_task_args = {
        .queue_size      = 2,
        .task_name       = "cmd_event_task",
        .task_priority   = uxTaskPriorityGet(NULL),
        .task_stack_size = 4096,
        .task_core_id    = tskNO_AFFINITY,
    };
    ESP_ERROR_CHECK(esp_event_loop_create(&cmd_event_task_args, &cmd_cfg_event_handle));

    /* 1. Register Built-in Console Help */
    ESP_ERROR_CHECK(esp_console_register_help_command());

    /* 2. MQTT status */
    register_mqtt_status();

    /* 3. Telemetry, Chart & Alarm Debug Commands */
    register_telem_inject();
    register_lora_inject();
    register_chart_poll();
    register_alarm_mute();
    register_alarm_ack();
    register_lcd_diag();
    register_lora_rf_diag();
    register_lora_dl();
    register_lora_p2p_inject();
    register_lora_rx();
    register_lora_p2p_neighbour();
    register_lora_p2p_announce();
    register_lora_p2p_claim();

    /* 4. Start UART REPL Driver */
    esp_console_dev_uart_config_t hw_config = ESP_CONSOLE_DEV_UART_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_console_new_repl_uart(&hw_config, &repl_config, &repl));
    ESP_ERROR_CHECK(esp_console_start_repl(repl));
    return ESP_OK;
}