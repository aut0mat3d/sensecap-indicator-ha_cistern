/**
 * @file screenshot.c
 * @brief Active-screen capture, streamed over the console as base64 RGB888.
 *
 * @copyright © 2026, SenseCAP Cistern Extension
 */
#include "screenshot.h"

#include "lvgl.h"
#include "esp_lvgl_port.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_crc.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static const char *TAG = "screenshot";

static const char B64_ALPHABET[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/* Raw bytes per console line; a multiple of 3 so a chunk never splits a base64
 * group. 720 raw -> 960 base64 chars per line. */
#define SHOT_CHUNK_RAW 720u

/** Encode up to SHOT_CHUNK_RAW bytes into base64 (with '=' padding on a short
 *  final block). @p out must hold 4*ceil(n/3)+1 bytes. */
static void b64_block(const uint8_t *in, size_t n, char *out)
{
    size_t o = 0;
    size_t i = 0;
    for (; i + 3 <= n; i += 3) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8) | in[i + 2];
        out[o++] = B64_ALPHABET[(v >> 18) & 0x3F];
        out[o++] = B64_ALPHABET[(v >> 12) & 0x3F];
        out[o++] = B64_ALPHABET[(v >> 6) & 0x3F];
        out[o++] = B64_ALPHABET[v & 0x3F];
    }
    size_t rem = n - i; /* 0, 1 or 2 (only possible on the final block) */
    if (rem == 1) {
        uint32_t v = (uint32_t)in[i] << 16;
        out[o++] = B64_ALPHABET[(v >> 18) & 0x3F];
        out[o++] = B64_ALPHABET[(v >> 12) & 0x3F];
        out[o++] = '=';
        out[o++] = '=';
    } else if (rem == 2) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8);
        out[o++] = B64_ALPHABET[(v >> 18) & 0x3F];
        out[o++] = B64_ALPHABET[(v >> 12) & 0x3F];
        out[o++] = B64_ALPHABET[(v >> 6) & 0x3F];
        out[o++] = '=';
    }
    out[o] = '\0';
}

static volatile bool s_shot_busy = false;

/** Worker body: snapshot + base64 stream. Runs in a dedicated task (not the
 *  4 KB console REPL task) so the ~1 KB line buffer and printf have headroom. */
static void screenshot_do(int step)
{
    if (step < 1) {
        step = 1;
    }

    /* Take the snapshot under the LVGL lock, then release it: the snapshot is a
     * standalone buffer, so the (slow) base64 streaming runs lock-free.
     * Builtin pages (settings, LoRa diag, alarms, SD, broker, display, ...) are
     * full-screen opaque modals on lv_layer_top(); the cistern start page is the
     * active screen. Capture whichever is actually showing: if the top layer has
     * a visible child, snapshot it, otherwise snapshot the active screen. */
    if (!lvgl_port_lock(portMAX_DELAY)) {
        ESP_LOGE(TAG, "could not take the LVGL lock");
        return;
    }
    lv_obj_t *target = lv_screen_active();
    lv_obj_t *top = lv_layer_top();
    uint32_t top_children = lv_obj_get_child_count(top);
    for (uint32_t i = 0; i < top_children; i++) {
        if (!lv_obj_has_flag(lv_obj_get_child(top, i), LV_OBJ_FLAG_HIDDEN)) {
            target = top; /* a visible modal covers the screen */
            break;
        }
    }
    lv_draw_buf_t *snap = lv_snapshot_take(target, LV_COLOR_FORMAT_RGB888);
    lvgl_port_unlock();

    if (snap == NULL) {
        ESP_LOGE(TAG, "lv_snapshot_take failed (LV_USE_SNAPSHOT / memory)");
        return;
    }

    const uint32_t src_w  = snap->header.w;
    const uint32_t src_h  = snap->header.h;
    const uint32_t stride = snap->header.stride;

    const uint32_t out_w = (src_w + (uint32_t)step - 1) / (uint32_t)step;
    const uint32_t out_h = (src_h + (uint32_t)step - 1) / (uint32_t)step;
    const size_t   tight = (size_t)out_w * out_h * 3u;

    uint8_t *buf = heap_caps_malloc(tight, MALLOC_CAP_SPIRAM);
    if (buf == NULL) {
        lv_draw_buf_destroy(snap);
        ESP_LOGE(TAG, "out of memory for %u bytes", (unsigned)tight);
        return;
    }

    /* Repack into a tight, optionally decimated RGB888 buffer (drops the row
     * stride padding so the host decoder needs no stride knowledge). */
    size_t o = 0;
    for (uint32_t y = 0; y < src_h; y += (uint32_t)step) {
        const uint8_t *row = snap->data + (size_t)y * stride;
        for (uint32_t x = 0; x < src_w; x += (uint32_t)step) {
            const uint8_t *px = row + (size_t)x * 3u;
            buf[o++] = px[0];
            buf[o++] = px[1];
            buf[o++] = px[2];
        }
    }
    lv_draw_buf_destroy(snap);

    const uint32_t crc = esp_rom_crc32_le(0, buf, tight);

    /* order=BGR: LVGL stores LV_COLOR_FORMAT_RGB888 as blue, green, red in
     * memory; the host decoder swaps to RGB. */
    printf("\nSHOT_BEGIN w=%u h=%u cf=RGB888 order=BGR bytes=%u crc32=%08x\n",
           (unsigned)out_w, (unsigned)out_h, (unsigned)tight, (unsigned)crc);

    char line[(SHOT_CHUNK_RAW / 3u) * 4u + 1u];
    for (size_t i = 0; i < tight; i += SHOT_CHUNK_RAW) {
        size_t n = (tight - i) < SHOT_CHUNK_RAW ? (tight - i) : SHOT_CHUNK_RAW;
        b64_block(buf + i, n, line);
        printf("SHOT:%s\n", line);
    }
    printf("SHOT_END\n\n");

    heap_caps_free(buf);
    ESP_LOGI(TAG, "screenshot dumped: %ux%u (step %d), %u bytes",
             (unsigned)out_w, (unsigned)out_h, step, (unsigned)tight);
    return;
}

static void screenshot_task(void *arg)
{
    screenshot_do((int)(intptr_t)arg);
    s_shot_busy = false;
    vTaskDelete(NULL);
}

int screenshot_dump_console(int step)
{
    if (s_shot_busy) {
        ESP_LOGW(TAG, "a screenshot dump is already running");
        return -1;
    }
    s_shot_busy = true;

    /* Own task (8 KB) so the large line buffer + printf do not overflow the
     * 4 KB console REPL stack, and the long dump never blocks the REPL. */
    BaseType_t ok = xTaskCreate(screenshot_task, "screenshot", 8192,
                                (void *)(intptr_t)(step < 1 ? 1 : step),
                                tskIDLE_PRIORITY + 2, NULL);
    if (ok != pdPASS) {
        s_shot_busy = false;
        ESP_LOGE(TAG, "could not create the screenshot task");
        return -1;
    }
    return 0;
}
