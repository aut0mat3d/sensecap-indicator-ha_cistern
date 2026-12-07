/**
 * @file broker_view.c
 * @brief MQTT broker settings modal: edits every /config/mqtt.json field, writes it back to SD via
 *        the RP2040 (UART 0x4A) and reloads the bridge. Includes a LAN broker search over mDNS.
 *
 * Layout follows display_view.c: fixed header (Back always visible) + scrollable flex body, the
 * project font on the modal root (umlauts + LVGL symbols), one shared keyboard (TEXT/NUMBER).
 *
 * @copyright © 2026, SenseCAP Cistern Extension
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "broker_view.h"
#include "lv_port.h"
#include "view_data.h"
#include "i18n/gui_i18n.h"
#include "mqtt_bridge.h"
#include "cJSON.h"
#include "mdns.h"
#include "esp_netif.h"
#include <esp_log.h>
#include "sdkconfig.h"

LV_FONT_DECLARE(ui_font_font0);
#define _T(key) gui_i18n_get(key)

static const char *TAG = "broker-view";

#define MQTT_CFG_PATH "/config/mqtt.json"

extern int rp2040_read_file_from_sd(const char *path, char *out_buf, size_t max_len, uint32_t timeout_ms);
extern int rp2040_send_mqtt_cfg(const char *json, uint32_t timeout_ms);

static lv_obj_t *s_modal = NULL;
static lv_obj_t *s_body = NULL;
static lv_obj_t *s_kb = NULL;

/* Text/numeric fields (lv_textarea) */
static lv_obj_t *s_host = NULL, *s_port = NULL, *s_user = NULL, *s_pass = NULL;
static lv_obj_t *s_client_id = NULL, *s_node_name = NULL, *s_base_topic = NULL;
static lv_obj_t *s_disc_prefix = NULL, *s_local_iv = NULL, *s_keepalive = NULL, *s_ca_file = NULL;
/* Switches */
static lv_obj_t *s_enabled = NULL, *s_scheme_tls = NULL, *s_discovery = NULL, *s_retain = NULL;

/* mDNS result overlay */
static lv_obj_t *s_mdns_overlay = NULL;
static lv_obj_t *s_mdns_list = NULL;

/* ── Small helpers ──────────────────────────────────────────────────────────── */

static void _kb_event_cb(lv_event_t *e) {
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_READY || code == LV_EVENT_CANCEL || code == LV_EVENT_DEFOCUSED) {
        if (s_kb) lv_obj_add_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
    }
}

/* Clicking a text field binds the shared keyboard to it with the right mode and shows it. */
static void _field_clicked_cb(lv_event_t *e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED || !s_kb) return;
    lv_obj_t *ta = lv_event_get_target_obj(e);
    bool numeric = (bool)(intptr_t)lv_obj_get_user_data(ta);
    lv_keyboard_set_mode(s_kb, numeric ? LV_KEYBOARD_MODE_NUMBER : LV_KEYBOARD_MODE_TEXT_LOWER);
    lv_keyboard_set_textarea(s_kb, ta);
    lv_obj_remove_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_kb);
}

/* Make a row flat: no background fill / radius (expensive to redraw while scrolling), just a thin
 * bottom divider for structure. Keeps the page light so full-viewport scroll redraws stay cheap. */
static void _flatten_row(lv_obj_t *p) {
    lv_obj_remove_flag(p, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_opa(p, LV_OPA_TRANSP, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_radius(p, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(p, 4, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(p, 1, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_side(p, LV_BORDER_SIDE_BOTTOM, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_color(p, lv_color_hex(0x303840), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_opa(p, LV_OPA_70, LV_PART_MAIN | LV_STATE_DEFAULT);
}

/* A labelled text field row in the flex body; returns the textarea. */
static lv_obj_t *_make_field(const char *label_key, bool numeric, bool password, uint16_t maxlen) {
    lv_obj_t *panel = lv_obj_create(s_body);
    lv_obj_set_size(panel, 440, 44);
    _flatten_row(panel);

    lv_obj_t *lbl = lv_label_create(panel);
    lv_label_set_text(lbl, _T(label_key));
    lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 0, 0);

    lv_obj_t *ta = lv_textarea_create(panel);
    lv_textarea_set_one_line(ta, true);
    if (maxlen) lv_textarea_set_max_length(ta, maxlen);
    if (password) lv_textarea_set_password_mode(ta, true);
    lv_obj_set_width(ta, 220);
    lv_obj_align(ta, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_bg_color(ta, lv_color_hex(0x2a3036), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_user_data(ta, (void *)(intptr_t)numeric);
    lv_obj_add_event_cb(ta, _field_clicked_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(ta, _kb_event_cb, LV_EVENT_DEFOCUSED, NULL);
    return ta;
}

/* A labelled switch row; returns the switch. */
static lv_obj_t *_make_switch(const char *label_key) {
    lv_obj_t *panel = lv_obj_create(s_body);
    lv_obj_set_size(panel, 440, 44);
    _flatten_row(panel);

    lv_obj_t *lbl = lv_label_create(panel);
    lv_label_set_text(lbl, _T(label_key));
    lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 0, 0);

    lv_obj_t *sw = lv_switch_create(panel);
    lv_obj_set_size(sw, 50, 25);
    lv_obj_align(sw, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_bg_color(sw, lv_color_hex(0x363636), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(sw, lv_color_hex(0x529D53), LV_PART_INDICATOR | LV_STATE_CHECKED);
    return sw;
}

static void _set_ta(lv_obj_t *ta, const char *s) { if (ta) lv_textarea_set_text(ta, s ? s : ""); }
static const char *_get_ta(lv_obj_t *ta) { return ta ? lv_textarea_get_text(ta) : ""; }
static void _set_sw(lv_obj_t *sw, bool on) {
    if (!sw) return;
    if (on) lv_obj_add_state(sw, LV_STATE_CHECKED); else lv_obj_remove_state(sw, LV_STATE_CHECKED);
}
static bool _get_sw(lv_obj_t *sw) { return sw && lv_obj_has_state(sw, LV_STATE_CHECKED); }

/* ── Load current config into the fields ────────────────────────────────────── */

static void _load_fields(void) {
    char buf[700];
    int len = rp2040_read_file_from_sd(MQTT_CFG_PATH, buf, sizeof(buf), 1500);
    /* Defaults if the file is missing */
    _set_sw(s_enabled, true);
    _set_sw(s_scheme_tls, false);
    _set_ta(s_host, "");
    _set_ta(s_port, "1883");
    _set_ta(s_user, ""); _set_ta(s_pass, ""); _set_ta(s_client_id, "");
    _set_ta(s_node_name, ""); _set_ta(s_base_topic, "sensecap");
    _set_sw(s_discovery, true); _set_ta(s_disc_prefix, "homeassistant");
    _set_sw(s_retain, true);
    _set_ta(s_local_iv, "60"); _set_ta(s_keepalive, "60"); _set_ta(s_ca_file, "");
    if (len <= 0) return;

    cJSON *root = cJSON_ParseWithLength(buf, (size_t)len);
    if (!root) return;

    cJSON *it;
    it = cJSON_GetObjectItem(root, "enabled");       if (cJSON_IsBool(it)) _set_sw(s_enabled, cJSON_IsTrue(it));
    it = cJSON_GetObjectItem(root, "username");       if (cJSON_IsString(it)) _set_ta(s_user, it->valuestring);
    it = cJSON_GetObjectItem(root, "password");       if (cJSON_IsString(it)) _set_ta(s_pass, it->valuestring);
    it = cJSON_GetObjectItem(root, "client_id");      if (cJSON_IsString(it)) _set_ta(s_client_id, it->valuestring);
    it = cJSON_GetObjectItem(root, "node_name");      if (cJSON_IsString(it)) _set_ta(s_node_name, it->valuestring);
    it = cJSON_GetObjectItem(root, "base_topic");     if (cJSON_IsString(it)) _set_ta(s_base_topic, it->valuestring);
    it = cJSON_GetObjectItem(root, "discovery");      if (cJSON_IsBool(it)) _set_sw(s_discovery, cJSON_IsTrue(it));
    it = cJSON_GetObjectItem(root, "discovery_prefix");if (cJSON_IsString(it)) _set_ta(s_disc_prefix, it->valuestring);
    it = cJSON_GetObjectItem(root, "retain_states");  if (cJSON_IsBool(it)) _set_sw(s_retain, cJSON_IsTrue(it));
    it = cJSON_GetObjectItem(root, "ca_file");        if (cJSON_IsString(it)) _set_ta(s_ca_file, it->valuestring);
    it = cJSON_GetObjectItem(root, "local_interval_sec"); if (cJSON_IsNumber(it)) { char n[8]; snprintf(n,sizeof(n),"%d",it->valueint); _set_ta(s_local_iv,n); }
    it = cJSON_GetObjectItem(root, "keepalive_sec");  if (cJSON_IsNumber(it)) { char n[8]; snprintf(n,sizeof(n),"%d",it->valueint); _set_ta(s_keepalive,n); }

    /* Split broker_uri "mqtt(s)://host:port" into scheme / host / port */
    it = cJSON_GetObjectItem(root, "broker_uri");
    if (cJSON_IsString(it) && it->valuestring) {
        const char *u = it->valuestring;
        bool tls = (strncmp(u, "mqtts://", 8) == 0);
        _set_sw(s_scheme_tls, tls);
        const char *rest = strstr(u, "://");
        rest = rest ? rest + 3 : u;
        char host[128] = {0};
        strncpy(host, rest, sizeof(host) - 1);
        char *colon = strrchr(host, ':');
        if (colon) { *colon = '\0'; _set_ta(s_port, colon + 1); }
        _set_ta(s_host, host);
    }
    cJSON_Delete(root);
}

/* ── Save: build mqtt.json, send to RP2040, reload the bridge ───────────────── */

static void _save_fields(void) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "enabled", _get_sw(s_enabled));

    char uri[160];
    int port = atoi(_get_ta(s_port));
    if (port <= 0 || port > 65535) port = _get_sw(s_scheme_tls) ? 8883 : 1883;
    snprintf(uri, sizeof(uri), "%s://%s:%d", _get_sw(s_scheme_tls) ? "mqtts" : "mqtt",
             _get_ta(s_host), port);
    cJSON_AddStringToObject(root, "broker_uri", uri);
    cJSON_AddStringToObject(root, "username", _get_ta(s_user));
    cJSON_AddStringToObject(root, "password", _get_ta(s_pass));
    cJSON_AddStringToObject(root, "client_id", _get_ta(s_client_id));
    cJSON_AddStringToObject(root, "node_name", _get_ta(s_node_name));
    cJSON_AddStringToObject(root, "base_topic", _get_ta(s_base_topic));
    cJSON_AddBoolToObject(root, "discovery", _get_sw(s_discovery));
    cJSON_AddStringToObject(root, "discovery_prefix", _get_ta(s_disc_prefix));
    cJSON_AddBoolToObject(root, "retain_states", _get_sw(s_retain));
    int liv = atoi(_get_ta(s_local_iv)); if (liv < 5) liv = 5; if (liv > 3600) liv = 3600;
    cJSON_AddNumberToObject(root, "local_interval_sec", liv);
    int ka = atoi(_get_ta(s_keepalive)); if (ka < 5) ka = 5; if (ka > 3600) ka = 3600;
    cJSON_AddNumberToObject(root, "keepalive_sec", ka);
    cJSON_AddStringToObject(root, "ca_file", _get_ta(s_ca_file));

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) return;

    int rc = rp2040_send_mqtt_cfg(json, 3000);
    ESP_LOGI(TAG, "mqtt.json write %s (%u bytes)", (rc == 0) ? "OK" : "FAILED", (unsigned)strlen(json));
    free(json);
    if (rc == 0) {
        mqtt_bridge_on_rp2040_cfg_reload();   /* re-read + reconnect only if connection fields changed */
    }
}

/* ── mDNS broker discovery ──────────────────────────────────────────────────── */

static void _mdns_fill_from_result(const char *host, uint16_t port) {
    _set_ta(s_host, host);
    char p[8]; snprintf(p, sizeof(p), "%u", (unsigned)port);
    _set_ta(s_port, p);
    if (s_mdns_overlay) lv_obj_add_flag(s_mdns_overlay, LV_OBJ_FLAG_HIDDEN);
}

typedef struct { char host[64]; uint16_t port; } mdns_pick_t;

static void _mdns_pick_cb(lv_event_t *e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    mdns_pick_t *p = (mdns_pick_t *)lv_event_get_user_data(e);
    if (p) _mdns_fill_from_result(p->host, p->port);
}

static void _mdns_close_cb(lv_event_t *e) {
    if (lv_event_get_code(e) == LV_EVENT_CLICKED && s_mdns_overlay)
        lv_obj_add_flag(s_mdns_overlay, LV_OBJ_FLAG_HIDDEN);
}

/* Free a row's pick struct when its button is deleted (e.g. by lv_obj_clean on a new search). */
static void _mdns_pick_free_cb(lv_event_t *e) {
    void *p = lv_event_get_user_data(e);
    if (p) lv_free(p);
}

static void _ensure_mdns_overlay(void) {
    if (s_mdns_overlay) return;
    s_mdns_overlay = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_mdns_overlay, 480, 480);
    lv_obj_set_align(s_mdns_overlay, LV_ALIGN_CENTER);
    lv_obj_set_style_bg_color(s_mdns_overlay, lv_color_hex(0x101418), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(s_mdns_overlay, LV_OPA_COVER, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_font(s_mdns_overlay, &ui_font_font0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(s_mdns_overlay, 10, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_add_flag(s_mdns_overlay, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *title = lv_label_create(s_mdns_overlay);
    lv_label_set_text(title, _T("broker.search"));
    lv_obj_set_style_text_color(title, lv_color_white(), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 6);

    s_mdns_list = lv_obj_create(s_mdns_overlay);
    lv_obj_set_size(s_mdns_list, 460, 360);
    lv_obj_align(s_mdns_list, LV_ALIGN_TOP_MID, 0, 40);
    lv_obj_set_flex_flow(s_mdns_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_mdns_list, 8, LV_PART_MAIN | LV_STATE_DEFAULT);

    lv_obj_t *close = lv_button_create(s_mdns_overlay);
    lv_obj_set_size(close, 160, 50);
    lv_obj_align(close, LV_ALIGN_BOTTOM_MID, 0, -10);
    lv_obj_add_event_cb(close, _mdns_close_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *cl = lv_label_create(close);
    lv_label_set_text(cl, _T("common.close"));
    lv_obj_center(cl);
}

static void _mdns_add_row(const char *text, const char *host, uint16_t port) {
    mdns_pick_t *pick = (mdns_pick_t *)lv_malloc(sizeof(mdns_pick_t));
    if (!pick) return;
    memset(pick, 0, sizeof(*pick));
    strncpy(pick->host, host, sizeof(pick->host) - 1);
    pick->port = port;
    lv_obj_t *btn = lv_button_create(s_mdns_list);
    lv_obj_set_width(btn, LV_PCT(100));
    lv_obj_add_event_cb(btn, _mdns_pick_cb, LV_EVENT_CLICKED, pick);
    /* free the pick when the button (and overlay list) is deleted */
    lv_obj_add_event_cb(btn, _mdns_pick_free_cb, LV_EVENT_DELETE, pick);
    lv_obj_t *l = lv_label_create(btn);
    lv_label_set_text(l, text);
    lv_obj_center(l);
}

/* Query one mDNS service type and add a row per result. force_port != 0 overrides the advertised
 * port (HA advertises its web-UI port, not the MQTT port, so we offer the common 1883). Returns the
 * number of rows added. */
static int _scan_service(const char *svc, uint16_t force_port, const char *label_prefix) {
    mdns_result_t *results = NULL;
    int n = 0;
    if (mdns_query_ptr(svc, "_tcp", 3000, 20, &results) != ESP_OK) return 0;
    for (mdns_result_t *r = results; r; r = r->next) {
        char host[64] = {0};
        for (mdns_ip_addr_t *a = r->addr; a; a = a->next) {
            if (a->addr.type == ESP_IPADDR_TYPE_V4) {
                snprintf(host, sizeof(host), IPSTR, IP2STR(&a->addr.u_addr.ip4));
                break;
            }
        }
        if (!host[0] && r->hostname) snprintf(host, sizeof(host), "%s.local", r->hostname);
        if (!host[0]) continue;
        uint16_t port = force_port ? force_port : r->port;
        char row[112];
        snprintf(row, sizeof(row), "%s%s  (%s:%u)", label_prefix,
                 r->instance_name ? r->instance_name : "MQTT", host, (unsigned)port);
        _mdns_add_row(row, host, port);
        n++;
    }
    mdns_query_results_free(results);
    return n;
}

static void _on_search_cb(lv_event_t *e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    _ensure_mdns_overlay();
    lv_obj_clean(s_mdns_list);   /* drops old rows (and frees their picks via LV_EVENT_DELETE) */
    lv_obj_remove_flag(s_mdns_overlay, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_mdns_overlay);

    static bool s_mdns_up = false;
    if (!s_mdns_up) { if (mdns_init() == ESP_OK) s_mdns_up = true; }

    int found = 0;
    if (s_mdns_up) {
        found += _scan_service("_mqtt", 0, "");               /* real MQTT brokers (advertised port) */
        found += _scan_service("_home-assistant", 1883, "HA: "); /* HA host as a likely broker, default 1883 */
    }
    if (found == 0) {
        lv_obj_t *l = lv_label_create(s_mdns_list);
        lv_label_set_text(l, _T("broker.no_results"));
        lv_obj_set_style_text_color(l, lv_color_hex(0x9E9E9E), LV_PART_MAIN | LV_STATE_DEFAULT);
    }
    ESP_LOGI(TAG, "mDNS _mqtt._tcp: %d broker(s)", found);
}

/* ── Back / save ────────────────────────────────────────────────────────────── */

static void _on_back_cb(lv_event_t *e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    _save_fields();
    if (s_kb) lv_obj_add_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
    if (s_modal) lv_obj_add_flag(s_modal, LV_OBJ_FLAG_HIDDEN);
}

/* ── Build the modal ────────────────────────────────────────────────────────── */

static void _ensure_modal(void) {
    if (s_modal) return;

    s_modal = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_modal, CONFIG_LCD_EVB_SCREEN_WIDTH, CONFIG_LCD_EVB_SCREEN_HEIGHT);
    lv_obj_set_align(s_modal, LV_ALIGN_CENTER);
    lv_obj_add_flag(s_modal, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_modal, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_set_style_bg_color(s_modal, lv_color_hex(0x101418), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(s_modal, LV_OPA_COVER, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(s_modal, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_radius(s_modal, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(s_modal, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_font(s_modal, &ui_font_font0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_add_flag(s_modal, LV_OBJ_FLAG_HIDDEN);

    /* Fixed header: Back (saves) + title */
    lv_obj_t *header = lv_obj_create(s_modal);
    lv_obj_set_size(header, 480, 85);
    lv_obj_set_align(header, LV_ALIGN_TOP_MID);
    lv_obj_remove_flag(header, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_opa(header, LV_OPA_TRANSP, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_opa(header, LV_OPA_TRANSP, LV_PART_MAIN | LV_STATE_DEFAULT);

    lv_obj_t *back = lv_button_create(header);
    lv_obj_set_size(back, 120, 50);
    lv_obj_set_pos(back, 10, 17);
    lv_obj_set_style_bg_color(back, lv_color_hex(0x2a3036), LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_radius(back, 10, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_add_event_cb(back, _on_back_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *back_label = lv_label_create(back);
    char back_txt[32];
    snprintf(back_txt, sizeof(back_txt), LV_SYMBOL_LEFT " %s", _T("common.back"));
    lv_label_set_text(back_label, back_txt);
    lv_obj_set_style_text_color(back_label, lv_color_hex(0xe7ecef), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_center(back_label);

    lv_obj_t *title = lv_label_create(header);
    lv_label_set_text(title, _T("broker.title"));
    lv_obj_set_style_text_color(title, lv_color_white(), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_align(title, LV_ALIGN_BOTTOM_MID);

    /* Scrollable body */
    s_body = lv_obj_create(s_modal);
    lv_obj_set_pos(s_body, 0, 85);
    lv_obj_set_size(s_body, 480, 480 - 85);
    lv_obj_remove_flag(s_body, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_set_style_bg_opa(s_body, LV_OPA_TRANSP, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(s_body, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(s_body, 8, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_row(s_body, 8, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_flex_flow(s_body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scroll_dir(s_body, LV_DIR_VER);

    s_enabled     = _make_switch("broker.enabled");
    s_scheme_tls  = _make_switch("broker.tls");       /* off = mqtt, on = mqtts */
    s_host        = _make_field("broker.host", false, false, 120);
    s_port        = _make_field("broker.port", true,  false, 5);

    /* Search button */
    lv_obj_t *searchp = lv_obj_create(s_body);
    lv_obj_set_size(searchp, 440, 52);
    _flatten_row(searchp);
    lv_obj_t *search = lv_button_create(searchp);
    lv_obj_set_size(search, 240, 44);
    lv_obj_center(search);
    lv_obj_add_event_cb(search, _on_search_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *sl = lv_label_create(search);
    lv_label_set_text(sl, _T("broker.search"));
    lv_obj_center(sl);

    s_user        = _make_field("broker.user", false, false, 60);
    s_pass        = _make_field("broker.pass", false, true,  60);
    s_client_id   = _make_field("broker.client_id", false, false, 44);
    s_node_name   = _make_field("broker.node_name", false, false, 44);
    s_base_topic  = _make_field("broker.base_topic", false, false, 44);
    s_discovery   = _make_switch("broker.discovery");
    s_disc_prefix = _make_field("broker.disc_prefix", false, false, 44);
    s_retain      = _make_switch("broker.retain");
    s_local_iv    = _make_field("broker.local_iv", true, false, 4);
    s_keepalive   = _make_field("broker.keepalive", true, false, 4);
    s_ca_file     = _make_field("broker.ca_file", false, false, 60);

    /* Shared keyboard (fixed overlay; symbols render in the project font) */
    s_kb = lv_keyboard_create(s_modal);
    lv_obj_set_size(s_kb, 480, 240);
    lv_obj_set_align(s_kb, LV_ALIGN_BOTTOM_MID);
    lv_obj_add_flag(s_kb, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_kb, _kb_event_cb, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(s_kb, _kb_event_cb, LV_EVENT_CANCEL, NULL);
}

static void _show_modal(void) {
    _ensure_modal();
    if (!s_modal) return;
    _load_fields();
    lv_obj_remove_flag(s_modal, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_modal);
}

/* ── Autonomous scroll self-test (for render-perf measurement via [RENDER]) ──── */

static void _scroll_exec(void *obj, int32_t v) {
    lv_obj_scroll_to_y((lv_obj_t *)obj, v, LV_ANIM_OFF);
}

/* Open the modal and animate its body scrolling up/down for ~24 s, so the [RENDER] 30 s window
 * captures the real scroll frame rate without anyone touching the screen. */
void broker_view_scrolltest(void) {
    lv_port_sem_take();
    _ensure_modal();
    _load_fields();
    lv_obj_remove_flag(s_modal, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_modal);

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_body);
    lv_anim_set_exec_cb(&a, _scroll_exec);
    lv_anim_set_values(&a, 0, 500);          /* clamped to the real scroll range */
    lv_anim_set_duration(&a, 1200);
    lv_anim_set_playback_duration(&a, 1200);
    lv_anim_set_repeat_count(&a, 10);        /* ~10 * 2.4 s ≈ 24 s of continuous scrolling */
    lv_anim_start(&a);
    lv_port_sem_give();
    ESP_LOGI(TAG, "scrolltest started (~24s)");
}

static void _view_event_handler(void *handler_args, esp_event_base_t base, int32_t id, void *event_data) {
    if (id == VIEW_EVENT_SCREEN_START && event_data) {
        uint8_t screen = *(uint8_t *)event_data;
        if (screen == SCREEN_BROKER_MODAL) {
            lv_port_sem_take();
            _show_modal();
            lv_port_sem_give();
        }
    }
}

int broker_view_init(void) {
    ESP_ERROR_CHECK(esp_event_handler_instance_register_with(
        view_event_handle, VIEW_EVENT_BASE, VIEW_EVENT_SCREEN_START,
        _view_event_handler, NULL, NULL));
    return 0;
}
