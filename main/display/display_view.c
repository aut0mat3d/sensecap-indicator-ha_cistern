/**
 * @file view_display.c
 * @brief
 * Adjust screen brightness and display time
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "display_model.h"
#include "display_view.h"
#include "lv_port.h"
#include "view_data.h"
#include "i18n/gui_i18n.h"
#include <esp_log.h>
#include "sdkconfig.h"

/* Project font (LibraSans, 20 px) with full Latin-1 + umlauts + €. The project minimum size; set on
 * the modal root so every label inherits it (consistent look, correct umlauts — Montserrat has none). */
LV_FONT_DECLARE(ui_font_font0);

#define _T(key) gui_i18n_get(key)

static lv_obj_t* s_display_modal = NULL;
static lv_obj_t* s_brightness_cfg = NULL;
static lv_obj_t* s_bl_auto_cfg = NULL;        /* day-curve (schedule) on/off switch */
static lv_obj_t* s_sleep_mode_cfg = NULL;

/* ── Day-curve / night-off editor (2b) ─────────────────────────────────────── */
static const char* k_anchor_keys[BL_ANCHOR_COUNT] = {
	"gui.display.morning", "gui.display.noon", "gui.display.evening", "gui.display.night"
};
static struct view_data_bl_ctrl s_bl_edit;    /* working copy the editor widgets reflect */
static lv_obj_t* s_anchor_time_lbl[BL_ANCHOR_COUNT] = {0};
static lv_obj_t* s_anchor_pct[BL_ANCHOR_COUNT] = {0};
static lv_obj_t* s_night_anchor_en = NULL;    /* enable switch for the Night anchor */
static lv_obj_t* s_noff_en = NULL;            /* night-off window enable */
static lv_obj_t* s_noff_from_lbl = NULL;
static lv_obj_t* s_noff_to_lbl = NULL;

/* Roller time-picker overlay (hour + minute), independent of the scrolling body */
static lv_obj_t* s_tp_overlay = NULL;
static lv_obj_t* s_tp_hour = NULL;
static lv_obj_t* s_tp_min = NULL;
static uint16_t* s_tp_target = NULL;          /* min_of_day field being edited */
static lv_obj_t* s_tp_target_lbl = NULL;      /* label to refresh after OK */

static void _bl_edit_push(void);              /* post the working copy to the model */
static lv_obj_t* s_sleep_mode_time_panel = NULL;
static lv_obj_t* s_sleep_mode_time_cfg = NULL;
static lv_obj_t* s_display_keyboard = NULL;

static void _apply_display_cfg_to_widgets(const struct view_data_display* cfg);
static void _ensure_display_modal(void);

static void _sync_sleep_time_panel(void) {
	if(!s_sleep_mode_cfg || !s_sleep_mode_time_panel)
	{
		return;
	}

	if(lv_obj_has_state(s_sleep_mode_cfg, LV_STATE_CHECKED))
	{
		lv_obj_remove_flag(s_sleep_mode_time_panel, LV_OBJ_FLAG_HIDDEN);
	}
	else
	{
		lv_obj_add_flag(s_sleep_mode_time_panel, LV_OBJ_FLAG_HIDDEN);
		if(s_display_keyboard)
		{
			lv_obj_add_flag(s_display_keyboard, LV_OBJ_FLAG_HIDDEN);
		}
	}
}

static void _display_cfg_from_widgets(struct view_data_display* cfg) {
	_display_cfg_get(cfg);

	if(s_brightness_cfg)
	{
		cfg->brightness = (lv_slider_get_value(s_brightness_cfg) + 5) / 10;   /* per-mille -> pct */
	}

	cfg->sleep_mode_en = s_sleep_mode_cfg &&
		lv_obj_has_state(s_sleep_mode_cfg, LV_STATE_CHECKED);

	const char* p_time = s_sleep_mode_time_cfg ?
		lv_textarea_get_text(s_sleep_mode_time_cfg) : NULL;
	cfg->sleep_mode_time_min = (cfg->sleep_mode_en && p_time) ? atoi(p_time) : 0;
}

static void _hide_display_modal(void) {
	if(s_display_keyboard)
	{
		lv_obj_add_flag(s_display_keyboard, LV_OBJ_FLAG_HIDDEN);
	}
	if(s_display_modal)
	{
		lv_obj_add_flag(s_display_modal, LV_OBJ_FLAG_HIDDEN);
	}
}

static void _on_display_close(lv_event_t* e) {
	if(lv_event_get_code(e) != LV_EVENT_CLICKED)
	{
		return;
	}

	display_cfg_apply_event_cb(e);
	_hide_display_modal();
}

static void _on_sleep_mode_changed(lv_event_t* e) {
	if(lv_event_get_code(e) != LV_EVENT_VALUE_CHANGED)
	{
		return;
	}

	_sync_sleep_time_panel();
	display_cfg_apply_event_cb(e);
}

static void _on_sleep_time_clicked(lv_event_t* e) {
	if(lv_event_get_code(e) != LV_EVENT_CLICKED || !s_display_keyboard)
	{
		return;
	}

	lv_obj_remove_flag(s_display_keyboard, LV_OBJ_FLAG_HIDDEN);
}

static void _on_keyboard_done(lv_event_t* e) {
	lv_event_code_t code = lv_event_get_code(e);
	if(code != LV_EVENT_READY && code != LV_EVENT_CANCEL && code != LV_EVENT_DEFOCUSED)
	{
		return;
	}

	if(s_display_keyboard)
	{
		lv_obj_add_flag(s_display_keyboard, LV_OBJ_FLAG_HIDDEN);
	}
	display_cfg_apply_event_cb(e);
}

static void _on_bl_auto_changed(lv_event_t* e) {
	if(lv_event_get_code(e) != LV_EVENT_VALUE_CHANGED || !s_bl_auto_cfg)
	{
		return;
	}
	bool on = lv_obj_has_state(s_bl_auto_cfg, LV_STATE_CHECKED);
	s_bl_edit.mode = on ? BL_MODE_SCHEDULE : BL_MODE_MANUAL;   /* working copy drives the UI */
	_bl_edit_push();
}

/* ── Day-curve / night-off editor helpers ──────────────────────────────────── */

static void _bl_edit_push(void) {
	s_bl_edit.version = BL_CTRL_VERSION;
	esp_event_post_to(view_event_handle, VIEW_EVENT_BASE, VIEW_EVENT_BL_CTRL_APPLY, &s_bl_edit,
					  sizeof(s_bl_edit), portMAX_DELAY);
}

static void _set_time_label(lv_obj_t* lbl, uint16_t m) {
	if(!lbl) return;
	m %= 1440;
	char b[8];
	snprintf(b, sizeof(b), "%02u:%02u", (unsigned)(m / 60), (unsigned)(m % 60));
	lv_label_set_text(lbl, b);
}

static void _on_tp_ok(lv_event_t* e) {
	if(lv_event_get_code(e) != LV_EVENT_CLICKED) return;
	if(s_tp_target)
	{
		uint16_t h  = (uint16_t)lv_roller_get_selected(s_tp_hour);
		uint16_t mi = (uint16_t)(lv_roller_get_selected(s_tp_min) * 5);
		*s_tp_target = (uint16_t)(h * 60 + mi);
		_set_time_label(s_tp_target_lbl, *s_tp_target);
		_bl_edit_push();
	}
	if(s_tp_overlay) lv_obj_add_flag(s_tp_overlay, LV_OBJ_FLAG_HIDDEN);
	s_tp_target = NULL; s_tp_target_lbl = NULL;
}

static void _on_tp_cancel(lv_event_t* e) {
	if(lv_event_get_code(e) != LV_EVENT_CLICKED) return;
	if(s_tp_overlay) lv_obj_add_flag(s_tp_overlay, LV_OBJ_FLAG_HIDDEN);
	s_tp_target = NULL; s_tp_target_lbl = NULL;
}

static void _ensure_tp_overlay(void) {
	if(s_tp_overlay) return;

	s_tp_overlay = lv_obj_create(lv_layer_top());
	lv_obj_set_size(s_tp_overlay, 480, 480);
	lv_obj_set_align(s_tp_overlay, LV_ALIGN_CENTER);
	lv_obj_remove_flag(s_tp_overlay, LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_set_style_bg_color(s_tp_overlay, lv_color_hex(0x101418), LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_set_style_bg_opa(s_tp_overlay, LV_OPA_COVER, LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_set_style_border_width(s_tp_overlay, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_set_style_radius(s_tp_overlay, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_set_style_text_font(s_tp_overlay, &ui_font_font0, LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_add_flag(s_tp_overlay, LV_OBJ_FLAG_HIDDEN);

	lv_obj_t* title = lv_label_create(s_tp_overlay);
	lv_label_set_text(title, _T("gui.display.time"));
	lv_obj_set_style_text_color(title, lv_color_white(), LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 50);

	char hours[24 * 3 + 1] = {0};
	for(int h = 0; h < 24; h++)
	{
		char seg[4];
		snprintf(seg, sizeof(seg), "%02d%s", h, (h < 23) ? "\n" : "");
		strcat(hours, seg);
	}
	char mins[12 * 3 + 1] = {0};
	for(int m = 0; m < 60; m += 5)
	{
		char seg[4];
		snprintf(seg, sizeof(seg), "%02d%s", m, (m < 55) ? "\n" : "");
		strcat(mins, seg);
	}

	s_tp_hour = lv_roller_create(s_tp_overlay);
	lv_roller_set_options(s_tp_hour, hours, LV_ROLLER_MODE_NORMAL);
	lv_roller_set_visible_row_count(s_tp_hour, 4);
	lv_obj_set_width(s_tp_hour, 110);
	lv_obj_align(s_tp_hour, LV_ALIGN_CENTER, -70, -20);

	lv_obj_t* colon = lv_label_create(s_tp_overlay);
	lv_label_set_text(colon, ":");
	lv_obj_set_style_text_color(colon, lv_color_white(), LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_align(colon, LV_ALIGN_CENTER, 0, -20);

	s_tp_min = lv_roller_create(s_tp_overlay);
	lv_roller_set_options(s_tp_min, mins, LV_ROLLER_MODE_NORMAL);
	lv_roller_set_visible_row_count(s_tp_min, 4);
	lv_obj_set_width(s_tp_min, 110);
	lv_obj_align(s_tp_min, LV_ALIGN_CENTER, 70, -20);

	lv_obj_t* ok = lv_button_create(s_tp_overlay);
	lv_obj_set_size(ok, 120, 50);
	lv_obj_align(ok, LV_ALIGN_BOTTOM_MID, 70, -40);
	lv_obj_add_event_cb(ok, _on_tp_ok, LV_EVENT_CLICKED, NULL);
	lv_obj_t* okl = lv_label_create(ok);
	lv_label_set_text(okl, _T("common.ok"));
	lv_obj_center(okl);

	lv_obj_t* cancel = lv_button_create(s_tp_overlay);
	lv_obj_set_size(cancel, 120, 50);
	lv_obj_align(cancel, LV_ALIGN_BOTTOM_MID, -70, -40);
	lv_obj_set_style_bg_color(cancel, lv_color_hex(0x444a50), LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_add_event_cb(cancel, _on_tp_cancel, LV_EVENT_CLICKED, NULL);
	lv_obj_t* cl = lv_label_create(cancel);
	lv_label_set_text(cl, _T("common.cancel"));
	lv_obj_center(cl);
}

static void _tp_open(uint16_t* target, lv_obj_t* lbl) {
	_ensure_tp_overlay();
	s_tp_target = target;
	s_tp_target_lbl = lbl;
	uint16_t m = (*target) % 1440;
	lv_roller_set_selected(s_tp_hour, m / 60, LV_ANIM_OFF);
	lv_roller_set_selected(s_tp_min, (m % 60) / 5, LV_ANIM_OFF);
	lv_obj_remove_flag(s_tp_overlay, LV_OBJ_FLAG_HIDDEN);
	lv_obj_move_foreground(s_tp_overlay);
}

static void _on_anchor_pct_changed(lv_event_t* e) {
	if(lv_event_get_code(e) != LV_EVENT_VALUE_CHANGED) return;
	lv_obj_t* s = lv_event_get_target_obj(e);
	int i = (int)(intptr_t)lv_obj_get_user_data(s);
	if(i < 0 || i >= BL_ANCHOR_COUNT) return;
	int v = lv_slider_get_value(s);
	s_bl_edit.anchor[i].pct = (uint8_t)(v < 1 ? 1 : (v > 100 ? 100 : v));
	_bl_edit_push();
}

static void _on_anchor_time_clicked(lv_event_t* e) {
	if(lv_event_get_code(e) != LV_EVENT_CLICKED) return;
	lv_obj_t* b = lv_event_get_target_obj(e);
	int i = (int)(intptr_t)lv_obj_get_user_data(b);
	if(i < 0 || i >= BL_ANCHOR_COUNT) return;
	_tp_open(&s_bl_edit.anchor[i].min_of_day, s_anchor_time_lbl[i]);
}

static void _on_night_anchor_en_changed(lv_event_t* e) {
	if(lv_event_get_code(e) != LV_EVENT_VALUE_CHANGED || !s_night_anchor_en) return;
	s_bl_edit.anchor[3].enabled = lv_obj_has_state(s_night_anchor_en, LV_STATE_CHECKED);
	_bl_edit_push();
}

static void _on_noff_en_changed(lv_event_t* e) {
	if(lv_event_get_code(e) != LV_EVENT_VALUE_CHANGED || !s_noff_en) return;
	s_bl_edit.night_off_enabled = lv_obj_has_state(s_noff_en, LV_STATE_CHECKED);
	_bl_edit_push();
}

static void _on_noff_from_clicked(lv_event_t* e) {
	if(lv_event_get_code(e) != LV_EVENT_CLICKED) return;
	_tp_open(&s_bl_edit.night_off_from, s_noff_from_lbl);
}

static void _on_noff_to_clicked(lv_event_t* e) {
	if(lv_event_get_code(e) != LV_EVENT_CLICKED) return;
	_tp_open(&s_bl_edit.night_off_to, s_noff_to_lbl);
}

/* A tappable "HH:MM" time field button; returns the inner label (for later refresh). */
static lv_obj_t* _make_time_field(lv_obj_t* parent, int16_t x, int16_t y, lv_event_cb_t cb,
                                  void* user_data) {
	lv_obj_t* b = lv_button_create(parent);
	lv_obj_set_size(b, 78, 36);
	lv_obj_set_pos(b, x, y);
	lv_obj_set_style_bg_color(b, lv_color_hex(0x2a3036), LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_set_style_radius(b, 6, LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_set_user_data(b, user_data);
	lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
	lv_obj_t* l = lv_label_create(b);
	lv_label_set_text(l, "--:--");
	lv_obj_set_style_text_color(l, lv_color_hex(0xe7ecef), LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_center(l);
	return l;
}

/* Build the day-curve anchor rows and the night-off panel as one flex item in the scrolling body. */
static void _build_curve_editor(lv_obj_t* parent) {
	lv_obj_t* cont = lv_obj_create(parent);
	lv_obj_set_size(cont, 440, 372);
	lv_obj_remove_flag(cont, LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_set_style_bg_opa(cont, LV_OPA_TRANSP, LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_set_style_border_width(cont, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_set_style_pad_all(cont, 0, LV_PART_MAIN | LV_STATE_DEFAULT);

	lv_obj_t* sect = lv_label_create(cont);
	lv_label_set_text(sect, _T("gui.display.curve"));
	lv_obj_set_style_text_color(sect, lv_color_white(), LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_set_pos(sect, 0, 0);

	lv_obj_t* hint = lv_label_create(cont);
	lv_label_set_text(hint, _T("gui.display.night_hint"));
	lv_obj_set_style_text_color(hint, lv_color_hex(0x9E9E9E), LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_set_width(hint, 430);
	lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
	lv_obj_set_pos(hint, 0, 22);

	for(int i = 0; i < BL_ANCHOR_COUNT; i++)
	{
		int16_t ry = (int16_t)(68 + i * 46);
		lv_obj_t* panel = lv_obj_create(cont);
		lv_obj_set_size(panel, 440, 42);
		lv_obj_set_pos(panel, 0, ry);
		lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
		lv_obj_set_style_pad_all(panel, 4, LV_PART_MAIN | LV_STATE_DEFAULT);

		lv_obj_t* name = lv_label_create(panel);
		lv_label_set_text(name, _T(k_anchor_keys[i]));
		lv_obj_align(name, LV_ALIGN_LEFT_MID, 0, 0);

		s_anchor_time_lbl[i] = _make_time_field(panel, 72, 0, _on_anchor_time_clicked,
												(void*)(intptr_t)i);

		s_anchor_pct[i] = lv_slider_create(panel);
		lv_slider_set_range(s_anchor_pct[i], 1, 100);
		lv_obj_set_size(s_anchor_pct[i], (i == 3) ? 120 : 165, 8);
		lv_obj_align(s_anchor_pct[i], LV_ALIGN_RIGHT_MID, (i == 3) ? -46 : 0, 0);
		lv_obj_set_style_bg_color(s_anchor_pct[i], lv_color_hex(0x363636), LV_PART_MAIN | LV_STATE_DEFAULT);
		lv_obj_set_style_bg_color(s_anchor_pct[i], lv_color_hex(0x529D53), LV_PART_INDICATOR | LV_STATE_DEFAULT);
		lv_obj_set_user_data(s_anchor_pct[i], (void*)(intptr_t)i);
		lv_obj_add_event_cb(s_anchor_pct[i], _on_anchor_pct_changed, LV_EVENT_VALUE_CHANGED, NULL);

		if(i == 3)   /* Night anchor: optional on/off switch at the far right (see hint above) */
		{
			s_night_anchor_en = lv_switch_create(panel);
			lv_obj_set_size(s_night_anchor_en, 40, 20);
			lv_obj_align(s_night_anchor_en, LV_ALIGN_RIGHT_MID, 0, 0);
			lv_obj_set_style_bg_color(s_night_anchor_en, lv_color_hex(0x529D53), LV_PART_INDICATOR | LV_STATE_CHECKED);
			lv_obj_add_event_cb(s_night_anchor_en, _on_night_anchor_en_changed, LV_EVENT_VALUE_CHANGED, NULL);
		}
	}

	/* Night-off window */
	int16_t ny = (int16_t)(68 + BL_ANCHOR_COUNT * 46 + 8);
	lv_obj_t* nsect = lv_label_create(cont);
	lv_label_set_text(nsect, _T("gui.display.night_off"));
	lv_obj_set_style_text_color(nsect, lv_color_white(), LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_set_pos(nsect, 0, ny);

	lv_obj_t* npanel = lv_obj_create(cont);
	lv_obj_set_size(npanel, 440, 50);
	lv_obj_set_pos(npanel, 0, (int16_t)(ny + 26));
	lv_obj_remove_flag(npanel, LV_OBJ_FLAG_SCROLLABLE);

	s_noff_en = lv_switch_create(npanel);
	lv_obj_set_size(s_noff_en, 44, 22);
	lv_obj_align(s_noff_en, LV_ALIGN_LEFT_MID, 0, 0);
	lv_obj_set_style_bg_color(s_noff_en, lv_color_hex(0x529D53), LV_PART_INDICATOR | LV_STATE_CHECKED);
	lv_obj_add_event_cb(s_noff_en, _on_noff_en_changed, LV_EVENT_VALUE_CHANGED, NULL);

	lv_obj_t* vlbl = lv_label_create(npanel);
	lv_label_set_text(vlbl, _T("gui.display.from"));
	lv_obj_align(vlbl, LV_ALIGN_LEFT_MID, 60, 0);
	s_noff_from_lbl = _make_time_field(npanel, 95, 4, _on_noff_from_clicked, NULL);

	lv_obj_t* tlbl = lv_label_create(npanel);
	lv_label_set_text(tlbl, _T("gui.display.to"));
	lv_obj_align(tlbl, LV_ALIGN_LEFT_MID, 190, 0);
	s_noff_to_lbl = _make_time_field(npanel, 220, 4, _on_noff_to_clicked, NULL);
}

/* Push the working copy into the editor widgets (labels, sliders, switches). */
static void _refresh_curve_editor(void) {
	for(int i = 0; i < BL_ANCHOR_COUNT; i++)
	{
		if(s_anchor_time_lbl[i]) _set_time_label(s_anchor_time_lbl[i], s_bl_edit.anchor[i].min_of_day);
		if(s_anchor_pct[i])      lv_slider_set_value(s_anchor_pct[i], s_bl_edit.anchor[i].pct, LV_ANIM_OFF);
	}
	if(s_night_anchor_en)
	{
		if(s_bl_edit.anchor[3].enabled) lv_obj_add_state(s_night_anchor_en, LV_STATE_CHECKED);
		else                            lv_obj_remove_state(s_night_anchor_en, LV_STATE_CHECKED);
	}
	if(s_noff_en)
	{
		if(s_bl_edit.night_off_enabled) lv_obj_add_state(s_noff_en, LV_STATE_CHECKED);
		else                            lv_obj_remove_state(s_noff_en, LV_STATE_CHECKED);
	}
	_set_time_label(s_noff_from_lbl, s_bl_edit.night_off_from);
	_set_time_label(s_noff_to_lbl, s_bl_edit.night_off_to);
}

static void _ensure_display_modal(void) {
	if(s_display_modal)
	{
		return;
	}

	s_display_modal = lv_obj_create(lv_layer_top());
	lv_obj_set_size(s_display_modal, CONFIG_LCD_EVB_SCREEN_WIDTH, CONFIG_LCD_EVB_SCREEN_HEIGHT);
	lv_obj_set_align(s_display_modal, LV_ALIGN_CENTER);
	lv_obj_add_flag(s_display_modal, LV_OBJ_FLAG_CLICKABLE);
	/* Modal itself stays fixed; a separate body below the header scrolls (so Back is always visible) */
	lv_obj_remove_flag(s_display_modal, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_GESTURE_BUBBLE);
	lv_obj_set_style_bg_color(s_display_modal, lv_color_hex(0x101418),
							  LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_set_style_bg_opa(s_display_modal, LV_OPA_COVER,
							LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_set_style_border_width(s_display_modal, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_set_style_radius(s_display_modal, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_set_style_pad_all(s_display_modal, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
	/* Project font for the whole page (inherited by all labels): umlauts + consistent size */
	lv_obj_set_style_text_font(s_display_modal, &ui_font_font0, LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_add_flag(s_display_modal, LV_OBJ_FLAG_HIDDEN);

	lv_obj_t* header = lv_obj_create(s_display_modal);
	lv_obj_set_size(header, 480, 85);
	lv_obj_set_align(header, LV_ALIGN_TOP_MID);
	lv_obj_remove_flag(header, LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_set_style_bg_opa(header, LV_OPA_TRANSP,
							LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_set_style_border_opa(header, LV_OPA_TRANSP,
								LV_PART_MAIN | LV_STATE_DEFAULT);

	lv_obj_t* back = lv_button_create(header);
	lv_obj_set_size(back, 100, 50);
	lv_obj_set_pos(back, 10, 17);
	lv_obj_set_style_bg_opa(back, LV_OPA_TRANSP,
							  LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_set_style_bg_color(back, lv_color_hex(0x2a3036),
							  LV_PART_MAIN | LV_STATE_PRESSED);
	lv_obj_set_style_bg_opa(back, LV_OPA_40,
							LV_PART_MAIN | LV_STATE_PRESSED);
	lv_obj_set_style_border_width(back, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_set_style_radius(back, 10, LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_set_style_pad_all(back, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_set_style_shadow_width(back, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_add_event_cb(back, _on_display_close, LV_EVENT_CLICKED, NULL);
	lv_obj_t* back_label = lv_label_create(back);
	char back_txt[32];
	snprintf(back_txt, sizeof(back_txt), LV_SYMBOL_LEFT " %s", _T("common.back"));
	lv_label_set_text(back_label, back_txt);
	lv_obj_set_style_text_color(back_label, lv_color_hex(0xe7ecef),
								LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_center(back_label);

	lv_obj_t* title = lv_label_create(header);
	lv_label_set_text(title, _T("gui.display.title"));
	lv_obj_set_style_text_color(title, lv_color_white(),
								LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_set_align(title, LV_ALIGN_BOTTOM_MID);

	/* Scrolling body below the fixed header: holds all settings panels so Back stays visible */
	lv_obj_t* body = lv_obj_create(s_display_modal);
	lv_obj_set_pos(body, 0, 85);
	lv_obj_set_size(body, 480, 480 - 85);
	lv_obj_remove_flag(body, LV_OBJ_FLAG_GESTURE_BUBBLE);
	lv_obj_set_style_bg_opa(body, LV_OPA_TRANSP, LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_set_style_border_width(body, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_set_style_pad_all(body, 8, LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_set_style_pad_row(body, 12, LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_scroll_dir(body, LV_DIR_VER);

	lv_obj_t* brightness_panel = lv_obj_create(body);
	lv_obj_set_size(brightness_panel, 440, 100);
	lv_obj_remove_flag(brightness_panel, LV_OBJ_FLAG_SCROLLABLE);

	lv_obj_t* brightness_title = lv_label_create(brightness_panel);
	lv_label_set_text(brightness_title, _T("gui.display.brightness"));
	lv_obj_set_align(brightness_title, LV_ALIGN_TOP_LEFT);

	s_brightness_cfg = lv_slider_create(brightness_panel);
	lv_slider_set_range(s_brightness_cfg, 10, 1000);   /* per-mille: fine 0.1% steps (1..100%) */
	lv_obj_set_size(s_brightness_cfg, 250, 10);
	lv_obj_set_align(s_brightness_cfg, LV_ALIGN_CENTER);
	lv_obj_set_y(s_brightness_cfg, 10);
	lv_obj_set_style_bg_color(s_brightness_cfg, lv_color_hex(0x363636),
							  LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_set_style_bg_color(s_brightness_cfg, lv_color_hex(0x529D53),
							  LV_PART_INDICATOR | LV_STATE_DEFAULT);
	lv_obj_set_style_bg_color(s_brightness_cfg, lv_color_white(),
							  LV_PART_KNOB | LV_STATE_DEFAULT);
	lv_obj_add_event_cb(s_brightness_cfg, brighness_cfg_event_cb,
						LV_EVENT_VALUE_CHANGED, NULL);

	lv_obj_t* low_label = lv_label_create(brightness_panel);
	lv_label_set_text(low_label, "-");
	lv_obj_set_align(low_label, LV_ALIGN_LEFT_MID);
	lv_obj_set_y(low_label, 10);

	lv_obj_t* high_label = lv_label_create(brightness_panel);
	lv_label_set_text(high_label, "+");
	lv_obj_set_align(high_label, LV_ALIGN_RIGHT_MID);
	lv_obj_set_y(high_label, 10);

	/* Day-curve (schedule) switch: when on, the brightness follows the time-of-day curve */
	lv_obj_t* auto_label = lv_label_create(brightness_panel);
	lv_label_set_text(auto_label, _T("gui.display.auto"));
	lv_obj_set_align(auto_label, LV_ALIGN_TOP_RIGHT);
	lv_obj_set_pos(auto_label, -50, 0);

	s_bl_auto_cfg = lv_switch_create(brightness_panel);
	lv_obj_set_size(s_bl_auto_cfg, 44, 22);
	lv_obj_set_align(s_bl_auto_cfg, LV_ALIGN_TOP_RIGHT);
	lv_obj_set_style_bg_color(s_bl_auto_cfg, lv_color_hex(0x363636), LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_set_style_bg_color(s_bl_auto_cfg, lv_color_hex(0x529D53), LV_PART_INDICATOR | LV_STATE_CHECKED);
	lv_obj_add_event_cb(s_bl_auto_cfg, _on_bl_auto_changed, LV_EVENT_VALUE_CHANGED, NULL);

	lv_obj_t* sleep_panel = lv_obj_create(body);
	lv_obj_set_size(sleep_panel, 440, 50);
	lv_obj_remove_flag(sleep_panel, LV_OBJ_FLAG_SCROLLABLE);

	lv_obj_t* sleep_title = lv_label_create(sleep_panel);
	lv_label_set_text(sleep_title, _T("gui.display.sleep"));
	lv_obj_set_align(sleep_title, LV_ALIGN_LEFT_MID);

	s_sleep_mode_cfg = lv_switch_create(sleep_panel);
	lv_obj_set_size(s_sleep_mode_cfg, 50, 25);
	lv_obj_set_align(s_sleep_mode_cfg, LV_ALIGN_RIGHT_MID);
	lv_obj_set_style_bg_color(s_sleep_mode_cfg, lv_color_hex(0x363636),
							  LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_set_style_bg_color(s_sleep_mode_cfg, lv_color_hex(0x529D53),
							  LV_PART_INDICATOR | LV_STATE_CHECKED);
	lv_obj_add_event_cb(s_sleep_mode_cfg, _on_sleep_mode_changed,
						LV_EVENT_VALUE_CHANGED, NULL);

	s_sleep_mode_time_panel = lv_obj_create(body);
	lv_obj_set_size(s_sleep_mode_time_panel, 440, 50);
	lv_obj_remove_flag(s_sleep_mode_time_panel, LV_OBJ_FLAG_SCROLLABLE);

	lv_obj_t* after_label = lv_label_create(s_sleep_mode_time_panel);
	lv_label_set_text(after_label, _T("gui.display.after"));
	lv_obj_set_align(after_label, LV_ALIGN_LEFT_MID);

	s_sleep_mode_time_cfg = lv_textarea_create(s_sleep_mode_time_panel);
	lv_obj_set_size(s_sleep_mode_time_cfg, 80, 40);
	lv_obj_set_align(s_sleep_mode_time_cfg, LV_ALIGN_RIGHT_MID);
	lv_obj_set_x(s_sleep_mode_time_cfg, -50);
	lv_textarea_set_accepted_chars(s_sleep_mode_time_cfg, "0123456789");
	lv_textarea_set_max_length(s_sleep_mode_time_cfg, 4);
	lv_textarea_set_placeholder_text(s_sleep_mode_time_cfg, "1");
	lv_textarea_set_one_line(s_sleep_mode_time_cfg, true);
	lv_obj_set_style_bg_color(s_sleep_mode_time_cfg, lv_color_hex(0x6F6F6F),
							  LV_PART_MAIN | LV_STATE_DEFAULT);
	lv_obj_add_event_cb(s_sleep_mode_time_cfg, _on_sleep_time_clicked,
						LV_EVENT_CLICKED, NULL);
	lv_obj_add_event_cb(s_sleep_mode_time_cfg, _on_keyboard_done,
						LV_EVENT_DEFOCUSED, NULL);

	lv_obj_t* min_label = lv_label_create(s_sleep_mode_time_panel);
	lv_label_set_text(min_label, _T("gui.display.min"));
	lv_obj_set_align(min_label, LV_ALIGN_RIGHT_MID);

	/* Day-curve anchor editor + night-off window, as the last flex item in the scrolling body */
	_build_curve_editor(body);

	s_display_keyboard = lv_keyboard_create(s_display_modal);
	lv_keyboard_set_mode(s_display_keyboard, LV_KEYBOARD_MODE_NUMBER);
	lv_keyboard_set_textarea(s_display_keyboard, s_sleep_mode_time_cfg);
	lv_obj_set_size(s_display_keyboard, 480, 240);
	lv_obj_set_align(s_display_keyboard, LV_ALIGN_BOTTOM_MID);
	lv_obj_add_flag(s_display_keyboard, LV_OBJ_FLAG_HIDDEN);
	lv_obj_add_event_cb(s_display_keyboard, _on_keyboard_done,
						LV_EVENT_READY, NULL);
	lv_obj_add_event_cb(s_display_keyboard, _on_keyboard_done,
						LV_EVENT_CANCEL, NULL);

	struct view_data_display cfg;
	_display_cfg_get(&cfg);
	_apply_display_cfg_to_widgets(&cfg);
}

static void _apply_display_cfg_to_widgets(const struct view_data_display* cfg) {
	if(!cfg || !s_display_modal)
	{
		return;
	}

	/* Snapshot the current brightness-control config: the editor widgets and the Auto switch all
	 * reflect and modify this working copy (single source of truth for the UI). */
	display_bl_ctrl_get(&s_bl_edit);

	if(s_brightness_cfg)
	{
		/* In Auto mode the slider reflects the live curve value (where we currently are), so the
		 * bar matches the screen and a nudge learns from the right starting point. */
		int shown = (s_bl_edit.mode == BL_MODE_SCHEDULE) ? display_bl_current_target() : cfg->brightness;
		lv_slider_set_value(s_brightness_cfg, shown * 10, LV_ANIM_OFF);   /* pct -> per-mille */
	}

	if(s_sleep_mode_cfg)
	{
		if(cfg->sleep_mode_en)
		{
			lv_obj_add_state(s_sleep_mode_cfg, LV_STATE_CHECKED);
		}
		else
		{
			lv_obj_remove_state(s_sleep_mode_cfg, LV_STATE_CHECKED);
		}
	}

	if(s_sleep_mode_time_cfg)
	{
		char str[16] = {0};
		snprintf(str, sizeof(str), "%d", cfg->sleep_mode_time_min);
		lv_textarea_set_text(s_sleep_mode_time_cfg, str);
	}

	if(s_bl_auto_cfg)
	{
		if(s_bl_edit.mode == BL_MODE_SCHEDULE)
		{
			lv_obj_add_state(s_bl_auto_cfg, LV_STATE_CHECKED);
		}
		else
		{
			lv_obj_remove_state(s_bl_auto_cfg, LV_STATE_CHECKED);
		}
	}

	_refresh_curve_editor();   /* anchor times/%, night-anchor enable, night-off window */
	_sync_sleep_time_panel();
}

static void _show_display_modal(void) {
	_ensure_display_modal();
	if(!s_display_modal)
	{
		return;
	}

	struct view_data_display cfg;
	_display_cfg_get(&cfg);
	_apply_display_cfg_to_widgets(&cfg);
	lv_obj_remove_flag(s_display_modal, LV_OBJ_FLAG_HIDDEN);
	lv_obj_move_foreground(s_display_modal);
}

// static void _brighness_cfg_event_cb(lv_event_t * e)
void brighness_cfg_event_cb(lv_event_t* e) // Value changed
{
	lv_obj_t* slider = lv_event_get_target_obj(e);
	int32_t value = lv_slider_get_value(slider);
	esp_event_post_to(view_event_handle, VIEW_EVENT_BASE, VIEW_EVENT_BRIGHTNESS_UPDATE, &value,
					  sizeof(value), portMAX_DELAY);
}

// static void _display_cfg_apply_event_cb(lv_event_t * e)
void display_cfg_apply_event_cb(lv_event_t* e) // defocused the textarea
{
	struct view_data_display cfg;
	memset(&cfg, 0, sizeof(cfg));
	if(!s_brightness_cfg || !s_sleep_mode_cfg || !s_sleep_mode_time_cfg)
	{
		return;
	}
	_display_cfg_from_widgets(&cfg);
	esp_event_post_to(view_event_handle, VIEW_EVENT_BASE, VIEW_EVENT_DISPLAY_CFG_APPLY, &cfg,
					  sizeof(cfg), portMAX_DELAY);
}

void brighness_update_callback(lv_event_t* e) {
	struct view_data_display cfg;
	_display_cfg_get(&cfg);
	_ensure_display_modal();
	_apply_display_cfg_to_widgets(&cfg);
}

static void _view_event_handler(void* handler_args, esp_event_base_t base,
								int32_t id, void* event_data) {
	switch(id)
	{
		case VIEW_EVENT_SCREEN_START:
		{
			if(!event_data)
			{
				break;
			}
			uint8_t screen = *(uint8_t*)event_data;
			if(screen == SCREEN_DISPLAY_MODAL)
			{
				lv_port_sem_take();
				_show_display_modal();
				lv_port_sem_give();
			}
			break;
		}
		case VIEW_EVENT_DISPLAY_CFG:
		{
			if(!event_data)
			{
				break;
			}
			struct view_data_display* cfg = (struct view_data_display*)event_data;
			lv_port_sem_take();
			_ensure_display_modal();
			_apply_display_cfg_to_widgets(cfg);
			lv_port_sem_give();
			break;
		}
		default:
			break;
	}
}

int indicator_display_view_init(void) {
	ESP_ERROR_CHECK(esp_event_handler_instance_register_with(
		view_event_handle, VIEW_EVENT_BASE, VIEW_EVENT_SCREEN_START,
		_view_event_handler, NULL, NULL));

	ESP_ERROR_CHECK(esp_event_handler_instance_register_with(
		view_event_handle, VIEW_EVENT_BASE, VIEW_EVENT_DISPLAY_CFG,
		_view_event_handler, NULL, NULL));

	return 0;
}
