#ifndef DISPLAY_MODEL_H
#define DISPLAY_MODEL_H

#include "view_data.h"

#ifdef __cplusplus
extern "C" {
#endif

struct indicator_display {
	struct view_data_display cfg;
	bool timer_st;
	bool display_st;
};

int indicator_display_init(void);

bool indicator_display_st_get(void);

int indicator_display_on(void);

int indicator_display_off(void);

int indicator_display_sleep_restart(void);

void _display_cfg_get(struct view_data_display* p_data);

/* Current brightness-control config (day curve / mode). Thread-safe snapshot for the UI. */
void display_bl_ctrl_get(struct view_data_bl_ctrl* out);

/* Brightness the display should show right now (curve value in SCHEDULE, else manual). For the UI. */
uint8_t display_bl_current_target(void);

/* Lux/brightness source for SENSOR mode (Phase 3). Reports whether a brightness/lux datapoint is
 * currently available from any source (onboard sensor, LoRaWAN, MQTT). No such source exists in the
 * firmware yet, so this returns false today; the console query and a future PC tool use it to decide
 * whether SENSOR mode is usable, and Phase 3 will fill it in. Out params are optional (may be NULL):
 * out_lux = latest lux value, out_dev_addr = 0 for an onboard source / LoRa DevAddr otherwise,
 * out_age_s = seconds since the last sample. */
bool display_bl_lux_source(float* out_lux, uint32_t* out_dev_addr, uint32_t* out_age_s);

#ifdef __cplusplus
}
#endif

#endif /* DISPLAY_MODEL_H */
