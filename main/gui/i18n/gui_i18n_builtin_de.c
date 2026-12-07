/**
 * @file gui_i18n_builtin_de.c
 * @brief Flash-resident German dictionary.
 *
 * @copyright © 2026, SenseCAP Cistern Extension
 */

#include "gui_i18n.h"

const i18n_entry_t g_i18n_builtin_de[] = {
    /* Common UI Actions */
    {"common.back",         "Zurück"},
    {"common.cancel",       "Abbrechen"},
    {"common.save",         "Speichern"},
    {"common.delete",       "Löschen"},
    {"common.ok",           "OK"},
    {"common.close",        "Schließen"},
    {"common.quit",         "Quittieren"},
    {"common.mute",         "Stumm"},
    {"common.settings",     "Einstellungen"},
    {"common.refresh",      "Aktualisieren"},

    /* Status & Qualities */
    {"status.ok",           "Normal"},
    {"status.warning",      "Warnung"},
    {"status.danger",       "Gefahr"},
    {"status.info",         "Info"},
    {"status.incoming",     "Eingehend"},
    {"status.going",        "Gehend"},
    {"status.muted",        "Stumm"},
    {"status.retriggered",  "Wiederausgelöst"},
    {"status.acknowledged", "Quittiert"},
    {"status.estimated",    "Geschätzt"},
    {"status.offline",      "Offline"},

    /* horiz_bargraph Y-Achsen-Skalierungsmodi (Footer-Anzeige) */
    {"gui.bar_mode.lin",    "Linear"},
    {"gui.bar_mode.ds",     "Dynamisch"},
    {"gui.bar_mode.foc",    "Fokus"},

    /* Display-Einstellungsseite */
    {"gui.display.title",      "Display"},
    {"gui.display.brightness", "Helligkeit"},
    {"gui.display.sleep",      "Ruhemodus"},
    {"gui.display.after",      "Nach"},
    {"gui.display.min",        "Min"},
    {"gui.display.auto",       "Auto"},
    {"gui.display.curve",      "Tageskurve (Auto)"},
    {"gui.display.night_hint", "Nacht-Schalter: nachts dimmen (optional)"},
    {"gui.display.night_off",  "Nacht-Aus (Display aus im Zeitfenster)"},
    {"gui.display.from",       "von"},
    {"gui.display.to",         "bis"},
    {"gui.display.time",       "Uhrzeit"},
    {"gui.display.morning",    "Morgen"},
    {"gui.display.noon",       "Mittag"},
    {"gui.display.evening",    "Abend"},
    {"gui.display.night",      "Nacht"},

    /* MQTT-Broker-Einstellungsseite */
    {"broker.title",       "MQTT Broker"},
    {"broker.enabled",     "Aktiv"},
    {"broker.tls",         "TLS (mqtts)"},
    {"broker.host",        "Host"},
    {"broker.port",        "Port"},
    {"broker.search",      "LAN durchsuchen"},
    {"broker.user",        "Benutzer"},
    {"broker.pass",        "Passwort"},
    {"broker.client_id",   "Client-ID"},
    {"broker.node_name",   "Node-Name"},
    {"broker.base_topic",  "Basis-Topic"},
    {"broker.discovery",   "HA-Discovery"},
    {"broker.disc_prefix", "Discovery-Präfix"},
    {"broker.retain",      "Zustände behalten"},
    {"broker.local_iv",    "Intervall lokal (s)"},
    {"broker.keepalive",   "Keepalive (s)"},
    {"broker.ca_file",     "CA-Datei"},
    {"broker.no_results",  "Keine Broker gefunden"},

    /* Generic Telemetry Keys */
    {"telemetry.level",     "Füllstand:"},
    {"telemetry.rate",      "Änderungsrate:"},
    {"telemetry.updated",   "Aktualisierung:"},
    {"telemetry.volume",    "Volumen:"},
    {"telemetry.depth",     "Tiefe:"},
    {"telemetry.flow",      "Durchfluss:"},
    {"telemetry.flowrate",  "Durchfluss:"},
    {"telemetry.temp",      "Temperatur:"},
    {"telemetry.humidity",  "Feuchtigkeit:"},
    {"telemetry.battery",   "Batterie:"},
    {"telemetry.pressure",  "Druck:"},

    /* Alarm View & Table Headers */
    {"alarm.title",         "Alarme"},
    {"alarm.no_alarms",     "Keine Alarme vorhanden"},
    {"alarm.hdr_type",      "Typ"},
    {"alarm.hdr_time",      "Zeit"},
    {"alarm.hdr_content",   "Inhalt"},
    {"alarm.hdr_state",     "Status"},
    {"alarm.filter_all",    "Alle"},
    {"alarm.grouped",       "Gruppiert"},
    {"alarm.ungrouped",     "Ungruppiert"},

    /* Alarm Configuration & Collapsible List */
    {"alarm_cfg.title",         "Alarmeinstellungen"},
    {"alarm_cfg.save_exit",     "<< Speichern"},
    {"alarm_cfg.exit_no_save",  "Abbrechen"},
    {"alarm_cfg.revert",        "Reset"},
    {"alarm_cfg.prop_val",      "Schwellwert:"},
    {"alarm_cfg.prop_hyst",     "Hysterese:"},
    {"alarm_cfg.prop_damp",     "Dämpfung:"},
    {"alarm_cfg.prop_prio",     "Priorität:"},
    {"alarm_cfg.prop_buzz",     "Summer-Modus:"},
    {"alarm_cfg.cycles",        "Zyklen"},
    {"alarm_cfg.intermittent",  "Intermittierend"},
    {"alarm_cfg.continuous",    "Dauerton"},
    {"alarm_cfg.off",           "Aus"},

    /* Channel / Key Names */
    {"channel.depth",           "Füllstand"},
    {"channel.flowrate",        "Durchfluss"},
    {"channel.volume",          "Volumen"},
    {"channel.level_gain",      "Änderungsrate"},

    /* Threshold Rule Titles */
    {"threshold.alarm_low",     "Trockenlaufschutz"},
    {"threshold.alarm_frate",   "Max. Durchfluss"},
    
    /* State Short Abbreviations */
    {"state_abbr.incoming",     "Eing."},
    {"state_abbr.going",        "Gehd."},
    {"state_abbr.muted",        "Stum."},
    {"state_abbr.retriggered",  "Retr."},
    {"state_abbr.acknowledged", "Quit."},

    /* Time units for Mute Button */
    {"common.unit_h",       "h"},
    {"common.unit_m",       "min"},
    {"common.reset",        "Reset"},

    /* Settings View */
    {"settings.wifi",       "WLAN"},
    {"settings.display",    "Display"},
    {"settings.sdcard",     "SD-Karte"},
    {"settings.broker",     "Broker"},
    {"settings.lora_diag",  "LoRa Diag"},
    {"settings.alarms",     "Alarme"},
    {"settings.ip_none",    "IP: nicht verbunden"},

    /* Data point detail page (key_detail_view) and trend graph presets */
    {"status.no_data",      "Keine Daten"},
    {"status.stale",        "Veraltet"},
    {"telemetry.battery_soc", "Batterie:"},
    /* EM500-SWL Diagnose (Decoder-Keys); reset_event-Werttokens werden fuer die Anzeige uebersetzt,
     * MQTT traegt den stabilen englischen Token (normal/reset). */
    {"telemetry.reset_event", "Reset-Ereignis"},
    {"telemetry.reset_event.normal", "Normal"},
    {"telemetry.reset_event.reset", "Neustart"},
    {"telemetry.measuring_rate", "Messrate"},
    {"telemetry.range_min", "Bereich min"},
    {"telemetry.range_max", "Bereich max"},
    {"mqtt.alarm",          "Alarm"},
    {"detail.value",        "Aktueller Wert:"},
    {"detail.updated",      "Letzter Wert:"},
    {"detail.status",       "Status:"},
    {"detail.interval",     "Erwartetes Intervall:"},
    {"detail.device",       "Gerät:"},
    {"trend.24h",           "24 Std"},
    {"trend.7d",            "7 Tage"},
    {"trend.31d",           "31 Tage"},
    {"trend.1m",            "1 Monat"},
    {"trend.max",           "max"},
    {"trend.min",           "min"},

    /* End-of-table sentinel */
    {NULL, NULL}
};