/**
 * @file mesh_neighbours.cpp
 * @brief Bounded mesh NEIGHBOUR archive (see mesh_neighbours.hpp).
 *
 * @copyright © 2026, SenseCAP Cistern Extension
 */

#include "mesh_neighbours.hpp"
#include "littlefs_driver.hpp"
#include "data_storage.hpp"
#include "debug_log.hpp"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static const char* NEIGH_FILE_PATH = "/data/neighbours.csv";
#define NEIGH_PERSIST_MIN_INTERVAL_MS 60000UL  /* at most one snapshot write per minute */

typedef struct {
    uint16_t src_node;
    uint32_t dev_addr;
    int8_t   rssi;
    int8_t   snr;
    uint32_t last_utc;
    uint32_t count;
    bool     valid;
} neigh_entry_t;

static neigh_entry_t g_neigh[MESH_NEIGH_MAX];
static bool          g_dirty = false;
static uint32_t      g_last_persist_ms = 0;

/* Index of the entry to reuse when the table is full: the one with the oldest last_utc. */
static size_t evict_index(void) {
    size_t idx = 0;
    for (size_t i = 1; i < MESH_NEIGH_MAX; i++) {
        if (!g_neigh[i].valid) return i;
        if (g_neigh[i].last_utc < g_neigh[idx].last_utc) idx = i;
    }
    return idx;
}

void mesh_neighbours_record(uint16_t src_node, uint32_t dev_addr, int8_t rssi, int8_t snr, uint32_t utc) {
    for (size_t i = 0; i < MESH_NEIGH_MAX; i++) {
        if (g_neigh[i].valid && g_neigh[i].src_node == src_node && g_neigh[i].dev_addr == dev_addr) {
            g_neigh[i].rssi = rssi;
            g_neigh[i].snr  = snr;
            if (utc) g_neigh[i].last_utc = utc;
            g_neigh[i].count++;
            g_dirty = true;
            return;
        }
    }
    size_t idx = evict_index();
    g_neigh[idx].src_node = src_node;
    g_neigh[idx].dev_addr = dev_addr;
    g_neigh[idx].rssi     = rssi;
    g_neigh[idx].snr      = snr;
    g_neigh[idx].last_utc = utc;
    g_neigh[idx].count    = 1;
    g_neigh[idx].valid    = true;
    g_dirty = true;
}

void mesh_neighbours_tick(uint32_t now_ms) {
    if (!g_dirty) return;
    if (g_last_persist_ms != 0 && (now_ms - g_last_persist_ms) < NEIGH_PERSIST_MIN_INTERVAL_MS) return;
    if (!littlefs_driver_is_mounted() || !data_storage_is_time_valid()) return;

    /* Static line storage: no heap churn, bounded. One header line + up to MESH_NEIGH_MAX entries. */
    static char linebuf[MESH_NEIGH_MAX + 1][56];
    static const char* lines[MESH_NEIGH_MAX + 1];
    size_t n = 0;

    snprintf(linebuf[n], sizeof(linebuf[0]), "# src,devaddr,rssi,snr,last_utc,count\n");
    lines[n] = linebuf[n];
    n++;

    for (size_t i = 0; i < MESH_NEIGH_MAX; i++) {
        if (!g_neigh[i].valid) continue;
        snprintf(linebuf[n], sizeof(linebuf[0]), "%04X,%08lX,%d,%d,%lu,%lu\n",
                 g_neigh[i].src_node, (unsigned long)g_neigh[i].dev_addr,
                 g_neigh[i].rssi, g_neigh[i].snr,
                 (unsigned long)g_neigh[i].last_utc, (unsigned long)g_neigh[i].count);
        lines[n] = linebuf[n];
        n++;
    }

    if (littlefs_driver_rewrite_file(NEIGH_FILE_PATH, lines, n)) {
        g_dirty = false;
        g_last_persist_ms = now_ms;
        DBG_LFS_PRINTF("Persisted %u neighbour entries to %s", (unsigned)(n - 1), NEIGH_FILE_PATH);
    }
}

void mesh_neighbours_load(void) {
    if (!littlefs_driver_is_mounted()) return;
    lfs_file_handle_t f = littlefs_driver_open_read(NEIGH_FILE_PATH);
    if (!f) return;

    char line[80];
    size_t loaded = 0;
    while (loaded < MESH_NEIGH_MAX && littlefs_driver_read_line(f, line, sizeof(line)) > 0) {
        if (line[0] == '#' || line[0] == '\0' || line[0] == '\n') continue;
        unsigned src = 0, da = 0; int rssi = 0, snr = 0; unsigned long ts = 0, cnt = 0;
        if (sscanf(line, "%x,%x,%d,%d,%lu,%lu", &src, &da, &rssi, &snr, &ts, &cnt) == 6) {
            g_neigh[loaded].src_node = (uint16_t)src;
            g_neigh[loaded].dev_addr = (uint32_t)da;
            g_neigh[loaded].rssi     = (int8_t)rssi;
            g_neigh[loaded].snr      = (int8_t)snr;
            g_neigh[loaded].last_utc = (uint32_t)ts;
            g_neigh[loaded].count    = (uint32_t)cnt;
            g_neigh[loaded].valid    = true;
            loaded++;
        }
    }
    littlefs_driver_close(f);
    if (loaded) LogSerial.printf("RP2040: Loaded %u mesh neighbour entries from %s\r\n",
                                 (unsigned)loaded, NEIGH_FILE_PATH);
}
