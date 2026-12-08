#include "display_model.h"
#include "esp_log.h"
#include "storage_nvs.h"

#include "freertos/semphr.h"

#include <nvs.h>
#include <string.h>
#include <time.h>
#include <math.h>
#include "driver/ledc.h"
#include "esp_timer.h"

#define DISPLAY_CFG_STORAGE "display"
#define BL_CTRL_STORAGE     "bl_ctrl"
/* Re-evaluate the day curve roughly every 31 s. Deliberately a non-round period (31.019 s) so this
 * periodic task does not phase-align / beat with the other round-number periodics (30 s [RENDER] and
 * [RF] diagnostics, SNTP, ...) and pile up in the same tick. */
#define BL_SCHED_EVAL_US    (31019ULL * 1000ULL)
#define BL_TIME_VALID(t)    ((t) >= 1700000000)    /* epoch sanity: time has been synced */

/* Perceptual backlight curve: the eye sees brightness logarithmically and the LED/PWM adds its own
 * non-linearity, so a linear duty makes the top range feel "dead" and the low range coarse. Mapping
 * pct through a gamma makes the percentage feel linear and the night/low range finely controllable. */
#define BL_DUTY_MAX   8191   /* (1 << LEDC_DUTY_RES) - 1 */
#define BL_GAMMA      2.2f
#define BL_MIN_DUTY   40     /* floor so the lowest level stays faintly lit instead of fully off */

/* Per-mille (1..1000 = 0.1..100%) gives the slider fine, smooth steps; the gamma makes the % feel
 * perceptually linear (fine at the low/night end, no "dead" top). The day curve feeds whole percent. */
static uint32_t _bl_pm_to_duty(int pm) {
	if(pm < 1)    pm = 1;
	if(pm > 1000) pm = 1000;
	float norm = powf((float)pm / 1000.0f, BL_GAMMA);
	uint32_t duty = (uint32_t)(norm * (float)BL_DUTY_MAX + 0.5f);
	if(duty < BL_MIN_DUTY) duty = BL_MIN_DUTY;
	return duty;
}

#define LEDC_TIMER			LEDC_TIMER_0
#define LEDC_MODE			LEDC_LOW_SPEED_MODE
#define LEDC_OUTPUT_IO		(45) // Define the output GPIO
#define LEDC_CHANNEL		LEDC_CHANNEL_0
#define LEDC_DUTY_RES		LEDC_TIMER_13_BIT // Set duty resolution to 13 bits
#define LEDC_FREQUENCY		(5000) // Frequency in Hertz. Set frequency at 5 kHz

static const char* TAG = "display";

static struct indicator_display _g_display_model;
static SemaphoreHandle_t _g_data_mutex;

static esp_timer_handle_t sleep_timer_handle;
static SemaphoreHandle_t _g_timer_mutex;

/* Brightness control (day curve / lux sensor). Guarded by _g_data_mutex. */
static struct view_data_bl_ctrl _g_bl_ctrl;
static esp_timer_handle_t bl_sched_timer_handle;
static volatile bool _g_bl_dirty = false;   /* curve changed by learning; persist from the timer */
static void _bl_ctrl_save(void);

static bool init_done_flag = false;
static void _display_cfg_set(struct view_data_display* p_data) {
	xSemaphoreTake(_g_data_mutex, portMAX_DELAY);
	memcpy(&_g_display_model.cfg, p_data, sizeof(struct view_data_display));
	xSemaphoreGive(_g_data_mutex);
}

void _display_cfg_get(struct view_data_display* p_data) {
	xSemaphoreTake(_g_data_mutex, portMAX_DELAY);
	memcpy(p_data, &_g_display_model.cfg, sizeof(struct view_data_display));
	xSemaphoreGive(_g_data_mutex);
}

static void _timer_st_set(bool st) {
	xSemaphoreTake(_g_data_mutex, portMAX_DELAY);
	_g_display_model.timer_st = st;
	xSemaphoreGive(_g_data_mutex);
}

static bool _timer_st_get(void) {
	xSemaphoreTake(_g_data_mutex, portMAX_DELAY);
	bool flag = _g_display_model.timer_st;
	xSemaphoreGive(_g_data_mutex);
	return flag;
}

static void _display_st_set(bool st) {
	xSemaphoreTake(_g_data_mutex, portMAX_DELAY);
	_g_display_model.display_st = st;
	xSemaphoreGive(_g_data_mutex);
}

static bool _display_st_get(void) {
	xSemaphoreTake(_g_data_mutex, portMAX_DELAY);
	bool st = _g_display_model.display_st;
	xSemaphoreGive(_g_data_mutex);
	return st;
}

static void _display_cfg_print(struct view_data_display* p_data) {
	ESP_LOGI(TAG, "brightnes:%d, sleep_mode:%d, time:%d min", p_data->brightness,
			 p_data->sleep_mode_en, p_data->sleep_mode_time_min);
}

static void _lcd_bl_init(uint8_t brightness) {
	if(brightness > 99)
	{
		brightness = 99;
	}
	else if(brightness < 1)
	{
		brightness = 1;
	}

	ledc_timer_config_t ledc_timer = {.speed_mode = LEDC_MODE,
									  .timer_num = LEDC_TIMER,
									  .duty_resolution = LEDC_DUTY_RES,
									  .freq_hz = LEDC_FREQUENCY, // Set output frequency at 5 kHz
									  .clk_cfg = LEDC_AUTO_CLK};
	ESP_ERROR_CHECK(ledc_timer_config(&ledc_timer));

	ledc_channel_config_t ledc_channel = {.speed_mode = LEDC_MODE,
										  .channel = LEDC_CHANNEL,
										  .timer_sel = LEDC_TIMER,
										  .intr_type = LEDC_INTR_DISABLE,
										  .gpio_num = LEDC_OUTPUT_IO,
										  .duty = _bl_pm_to_duty(brightness * 10), // perceptual (gamma) duty
										  .hpoint = 0};
	ESP_ERROR_CHECK(ledc_channel_config(&ledc_channel));
}

/* Set the backlight from a per-mille level (1..1000) — the fine resolution the slider uses. */
static void _lcd_bl_set_pm(int pm) {
	uint32_t duty = _bl_pm_to_duty(pm);   /* perceptual (gamma) mapping + min floor */
	ESP_ERROR_CHECK(ledc_set_duty(LEDC_MODE, LEDC_CHANNEL, duty));
	ESP_ERROR_CHECK(ledc_update_duty(LEDC_MODE, LEDC_CHANNEL));
}

/* Set the backlight from whole percent (1..100) — used by the day curve and restore paths. */
static void _lcd_bl_set(int brightness) {
	_lcd_bl_set_pm(brightness * 10);
}

static void _lcd_bl_on(void) {
	struct view_data_display cfg;
	_display_cfg_get(&cfg);
	_lcd_bl_set(cfg.brightness);
	_display_st_set(true);
}

static void _lcd_bl_off(void) {
	ESP_ERROR_CHECK(ledc_set_duty(LEDC_MODE, LEDC_CHANNEL, 0));
	ESP_ERROR_CHECK(ledc_update_duty(LEDC_MODE, LEDC_CHANNEL));
	_display_st_set(false);
}

/* ── Brightness control: time-of-day curve (lux sensor comes in Phase 3) ──────── */

static void _bl_ctrl_defaults(struct view_data_bl_ctrl* c) {
	memset(c, 0, sizeof(*c));
	c->version = BL_CTRL_VERSION;
	/* Field-tuned default (2026-12-08): the day curve (Auto/SCHEDULE) is the out-of-the-box
	 * behaviour now; before the clock is synced SCHEDULE falls back to the manual brightness, so a
	 * fresh unit still shows a sane level. Night display-off stays OFF by default (user's choice). */
	c->mode = BL_MODE_SCHEDULE;
	/* Default day curve (local time): Morning, Noon, Evening, Night */
	c->anchor[0].enabled = true; c->anchor[0].min_of_day = 6 * 60;       c->anchor[0].pct = 50;
	c->anchor[1].enabled = true; c->anchor[1].min_of_day = 12 * 60;      c->anchor[1].pct = 50;
	c->anchor[2].enabled = true; c->anchor[2].min_of_day = 19 * 60;      c->anchor[2].pct = 39;
	c->anchor[3].enabled = true; c->anchor[3].min_of_day = 22 * 60 + 30; c->anchor[3].pct = 30;
	/* Phase 3 lux-sensor defaults (reserved) */
	c->lux_min = 10; c->lux_max = 1000;
	c->sensor_bright_min = 10; c->sensor_bright_max = 100;
	c->stale_hours = 6;
	/* Night display-off window: OFF by default (field preset 23:00 -> 05:30 if the user enables it). */
	c->night_off_enabled = false;
	c->night_off_from = 23 * 60;
	c->night_off_to = 5 * 60 + 30;
}

/* Linear interpolation of the day curve at now_min (minute of local day) over the enabled
 * anchors, wrapping across midnight. Returns 1..100, or 0 if no anchor is enabled. */
static uint8_t _bl_curve_pct(const struct view_data_bl_ctrl* c, uint16_t now_min) {
	uint16_t tmin[BL_ANCHOR_COUNT];
	uint8_t  pmin[BL_ANCHOR_COUNT];
	int n = 0;
	for (int i = 0; i < BL_ANCHOR_COUNT; i++) {
		if (!c->anchor[i].enabled) continue;
		uint16_t t = c->anchor[i].min_of_day % 1440;
		uint8_t  p = c->anchor[i].pct ? c->anchor[i].pct : 1;
		int j = n - 1;                         /* insertion sort by time (max 4 entries) */
		while (j >= 0 && tmin[j] > t) { tmin[j + 1] = tmin[j]; pmin[j + 1] = pmin[j]; j--; }
		tmin[j + 1] = t; pmin[j + 1] = p; n++;
	}
	if (n == 0) return 0;
	if (n == 1) return pmin[0];

	for (int i = 0; i < n - 1; i++) {          /* forward segment [tmin[i], tmin[i+1]) */
		if (now_min >= tmin[i] && now_min < tmin[i + 1]) {
			uint16_t span = tmin[i + 1] - tmin[i];
			uint16_t pos  = now_min - tmin[i];
			int val = (int)pmin[i] + ((int)pmin[i + 1] - (int)pmin[i]) * (int)pos / (int)span;
			return (uint8_t)(val < 1 ? 1 : (val > 100 ? 100 : val));
		}
	}
	/* wrap segment: now_min >= last anchor OR now_min < first anchor (across midnight) */
	uint16_t t0 = tmin[n - 1], t1 = tmin[0];
	uint16_t span = (uint16_t)(1440 - t0 + t1);
	uint16_t pos  = (now_min >= t0) ? (uint16_t)(now_min - t0) : (uint16_t)(1440 - t0 + now_min);
	if (span == 0) return pmin[n - 1];
	int val = (int)pmin[n - 1] + ((int)pmin[0] - (int)pmin[n - 1]) * (int)pos / (int)span;
	return (uint8_t)(val < 1 ? 1 : (val > 100 ? 100 : val));
}

/* Apply the day curve to the backlight (only in SCHEDULE mode, display on, valid time). */
static void _bl_schedule_eval(void) {
	struct view_data_bl_ctrl c;
	xSemaphoreTake(_g_data_mutex, portMAX_DELAY);
	memcpy(&c, &_g_bl_ctrl, sizeof(c));
	xSemaphoreGive(_g_data_mutex);

	if (c.mode != BL_MODE_SCHEDULE) return;    /* MANUAL = slider rules; SENSOR = Phase 3 */
	if (!_display_st_get()) return;            /* never fight the sleep-mode power-off */
	time_t now = time(NULL);
	if (!BL_TIME_VALID(now)) return;           /* no synced local time yet */
	struct tm tmv;
	localtime_r(&now, &tmv);
	uint16_t now_min = (uint16_t)(tmv.tm_hour * 60 + tmv.tm_min);
	uint8_t pct = _bl_curve_pct(&c, now_min);
	if (pct == 0) return;                      /* no enabled anchor */
	_lcd_bl_set(pct);
}

/* Collect the enabled anchors into time-sorted order, keeping their original index.
 * Returns the count; out_idx/out_t/out_p are filled for [0..count). */
static int _bl_sorted_anchors(const struct view_data_bl_ctrl* c, int* out_idx,
                              uint16_t* out_t, uint8_t* out_p) {
	int n = 0;
	for(int i = 0; i < BL_ANCHOR_COUNT; i++)
	{
		if(!c->anchor[i].enabled) continue;
		uint16_t t = c->anchor[i].min_of_day % 1440;
		uint8_t  p = c->anchor[i].pct ? c->anchor[i].pct : 1;
		int j = n - 1;
		while(j >= 0 && out_t[j] > t)
		{
			out_t[j + 1] = out_t[j]; out_p[j + 1] = out_p[j]; out_idx[j + 1] = out_idx[j]; j--;
		}
		out_t[j + 1] = t; out_p[j + 1] = p; out_idx[j + 1] = i; n++;
	}
	return n;
}

/* Learn from a manual adjustment in SCHEDULE mode: shift BOTH anchors bounding "now" toward
 * target_pct, weighted by temporal proximity so the nearer anchor moves more, and the curve passes
 * through target_pct at the current time. The weighting degenerates to "only the nearer anchor" at
 * the slot edges and splits the change evenly at the midpoint. Unlike the old "nearer-only" solve
 * (which divided by (1-pos) or pos and therefore blew up / saturated near pos=0.5), the denominator
 * (1-pos)^2 + pos^2 stays in [0.5, 1], so the correction is always bounded and the slider sticks. */
static void _bl_learn_current(uint8_t target_pct) {
	time_t now = time(NULL);
	if(!BL_TIME_VALID(now)) return;
	struct tm tmv;
	localtime_r(&now, &tmv);
	uint16_t now_min = (uint16_t)(tmv.tm_hour * 60 + tmv.tm_min);
	if(target_pct < 1)   target_pct = 1;
	if(target_pct > 100) target_pct = 100;

	xSemaphoreTake(_g_data_mutex, portMAX_DELAY);
	int idx[BL_ANCHOR_COUNT]; uint16_t t[BL_ANCHOR_COUNT]; uint8_t p[BL_ANCHOR_COUNT];
	int n = _bl_sorted_anchors(&_g_bl_ctrl, idx, t, p);
	if(n == 0)
	{
		xSemaphoreGive(_g_data_mutex);
		return;
	}
	if(n == 1)
	{
		_g_bl_ctrl.anchor[idx[0]].pct = target_pct;
		_g_bl_dirty = true;
		xSemaphoreGive(_g_data_mutex);
		return;
	}

	/* Locate the bounding anchors (iA start, iB end) and the position fraction within */
	int iA = idx[n - 1], iB = idx[0];       /* default: wrap segment (last -> first) */
	uint16_t tA = t[n - 1], tB = t[0];
	float pos;
	bool found = false;
	for(int i = 0; i < n - 1; i++)
	{
		if(now_min >= t[i] && now_min < t[i + 1])
		{
			iA = idx[i]; iB = idx[i + 1]; tA = t[i]; tB = t[i + 1];
			pos = (float)(now_min - tA) / (float)(tB - tA);
			found = true;
			break;
		}
	}
	if(!found)
	{
		uint16_t span = (uint16_t)(1440 - tA + tB);
		uint16_t off  = (now_min >= tA) ? (uint16_t)(now_min - tA) : (uint16_t)(1440 - tA + now_min);
		pos = (span > 0) ? (float)off / (float)span : 0.0f;
	}

	float pA = (float)_g_bl_ctrl.anchor[iA].pct;
	float pB = (float)_g_bl_ctrl.anchor[iB].pct;
	/* curve value now = pA*(1-pos) + pB*pos ; distribute the correction D over both anchors,
	 * each weighted by its influence at "now" (A: 1-pos, B: pos). With k = D/((1-pos)^2+pos^2),
	 * dA = (1-pos)*k and dB = pos*k, the new value is exactly target_pct, and the share goes to
	 * whichever anchor is nearer (all to the nearer one at the edges, evenly split in the middle). */
	float cur   = pA * (1.0f - pos) + pB * pos;
	float D     = (float)target_pct - cur;
	float denom = (1.0f - pos) * (1.0f - pos) + pos * pos;   /* in [0.5, 1], never ~0 */
	float k     = (denom > 0.0f) ? D / denom : 0.0f;
	float vA    = pA + (1.0f - pos) * k;
	float vB    = pB + pos * k;
	int   ia    = (int)(vA + (vA >= 0.0f ? 0.5f : -0.5f));
	int   ib    = (int)(vB + (vB >= 0.0f ? 0.5f : -0.5f));
	_g_bl_ctrl.anchor[iA].pct = (uint8_t)(ia < 1 ? 1 : (ia > 100 ? 100 : ia));
	_g_bl_ctrl.anchor[iB].pct = (uint8_t)(ib < 1 ? 1 : (ib > 100 ? 100 : ib));
	_g_bl_dirty = true;
	xSemaphoreGive(_g_data_mutex);
}

/* Brightness the display should show right now: the curve value in SCHEDULE mode (if time is
 * valid), otherwise the manual slider value. Used by the settings UI to reflect the live level. */
uint8_t display_bl_current_target(void) {
	struct view_data_bl_ctrl c;
	xSemaphoreTake(_g_data_mutex, portMAX_DELAY);
	memcpy(&c, &_g_bl_ctrl, sizeof(c));
	xSemaphoreGive(_g_data_mutex);
	if(c.mode == BL_MODE_SCHEDULE)
	{
		time_t now = time(NULL);
		if(BL_TIME_VALID(now))
		{
			struct tm tmv;
			localtime_r(&now, &tmv);
			uint8_t pct = _bl_curve_pct(&c, (uint16_t)(tmv.tm_hour * 60 + tmv.tm_min));
			if(pct) return pct;
		}
	}
	struct view_data_display d;
	_display_cfg_get(&d);
	return (uint8_t)d.brightness;
}

bool display_bl_lux_source(float* out_lux, uint32_t* out_dev_addr, uint32_t* out_age_s) {
	/* Phase 3 hook: no brightness/lux datapoint is produced anywhere yet (the onboard sensor set is
	 * CO2/TVOC/temp/humidity, no ambient-light part; a lux source would be a future external I2C
	 * sensor or a LoRaWAN/MQTT datapoint named "brightness"/unit "lux"). Report "not available" so
	 * the console query and a PC tool see SENSOR mode has no source yet. */
	if(out_lux)      *out_lux = 0.0f;
	if(out_dev_addr) *out_dev_addr = 0;
	if(out_age_s)    *out_age_s = 0;
	return false;
}

/* True while the local clock is inside the configured night display-off window (handles midnight). */
static bool _bl_in_night_window(uint16_t now_min, const struct view_data_bl_ctrl* c) {
	if(!c->night_off_enabled) return false;
	uint16_t f = c->night_off_from % 1440, t = c->night_off_to % 1440;
	if(f == t) return false;                       /* empty window */
	if(f < t)  return (now_min >= f && now_min < t);
	return (now_min >= f || now_min < t);          /* wraps across midnight */
}

static bool _g_night_off_blanked = false;          /* display blanked by the night-off window */

/* Blank the display at the start of the night-off window and restore it when the window ends.
 * Blanks only once per window, so a button click (which wakes via the normal toggle) keeps the
 * display on for the rest of the window. Independent of the inactivity sleep mode. */
static void _bl_night_off_eval(void) {
	struct view_data_bl_ctrl c;
	xSemaphoreTake(_g_data_mutex, portMAX_DELAY);
	memcpy(&c, &_g_bl_ctrl, sizeof(c));
	xSemaphoreGive(_g_data_mutex);

	bool in_win = false;
	time_t now = time(NULL);
	if(BL_TIME_VALID(now))
	{
		struct tm tmv;
		localtime_r(&now, &tmv);
		in_win = _bl_in_night_window((uint16_t)(tmv.tm_hour * 60 + tmv.tm_min), &c);
	}

	if(in_win && !_g_night_off_blanked)
	{
		_g_night_off_blanked = true;
		_lcd_bl_off();                             /* also sets display_st = false */
		bool st = 0;
		esp_event_post_to(view_event_handle, VIEW_EVENT_BASE, VIEW_EVENT_SCREEN_CTRL, &st,
						  sizeof(st), portMAX_DELAY);
		ESP_LOGI(TAG, "night-off window: display off");
	}
	else if(!in_win && _g_night_off_blanked)
	{
		_g_night_off_blanked = false;
		_display_st_set(true);
		if(c.mode == BL_MODE_SCHEDULE)
		{
			_bl_schedule_eval();                   /* curve brightness (display_st is true now) */
		}
		else
		{
			struct view_data_display d;
			_display_cfg_get(&d);
			_lcd_bl_set(d.brightness);
		}
		bool st = 1;
		esp_event_post_to(view_event_handle, VIEW_EVENT_BASE, VIEW_EVENT_SCREEN_CTRL, &st,
						  sizeof(st), portMAX_DELAY);
		ESP_LOGI(TAG, "night-off window end: display on");
	}
}

static void _bl_sched_timer_cb(void* arg) {
	(void)arg;
	if(_g_bl_dirty)          /* persist a learned curve change (debounced to the 30 s tick) */
	{
		_g_bl_dirty = false;
		_bl_ctrl_save();
	}
	_bl_night_off_eval();    /* blank/restore around the night-off window */
	_bl_schedule_eval();     /* day curve (no-op while blanked: display is off) */
}

static void _bl_ctrl_save(void) {
	struct view_data_bl_ctrl c;
	xSemaphoreTake(_g_data_mutex, portMAX_DELAY);
	memcpy(&c, &_g_bl_ctrl, sizeof(c));
	xSemaphoreGive(_g_data_mutex);
	esp_err_t ret = indicator_nvs_write(BL_CTRL_STORAGE, (void*)&c, sizeof(c));
	ESP_LOGI(TAG, "bl_ctrl write %s (mode %u)", (ret == ESP_OK) ? "ok" : "err", c.mode);
}

static void _bl_ctrl_restore(void) {
	struct view_data_bl_ctrl c;
	size_t len = sizeof(c);
	esp_err_t ret = indicator_nvs_read(BL_CTRL_STORAGE, (void*)&c, &len);
	xSemaphoreTake(_g_data_mutex, portMAX_DELAY);
	if (ret == ESP_OK && len == sizeof(c) && c.version == BL_CTRL_VERSION) {
		memcpy(&_g_bl_ctrl, &c, sizeof(c));
	} else {
		_bl_ctrl_defaults(&_g_bl_ctrl);   /* absent or version change -> defaults (MANUAL) */
	}
	xSemaphoreGive(_g_data_mutex);
}

void display_bl_ctrl_get(struct view_data_bl_ctrl* out) {
	if (!out) return;
	xSemaphoreTake(_g_data_mutex, portMAX_DELAY);
	memcpy(out, &_g_bl_ctrl, sizeof(*out));
	xSemaphoreGive(_g_data_mutex);
}

static void _sleep_mode_timer_callback(void* arg) {
	ESP_LOGI(TAG, "sleep mode, lcd bl off");
	_lcd_bl_off();
	_timer_st_set(false);

	bool st = 0;
	st = 0;
	esp_event_post_to(view_event_handle, VIEW_EVENT_BASE, VIEW_EVENT_SCREEN_CTRL, &st, sizeof(st),
					  portMAX_DELAY);
}

static void _timer_stop(void) {
	if(_timer_st_get())
	{
		xSemaphoreTake(_g_timer_mutex, portMAX_DELAY);
		ESP_ERROR_CHECK(esp_timer_stop(sleep_timer_handle));
		xSemaphoreGive(_g_timer_mutex);
		_timer_st_set(false);
	}
}

static void _sleep_mode_restart(bool en, int min) {
	_timer_stop();
	if(!en || min == 0)
	{
		return;
	}
	_timer_st_set(true);
	xSemaphoreTake(_g_timer_mutex, portMAX_DELAY);
	ESP_ERROR_CHECK(esp_timer_start_once(sleep_timer_handle, (uint64_t)min * 60 * 1000000));
	xSemaphoreGive(_g_timer_mutex);
}

static void _sleep_mode_init(bool sleep_mode_en, int sleep_mode_time_min) {
	const esp_timer_create_args_t timer_args = {
		.callback = &_sleep_mode_timer_callback,
		/* argument specified here will be passed to timer callback function */
		.arg = (void*)sleep_timer_handle,
		.name = "sleep mode"};
	ESP_ERROR_CHECK(esp_timer_create(&timer_args, &sleep_timer_handle));

	_timer_st_set(false);
	_sleep_mode_restart(sleep_mode_en, sleep_mode_time_min);
}

static void _display_cfg_save(struct view_data_display* p_data) {
	esp_err_t ret = 0;
	ret = indicator_nvs_write(DISPLAY_CFG_STORAGE, (void*)p_data, sizeof(struct view_data_display));
	if(ret != ESP_OK)
	{
		ESP_LOGI(TAG, "cfg write err:%d", ret);
	}
	else
	{
		ESP_LOGI(TAG, "cfg write successful");
	}
}

static void _display_cfg_restore(void) {
	esp_err_t ret = 0;
	struct view_data_display cfg;

	size_t len = sizeof(cfg);

	ret = indicator_nvs_read(DISPLAY_CFG_STORAGE, (void*)&cfg, &len);
	if(ret == ESP_OK && len == (sizeof(cfg)))
	{
		ESP_LOGI(TAG, "cfg read successful");
		_display_cfg_set(&cfg);
	}
	else
	{
		// err or not find
		if(ret == ESP_ERR_NVS_NOT_FOUND)
		{
			ESP_LOGI(TAG, "cfg not find");
		}
		else
		{
			ESP_LOGI(TAG, "cfg read err:%d", ret);
		}

		cfg.brightness = 50;   /* field-tuned default (2026-12-08); also the pre-time-sync fallback */
		cfg.sleep_mode_en = false;
		cfg.sleep_mode_time_min = 0;
		_display_cfg_set(&cfg);
	}
}

static void _view_event_handler(void* handler_args, esp_event_base_t base, int32_t id,
								 void* event_data) {
	switch(id)
	{
		case VIEW_EVENT_BRIGHTNESS_UPDATE:
		{
			/* Payload is per-mille (1..1000) for fine, smooth control. Storage and the day curve
			 * stay in whole percent. In SCHEDULE mode the slider is a live "set the level for now"
			 * control (learn it into the nearer anchor); in MANUAL mode it is the classic setting. */
			int pm = *(int*)event_data;
			if(pm < 10)   pm = 10;
			if(pm > 1000) pm = 1000;
			uint8_t pct = (uint8_t)((pm + 5) / 10);

			uint8_t mode;
			xSemaphoreTake(_g_data_mutex, portMAX_DELAY);
			mode = _g_bl_ctrl.mode;
			xSemaphoreGive(_g_data_mutex);

			_lcd_bl_set_pm(pm);

			if(mode == BL_MODE_SCHEDULE)
			{
				_bl_learn_current(pct);
			}
			else
			{
				struct view_data_display cfg;
				_display_cfg_get(&cfg);
				cfg.brightness = pct;
				_display_cfg_set(&cfg);
			}
			break;
		}
		case VIEW_EVENT_DISPLAY_CFG_APPLY:
		{
			struct view_data_display* p_cfg = (struct view_data_display*)event_data;
			ESP_LOGI(TAG, "event: VIEW_EVENT_DISPLAY_CFG_APPLY");
			_display_cfg_print(p_cfg);

			_display_cfg_set(p_cfg);
			_display_cfg_save(p_cfg);
			_sleep_mode_restart(p_cfg->sleep_mode_en, p_cfg->sleep_mode_time_min);
			break;
		}
		case VIEW_EVENT_BL_CTRL_APPLY:
		{
			struct view_data_bl_ctrl* p = (struct view_data_bl_ctrl*)event_data;
			if(!p)
			{
				break;
			}
			ESP_LOGI(TAG, "event: VIEW_EVENT_BL_CTRL_APPLY, mode:%u", p->mode);
			xSemaphoreTake(_g_data_mutex, portMAX_DELAY);
			memcpy(&_g_bl_ctrl, p, sizeof(_g_bl_ctrl));
			_g_bl_ctrl.version = BL_CTRL_VERSION;
			xSemaphoreGive(_g_data_mutex);
			_bl_ctrl_save();

			/* Apply right away: curve mode evaluates now; manual mode restores the slider value */
			if(p->mode == BL_MODE_SCHEDULE)
			{
				_bl_schedule_eval();
			}
			else if(p->mode == BL_MODE_MANUAL && _display_st_get())
			{
				struct view_data_display d;
				_display_cfg_get(&d);
				_lcd_bl_set(d.brightness);
			}
			_bl_night_off_eval();   /* re-evaluate the night-off window with the new settings */
			break;
		}

		default:
			break;
	}
}
int indicator_display_init(void) {
	struct view_data_display cfg;
	_g_data_mutex = xSemaphoreCreateMutex();
	_g_timer_mutex = xSemaphoreCreateMutex();

	_display_cfg_restore();
	_bl_ctrl_restore();

	_display_cfg_get(&cfg);

	_lcd_bl_init(cfg.brightness);
	_display_st_set(true);

	_sleep_mode_init(cfg.sleep_mode_en, cfg.sleep_mode_time_min);

	/* Periodic day-curve evaluator (no-op unless mode == SCHEDULE and time is valid) */
	const esp_timer_create_args_t bl_timer_args = {
		.callback = &_bl_sched_timer_cb,
		.arg = NULL,
		.name = "bl curve"};
	ESP_ERROR_CHECK(esp_timer_create(&bl_timer_args, &bl_sched_timer_handle));
	ESP_ERROR_CHECK(esp_timer_start_periodic(bl_sched_timer_handle, BL_SCHED_EVAL_US));
	_bl_night_off_eval();  /* blank now if we boot inside the night-off window */
	_bl_schedule_eval();   /* apply immediately if a curve is active and time is already valid */

	esp_event_post_to(view_event_handle, VIEW_EVENT_BASE, VIEW_EVENT_DISPLAY_CFG, &cfg, sizeof(cfg),
					  portMAX_DELAY);

	ESP_ERROR_CHECK(esp_event_handler_instance_register_with(view_event_handle, VIEW_EVENT_BASE,
															 VIEW_EVENT_BRIGHTNESS_UPDATE,
															 _view_event_handler, NULL, NULL));

	ESP_ERROR_CHECK(esp_event_handler_instance_register_with(view_event_handle, VIEW_EVENT_BASE,
															 VIEW_EVENT_DISPLAY_CFG_APPLY,
															 _view_event_handler, NULL, NULL));

	ESP_ERROR_CHECK(esp_event_handler_instance_register_with(view_event_handle, VIEW_EVENT_BASE,
															 VIEW_EVENT_BL_CTRL_APPLY,
															 _view_event_handler, NULL, NULL));
	init_done_flag = true;
	return 0;
}

int indicator_display_sleep_restart(void) {
	if(!init_done_flag)
	{
		return 0;
	}
	struct view_data_display cfg;
	_display_cfg_get(&cfg);
	_sleep_mode_restart(cfg.sleep_mode_en, cfg.sleep_mode_time_min);
	return 0;
}

bool indicator_display_st_get(void) {
	return _display_st_get();
}

int indicator_display_on(void) {
	_lcd_bl_on();
	indicator_display_sleep_restart();
	return 0;
}

int indicator_display_off(void) {
	_lcd_bl_off();
	_timer_stop();
}
