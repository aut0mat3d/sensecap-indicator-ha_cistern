/**
 * @file broker_view.h
 * @brief MQTT broker settings modal (edits /config/mqtt.json via the GUI, with LAN broker discovery).
 *
 * @copyright © 2026, SenseCAP Cistern Extension
 */
#ifndef BROKER_VIEW_H
#define BROKER_VIEW_H

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Register the broker modal's view-event handler (handles SCREEN_BROKER_MODAL).
 *        Call once at start-up, like indicator_display_view_init().
 * @return 0 on success.
 */
int broker_view_init(void);

/**
 * @brief Open the broker modal and auto-scroll its body ~24 s (render-performance self-test;
 *        read the resulting [RENDER] window for the scroll frame rate). Debug/diagnostics only.
 */
void broker_view_scrolltest(void);

#ifdef __cplusplus
}
#endif

#endif /* BROKER_VIEW_H */
