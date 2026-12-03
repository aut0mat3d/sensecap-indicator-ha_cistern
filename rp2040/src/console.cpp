/**
 * @file console.cpp
 * @brief Line commands on the RP2040 USB console (see console.hpp).
 */
#include "console.hpp"
#include "data_storage.hpp"
#include "debug_log.hpp"
#include "indicator_rp2040.hpp"  /* beep_click() for the `beep` console command */
#include <Arduino.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define CONSOLE_LINE_MAX     128
#define CONSOLE_CHARS_PER_POLL 64   /* bounded work per core 1 pass */
#define CONSOLE_MAX_ARGS     7

static char s_line[CONSOLE_LINE_MAX];
static size_t s_len = 0;
static bool s_overflow = false;

static int parse_level(const char* txt) {
    if (!txt || strcasecmp(txt, "raw") == 0) return 0;
    if (strcasecmp(txt, "hour") == 0) return 1;
    if (strcasecmp(txt, "day") == 0) return 2;
    return -1;
}

static void print_help(void) {
    LogSerial.printf("Commands: help | arc_list | arc_dump <key> [raw|hour|day] [hours] [dev|*] | "
                     "arc_range <key> <raw|hour|day> <from_ts> <to_ts> [dev|*] | arc_stop | "
                     "beep [ms]\r\n");
}

static void run_line(char* line) {
    char* argv[CONSOLE_MAX_ARGS];
    int argc = 0;
    for (char* tok = strtok(line, " \t"); tok && argc < CONSOLE_MAX_ARGS; tok = strtok(NULL, " \t")) {
        argv[argc++] = tok;
    }
    if (argc == 0) return;

    if (strcasecmp(argv[0], "help") == 0) {
        print_help();
    } else if (strcasecmp(argv[0], "arc_list") == 0) {
        data_storage_console_list();
    } else if (strcasecmp(argv[0], "arc_stop") == 0) {
        data_storage_dump_stop();
    } else if (strcasecmp(argv[0], "beep") == 0) {
        /* One-shot confirmation beep over ACM0 (same path as PKT_TYPE_CMD_BEEP_ON).
         * Default 120 ms; clamped to 10..2000 ms. Non-blocking: beep_click() only
         * stamps s_click_until_ms, actuated by buzzer_update() on core 0. */
        long ms = (argc >= 2) ? strtol(argv[1], NULL, 10) : 120;
        if (ms < 10) ms = 10;
        if (ms > 2000) ms = 2000;
        beep_click((uint16_t)ms);
        LogSerial.printf("BEEP,%ld\r\n", ms);
    } else if (strcasecmp(argv[0], "arc_dump") == 0 && argc >= 2) {
        int level = parse_level(argc >= 3 ? argv[2] : NULL);
        long hours = (argc >= 4) ? strtol(argv[3], NULL, 10) : 24;
        const char* dev = (argc >= 5) ? argv[4] : "*";
        uint32_t now = (uint32_t)time(NULL);
        if (level < 0 || hours <= 0) {
            LogSerial.printf("ARC,error,usage: arc_dump <key> [raw|hour|day] [hours] [dev|*]\r\n");
        } else if (now < 1700000000UL) {
            LogSerial.printf("ARC,error,time not valid yet\r\n");
        } else {
            uint32_t span = (uint32_t)hours * 3600U;
            uint32_t from = (now > span) ? now - span : 0;
            if (!data_storage_dump_start(dev, argv[1], (uint8_t)level, from, now + 1)) {
                LogSerial.printf("ARC,error,no channel '%s' for '%s' or a dump is running\r\n", argv[1], dev);
            }
        }
    } else if (strcasecmp(argv[0], "arc_range") == 0 && argc >= 5) {
        int level = parse_level(argv[2]);
        uint32_t from = strtoul(argv[3], NULL, 10);
        uint32_t to = strtoul(argv[4], NULL, 10);
        const char* dev = (argc >= 6) ? argv[5] : "*";
        if (level < 0 || to <= from) {
            LogSerial.printf("ARC,error,usage: arc_range <key> <raw|hour|day> <from_ts> <to_ts> [dev|*]\r\n");
        } else if (!data_storage_dump_start(dev, argv[1], (uint8_t)level, from, to)) {
            LogSerial.printf("ARC,error,no channel '%s' for '%s' or a dump is running\r\n", argv[1], dev);
        }
    } else {
        LogSerial.printf("ARC,error,unknown command '%s'\r\n", argv[0]);
        print_help();
    }
}

void console_poll(void) {
    for (int i = 0; i < CONSOLE_CHARS_PER_POLL && Serial.available() > 0; i++) {
        int c = Serial.read();
        if (c < 0) break;
        if (c == '\r' || c == '\n') {
            if (s_overflow) {
                LogSerial.printf("ARC,error,line too long\r\n");
            } else if (s_len > 0) {
                s_line[s_len] = '\0';
                run_line(s_line);
            }
            s_len = 0;
            s_overflow = false;
        } else if (s_len < CONSOLE_LINE_MAX - 1) {
            s_line[s_len++] = (char)c;
        } else {
            s_overflow = true;
        }
    }
    data_storage_dump_step();
}
