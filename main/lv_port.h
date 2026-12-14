#ifndef LV_PORT_H
#define LV_PORT_H

#include "lvgl.h"

/* Render diagnostics (LV_PORT_RENDER_DIAG, LV_PORT_RENDER_DIAG_PERIOD_MS): frames rendered and
 * render time (avg / max) per period in the log. Passive, no influence on timing. The switches
 * live in util/debug_log.h (included by lv_port.c). */

/** Skip rendering the active screen while an opaque full-screen modal on lv_layer_top() covers it.
 *  LVGL always renders the active screen first and the top layer on top of it, so without this
 *  every frame of a modal also re-rendered the complete page underneath. 0 = disabled */
#ifndef LV_PORT_HIDE_COVERED_SCREEN
#define LV_PORT_HIDE_COVERED_SCREEN    1
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize related work for lvgl.
 *
 */
void lv_port_init(void);

/**
 * @brief Take the semaphore.
 * @note  It should be called before manipulate lvgl gui.
 *
 */
void lv_port_sem_take(void);

/**
 * @brief Give the semaphore.
 * @note  It should be called after manipulate lvgl gui.
 *
 */
void lv_port_sem_give(void);

#ifdef __cplusplus
}
#endif

#endif
