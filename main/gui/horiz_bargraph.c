/**
 * @file horiz_bargraph.c
 * @brief Horizontal bar/line graph with multi-zone time segmentation (1-4 zones),
 *        10x8 seamless tile grid alignment, and LVGL 9 draw-task interception.
 *        Guarantees zero external outlines and strictly internal border rendering.
 *
 * @copyright © 2026, SenseCAP Cistern Extension
 */

#include "horiz_bargraph.h"
#include "lv_port.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

LV_FONT_DECLARE(ui_font_font0);

#define DEFAULT_BG_COLOR      lv_color_hex(0x282828)
#define DEFAULT_BAR_COLOR     lv_color_hex(0x3498DB)
#define DEFAULT_TEXT_COLOR    lv_color_hex(0x9E9E9E)
#define DEFAULT_BORDER_COLOR  lv_color_hex(0x000000) /* Permanent seamless black bezel */

static inline bool is_color_empty(lv_color_t c) {
    static const lv_color_t zero = {0};
    return memcmp(&c, &zero, sizeof(lv_color_t)) == 0;
}

/* Theme color of an alarm level; alarm_color overrides the danger color if set */
static lv_color_t _level_color(const horiz_bargraph_t *graph, gui_alarm_level_t level) {
    if (level == GUI_ALARM_DANGER && !is_color_empty(graph->alarm_color)) return graph->alarm_color;
    return lv_color_hex(gui_theme_alarm_level_color(level, 0x000000));
}

static void horiz_bargraph_click_handler(lv_event_t *e) {
    lv_obj_t *container = lv_event_get_target_obj(e);
    horiz_bargraph_t *graph = (horiz_bargraph_t *)lv_obj_get_user_data(container);
    if (graph && graph->click_cb) {
        graph->click_cb(e);
    }
}

/**
 * @brief Refreshes the permanent internal bezel color without altering widget dimensions.
 *        Prevents memory buffer shifts, coordinate overflow, and layout recalculations.
 */
static void _horiz_bargraph_refresh_border(horiz_bargraph_t *graph) {
    if (!graph || !graph->container) return;

    /* The bezel follows the alarm level of the newest point */
    gui_alarm_level_t current = (graph->data_count > 0) ? graph->alarm_level[graph->data_count - 1]
                                                        : GUI_ALARM_NONE;
    if (current != GUI_ALARM_NONE) {
        lv_obj_set_style_border_color(graph->container, _level_color(graph, current), LV_PART_MAIN);
    } else {
        /* Idle state: permanent black border */
        lv_obj_set_style_border_color(graph->container, DEFAULT_BORDER_COLOR, LV_PART_MAIN);
    }
}

/**
 * @brief LVGL 9 draw task interception to dynamically color bars based on alarm and quality state.
 */
static void horiz_bargraph_draw_task_cb(lv_event_t *e) {
    lv_draw_task_t *draw_task = lv_event_get_draw_task(e);
    lv_draw_dsc_base_t *base_dsc = (lv_draw_dsc_base_t *)lv_draw_task_get_draw_dsc(draw_task);
    if (!base_dsc || base_dsc->part != LV_PART_ITEMS) return;

    horiz_bargraph_t *graph = (horiz_bargraph_t *)lv_event_get_user_data(e);
    if (!graph) return;

    lv_draw_fill_dsc_t *fill_dsc = lv_draw_task_get_fill_dsc(draw_task);
    if (fill_dsc) {
        uint32_t pt_idx = base_dsc->id2;
        if (pt_idx < HORIZ_BARGRAPH_MAX_POINTS) {
            /* Empty historical slots: 100% transparent (no draw artifact) */
            if (!graph->has_data[pt_idx]) {
                fill_dsc->opa = LV_OPA_TRANSP;
            } else {
                /* 1. State determines color (Alarm vs. Configured Media Color) */
                if (graph->alarm_level[pt_idx] != GUI_ALARM_NONE) {
                    fill_dsc->color = _level_color(graph, graph->alarm_level[pt_idx]);
                } else {
                    fill_dsc->color = graph->bar_color;
                }

                /* 2. Quality determines opacity (Estimated = 50% shading, Real = 100% solid) */
                if (graph->is_estimated[pt_idx]) {
                    fill_dsc->opa = LV_OPA_50;
                } else {
                    fill_dsc->opa = LV_OPA_COVER;
                }

                /* 3. No trustworthy time: dim the whole graph to 50% to signal "substitute values". */
                if (graph->dim_history && fill_dsc->opa > LV_OPA_50) {
                    fill_dsc->opa = LV_OPA_50;
                }
            }
        }
    }
}

/* ── Y-axis scaling (LIN / DS / FOC) ───────────────────────────────────────
 * The configured device range stays in min_value/max_value. LIN renders it 1:1; DS zooms the
 * lv_chart range to the data band (with a lower padding); FOC keeps the lv_chart range at 0..100
 * and pre-warps each value through a piecewise-linear curve so the data band gets the middle 50%
 * of the height (a magnifier). disp_min/disp_max always hold the band shown (for the footer); in
 * FOC they also are the focus-band edges used by the warp.
 * All helpers below assume the LVGL lock is already held by the caller. */

/* FOC height split: data band gets the middle, an empty side donates its 25% share to the band. */
static void _foc_fractions(bool has_bottom, bool has_top, float *fb, float *ff, float *ft) {
    float b = has_bottom ? 0.25f : 0.0f;
    float t = has_top    ? 0.25f : 0.0f;
    *fb = b;
    *ft = t;
    *ff = 1.0f - b - t;
}

/* Map a raw value to the int the lv_chart stores: raw in LIN/DS (the range zooms), warped in FOC. */
static int32_t _chart_val(const horiz_bargraph_t *graph, float raw) {
    if (graph->scale_mode != HORIZ_BARGRAPH_SCALE_FOC) {
        return (int32_t)(raw + 0.5f);
    }
    float full_min = graph->min_value;
    float full_max = graph->max_value;
    if (full_max <= full_min) full_max = full_min + 1.0f;
    float lo = graph->disp_min, hi = graph->disp_max;
    if (hi <= lo) hi = lo + 1.0f;
    bool has_bottom = (lo > full_min + 0.01f);
    bool has_top    = (hi < full_max - 0.01f);
    float fb, ff, ft;
    _foc_fractions(has_bottom, has_top, &fb, &ff, &ft);

    float w;
    if (raw <= lo) {
        w = has_bottom ? fb * 100.0f * ((raw - full_min) / (lo - full_min)) : 0.0f;
    } else if (raw <= hi) {
        w = fb * 100.0f + ff * 100.0f * ((raw - lo) / (hi - lo));
    } else {
        w = (fb + ff) * 100.0f + (has_top ? ft * 100.0f * ((raw - hi) / (full_max - hi)) : 0.0f);
    }
    if (w < 0.0f) w = 0.0f;
    if (w > 100.0f) w = 100.0f;
    return (int32_t)(w + 0.5f);
}

/* Re-push every stored value into the chart through the current scaling. */
static void _reapply_values(horiz_bargraph_t *graph) {
    for (uint8_t i = 0; i < graph->data_count; i++) {
        int32_t v = graph->has_data[i] ? _chart_val(graph, graph->data[i]) : 0;
        lv_chart_set_value_by_id(graph->chart, graph->series, i, v);
    }
}

static void _hide_focus_lines(horiz_bargraph_t *graph) {
    for (uint8_t k = 0; k < 2; k++) {
        if (graph->focus_line[k]) lv_obj_add_flag(graph->focus_line[k], LV_OBJ_FLAG_HIDDEN);
    }
}

/* FOC only: two thin lines marking where the magnified data band begins and ends. */
static void _position_focus_lines(horiz_bargraph_t *graph, float lo, float hi,
                                  float full_min, float full_max) {
    bool has_bottom = (lo > full_min + 0.01f);
    bool has_top    = (hi < full_max - 0.01f);
    float fb, ff, ft;
    _foc_fractions(has_bottom, has_top, &fb, &ff, &ft);
    float fracs[2] = { fb, fb + ff };   /* cumulative fraction (from bottom) of each band edge */

    int16_t cx = (int16_t)lv_obj_get_x(graph->chart);
    int16_t cy = (int16_t)lv_obj_get_y(graph->chart);
    int16_t cw = (int16_t)lv_obj_get_width(graph->chart);
    int16_t ch = (int16_t)lv_obj_get_height(graph->chart);
    if (cw <= 0 || ch <= 0) return;

    for (uint8_t k = 0; k < 2; k++) {
        if (!graph->focus_line[k]) {
            graph->focus_line[k] = lv_obj_create(graph->container);
            lv_obj_remove_flag(graph->focus_line[k], LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_remove_flag(graph->focus_line[k], LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_style_radius(graph->focus_line[k], 0, LV_PART_MAIN);
            lv_obj_set_style_border_width(graph->focus_line[k], 0, LV_PART_MAIN);
            lv_obj_set_style_pad_all(graph->focus_line[k], 0, LV_PART_MAIN);
            lv_obj_set_style_bg_color(graph->focus_line[k], lv_color_hex(0xE0A020), LV_PART_MAIN);
            lv_obj_set_style_bg_opa(graph->focus_line[k], LV_OPA_80, LV_PART_MAIN);
        }
        int16_t ly = (int16_t)(cy + (int16_t)(ch * (1.0f - fracs[k])));
        lv_obj_set_size(graph->focus_line[k], cw, 1);
        lv_obj_set_pos(graph->focus_line[k], cx, ly);
        lv_obj_remove_flag(graph->focus_line[k], LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(graph->focus_line[k]);
    }
}

/* Rescan the data band over the visible bars and re-render in the current scaling mode. */
static void _recompute_scale(horiz_bargraph_t *graph) {
    if (!graph || !graph->chart) return;

    float full_min = graph->min_value;
    float full_max = graph->max_value;
    if (full_max <= full_min) full_max = full_min + 1.0f;

    bool  any = false;
    float dmin = full_min, dmax = full_max;
    for (uint8_t i = 0; i < graph->data_count; i++) {
        if (!graph->has_data[i]) continue;
        float v = graph->data[i];
        if (!any) { dmin = dmax = v; any = true; }
        else { if (v < dmin) dmin = v; if (v > dmax) dmax = v; }
    }
    if (!any) { dmin = full_min; dmax = full_max; }

    if (graph->scale_mode == HORIZ_BARGRAPH_SCALE_DS) {
        float low = dmin - 0.10f * full_max;   /* lower padding = 10% of full scale */
        if (low < full_min) low = full_min;
        float up = dmax;
        if (up > full_max) up = full_max;
        if (up - low < 1.0f) {                 /* degenerate (all equal): small symmetric window */
            float w = 0.05f * full_max;
            low = dmin - w; if (low < full_min) low = full_min;
            up  = dmax + w; if (up > full_max) up = full_max;
            if (up - low < 1.0f) up = low + 1.0f;
        }
        graph->disp_min = low;
        graph->disp_max = up;
        lv_chart_set_range(graph->chart, LV_CHART_AXIS_PRIMARY_Y, (int32_t)low, (int32_t)up);
        _reapply_values(graph);
        _hide_focus_lines(graph);
    } else if (graph->scale_mode == HORIZ_BARGRAPH_SCALE_FOC) {
        float lo = dmin, hi = dmax;
        if (hi - lo < 1.0f) {                  /* degenerate: small window becomes the focus band */
            float w = 0.05f * full_max;
            lo = dmin - w; if (lo < full_min) lo = full_min;
            hi = dmax + w; if (hi > full_max) hi = full_max;
            if (hi - lo < 1.0f) hi = lo + 1.0f;
        }
        graph->disp_min = lo;
        graph->disp_max = hi;
        lv_chart_set_range(graph->chart, LV_CHART_AXIS_PRIMARY_Y, 0, 100);
        _reapply_values(graph);                /* _chart_val warps using disp_min/disp_max */
        _position_focus_lines(graph, lo, hi, full_min, full_max);
    } else {                                   /* LIN */
        graph->disp_min = full_min;
        graph->disp_max = full_max;
        lv_chart_set_range(graph->chart, LV_CHART_AXIS_PRIMARY_Y, (int32_t)full_min, (int32_t)full_max);
        _reapply_values(graph);
        _hide_focus_lines(graph);
    }
    lv_chart_refresh(graph->chart);
}

static void _horiz_bargraph_update_internal(horiz_bargraph_t *graph, const float *new_data,
                                            const bool *is_estimated, const gui_alarm_level_t *alarm_level,
                                            uint8_t count) {
    if (!graph || !graph->chart || !new_data) return;

    uint8_t copy_count = (count < HORIZ_BARGRAPH_MAX_POINTS) ? count : HORIZ_BARGRAPH_MAX_POINTS;
    graph->data_count = copy_count;

    for (uint8_t i = 0; i < copy_count; i++) {
        bool is_invalid = isnan(new_data[i]) || isinf(new_data[i]);
        graph->data[i] = is_invalid ? 0.0f : new_data[i];
        graph->has_data[i] = !is_invalid;
        graph->is_estimated[i] = (!is_invalid && is_estimated) ? is_estimated[i] : false;
        graph->alarm_level[i] = (!is_invalid && alarm_level) ? alarm_level[i] : GUI_ALARM_NONE;
    }

    lv_chart_set_point_count(graph->chart, copy_count > 0 ? copy_count : 1);
    for (uint8_t i = 0; i < copy_count; i++) {
        int32_t pt_val = graph->has_data[i] ? _chart_val(graph, graph->data[i]) : 0;
        lv_chart_set_value_by_id(graph->chart, graph->series, i, pt_val);
    }

    /* Re-fit the scale to the new data set (DS/FOC rescan; LIN keeps the device range) */
    _recompute_scale(graph);

    /* Update internal bezel color based on real-time alarm state */
    _horiz_bargraph_refresh_border(graph);
}

int horiz_bargraph_init(horiz_bargraph_t *graph) {
    if (!graph || !graph->parent) return -1;

    lv_port_sem_take();

    /* Apply default styling and parameters */
    if (!graph->font) graph->font = &ui_font_font0;
    if (is_color_empty(graph->bg_color)) graph->bg_color = DEFAULT_BG_COLOR;
    if (is_color_empty(graph->bar_color)) graph->bar_color = DEFAULT_BAR_COLOR;
    if (is_color_empty(graph->text_color)) graph->text_color = DEFAULT_TEXT_COLOR;
    /* alarm_color stays empty unless set: alarm colors come from the theme */

    /* Fallback to standard 10x3 grid tile geometry (480 x 144 px) if unspecified */
    if (graph->width == 0) graph->width = HORIZ_BARGRAPH_DEFAULT_W;
    if (graph->height == 0) graph->height = HORIZ_BARGRAPH_DEFAULT_H;
    if (graph->min_value == 0.0f && graph->max_value == 0.0f) graph->max_value = 100.0f;

    /* 1. Main Card Container */
    graph->container = lv_obj_create(graph->parent);
    lv_obj_set_size(graph->container, graph->width, graph->height);
    lv_obj_set_pos(graph->container, graph->x, graph->y);
    lv_obj_remove_flag(graph->container, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_radius(graph->container, 8, LV_PART_MAIN);
    lv_obj_set_style_bg_color(graph->container, graph->bg_color, LV_PART_MAIN);

    /* Permanent 2px internal bezel (black in idle, colored in alarm) */
    lv_obj_set_style_border_width(graph->container, 2, LV_PART_MAIN);
    lv_obj_set_style_border_color(graph->container, DEFAULT_BORDER_COLOR, LV_PART_MAIN);
    lv_obj_set_style_outline_width(graph->container, 0, LV_PART_MAIN);

    lv_obj_set_style_pad_all(graph->container, 6, LV_PART_MAIN);

    lv_obj_set_user_data(graph->container, graph);
    lv_obj_add_event_cb(graph->container, horiz_bargraph_click_handler, LV_EVENT_CLICKED, NULL);

    bool is_compact = (graph->height <= 96);
    uint16_t chart_top_offset = (is_compact) ? 18 : 24;

    /* 2. Title Label (single-zone mode) */
    if (graph->title && graph->title[0] != '\0') {
        graph->lbl_title = lv_label_create(graph->container);
        lv_label_set_text(graph->lbl_title, graph->title);
        lv_obj_set_style_text_font(graph->lbl_title, graph->font, LV_PART_MAIN);
        lv_obj_set_style_text_color(graph->lbl_title, lv_color_white(), LV_PART_MAIN);
        lv_obj_set_pos(graph->lbl_title, 8, 2);
    } else {
        graph->lbl_title = NULL;
    }

    /* 3. Initialize label & divider pointers */
    for (uint8_t i = 0; i < HORIZ_BARGRAPH_MAX_LABELS; i++) {
        graph->axis_labels_obj[i] = NULL;
    }
    for (uint8_t i = 0; i < HORIZ_BARGRAPH_MAX_ZONES - 1; i++) {
        graph->zone_dividers[i] = NULL;
    }
    graph->focus_line[0] = NULL;
    graph->focus_line[1] = NULL;
    /* Scale mode defaults to the device range shown 1:1; disp range tracks what is drawn */
    graph->disp_min = graph->min_value;
    graph->disp_max = graph->max_value;

    uint16_t chart_w = (graph->width > 12) ? (graph->width - 12) : 50;
    uint16_t chart_h = (graph->height > chart_top_offset + 12) ? (graph->height - chart_top_offset - 12) : 30;

    /* 4. Chart Widget */
    graph->chart = lv_chart_create(graph->container);
    lv_obj_remove_flag(graph->chart, LV_OBJ_FLAG_CLICKABLE); /* taps reach the container (click_cb) */
    lv_obj_set_size(graph->chart, chart_w, chart_h);
    lv_obj_set_pos(graph->chart, 0, chart_top_offset);

    switch (graph->chart_type) {
        case HORIZ_BARGRAPH_TYPE_LINE:
            lv_chart_set_type(graph->chart, LV_CHART_TYPE_LINE);
            break;
        case HORIZ_BARGRAPH_TYPE_POINT:
            lv_chart_set_type(graph->chart, LV_CHART_TYPE_LINE);
            lv_obj_set_style_line_width(graph->chart, 0, LV_PART_ITEMS);
            break;
        case HORIZ_BARGRAPH_TYPE_BAR:
        default:
            lv_chart_set_type(graph->chart, LV_CHART_TYPE_BAR);
            break;
    }

    /* Clear internal paddings to guarantee exact 1:1 bar-to-header alignment */
    lv_obj_set_style_pad_left(graph->chart, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_right(graph->chart, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_top(graph->chart, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_bottom(graph->chart, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_column(graph->chart, is_compact ? 2 : 3, LV_PART_MAIN);

    lv_chart_set_point_count(graph->chart, graph->data_count > 0 ? graph->data_count : 31);
    lv_chart_set_range(graph->chart, LV_CHART_AXIS_PRIMARY_Y, (int32_t)graph->min_value, (int32_t)graph->max_value);

    lv_obj_set_style_bg_opa(graph->chart, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(graph->chart, 0, LV_PART_MAIN);

    /* 5. Draw Task Interception for Dynamic Quality/Alarm Coloring */
    lv_obj_add_event_cb(graph->chart, horiz_bargraph_draw_task_cb, LV_EVENT_DRAW_TASK_ADDED, graph);
    lv_obj_set_send_draw_task_events(graph->chart, true);

    /* 6. Series Allocation */
    graph->series = lv_chart_add_series(graph->chart, graph->bar_color, LV_CHART_AXIS_PRIMARY_Y);

    lv_port_sem_give();
    return 0;
}

void horiz_bargraph_clear_all(horiz_bargraph_t *graph) {
    if (!graph || !graph->chart) return;
    for (uint8_t z = 0; z < graph->zone_count; z++) {
        horiz_bargraph_update_zone_data(graph, z, NULL, 0);
    }
}

void horiz_bargraph_update_data(horiz_bargraph_t *graph, const float *new_data, uint8_t count) {
    if (!graph) return;
    lv_port_sem_take();
    _horiz_bargraph_update_internal(graph, new_data, NULL, NULL, count);
    lv_port_sem_give();
}

void horiz_bargraph_update_series(horiz_bargraph_t *graph, const float *values,
                                  const bool *is_estimated, const gui_alarm_level_t *alarm_level, uint8_t count) {
    if (!graph) return;
    lv_port_sem_take();
    _horiz_bargraph_update_internal(graph, values, is_estimated, alarm_level, count);
    lv_port_sem_give();
}

void horiz_bargraph_update_point(horiz_bargraph_t *graph, uint8_t index, float value, bool is_estimated,
                                 gui_alarm_level_t alarm_level) {
    if (!graph || !graph->chart || index >= HORIZ_BARGRAPH_MAX_POINTS) return;
    lv_port_sem_take();
    bool is_invalid = isnan(value) || isinf(value);
    graph->data[index] = is_invalid ? 0.0f : value;
    graph->has_data[index] = !is_invalid;
    graph->is_estimated[index] = !is_invalid && is_estimated;
    graph->alarm_level[index] = is_invalid ? GUI_ALARM_NONE : alarm_level;
    if (index >= graph->data_count) graph->data_count = index + 1;
    if (index < lv_chart_get_point_count(graph->chart)) {
        lv_chart_set_value_by_id(graph->chart, graph->series, index,
                                 is_invalid ? 0 : _chart_val(graph, value));
        lv_chart_refresh(graph->chart);
    }

    _horiz_bargraph_refresh_border(graph);
    lv_port_sem_give();
}

void horiz_bargraph_set_axis_labels(horiz_bargraph_t *graph, const char **labels, uint8_t count) {
    if (!graph || !labels || graph->height <= 96) return;
    lv_port_sem_take();

    graph->axis_label_count = (count <= HORIZ_BARGRAPH_MAX_LABELS) ? count : HORIZ_BARGRAPH_MAX_LABELS;
    for (uint8_t i = 0; i < graph->axis_label_count; i++) {
        graph->axis_labels[i] = labels[i];
    }

    /* Restore title visibility if defined */
    if (graph->lbl_title && graph->title && graph->title[0] != '\0') {
        lv_obj_remove_flag(graph->lbl_title, LV_OBJ_FLAG_HIDDEN);
    }

    uint16_t chart_w = (graph->width > 12) ? (graph->width - 12) : 50;

    if (graph->container && graph->axis_label_count > 0) {
        for (uint8_t i = 0; i < graph->axis_label_count; i++) {
            if (!graph->axis_labels_obj[i]) {
                graph->axis_labels_obj[i] = lv_label_create(graph->container);
                lv_obj_set_style_text_font(graph->axis_labels_obj[i], graph->font, LV_PART_MAIN);
                lv_obj_set_style_text_color(graph->axis_labels_obj[i], graph->text_color, LV_PART_MAIN);
            }
            if (graph->axis_labels_obj[i]) {
                lv_label_set_text(graph->axis_labels_obj[i], labels[i] ? labels[i] : "");
                lv_obj_remove_flag(graph->axis_labels_obj[i], LV_OBJ_FLAG_HIDDEN);

                if (i == 0) {
                    int16_t x0 = (graph->lbl_title && !lv_obj_has_flag(graph->lbl_title, LV_OBJ_FLAG_HIDDEN)) ? 140 : 8;
                    lv_obj_set_pos(graph->axis_labels_obj[i], x0, 2);
                } else if (i == graph->axis_label_count - 1) {
                    lv_obj_align(graph->axis_labels_obj[i], LV_ALIGN_TOP_RIGHT, -8, 2);
                } else {
                    int16_t x_pos = 8 + (int16_t)((i * chart_w) / (graph->axis_label_count - 1)) - 12;
                    lv_obj_set_pos(graph->axis_labels_obj[i], x_pos, 2);
                }
            }
        }
        for (uint8_t i = graph->axis_label_count; i < HORIZ_BARGRAPH_MAX_LABELS; i++) {
            if (graph->axis_labels_obj[i]) {
                lv_obj_add_flag(graph->axis_labels_obj[i], LV_OBJ_FLAG_HIDDEN);
            }
        }
    }

    lv_port_sem_give();
}

void horiz_bargraph_set_zones(horiz_bargraph_t *graph, const horiz_bargraph_zone_t *zones, uint8_t zone_count) {
    if (!graph || !zones || zone_count == 0) return;

    lv_port_sem_take();

    graph->zone_count = (zone_count <= HORIZ_BARGRAPH_MAX_ZONES) ? zone_count : HORIZ_BARGRAPH_MAX_ZONES;
    uint8_t total_bars = 0;

    for (uint8_t z = 0; z < graph->zone_count; z++) {
        graph->zones[z] = zones[z];
        total_bars += zones[z].count;
    }
    if (total_bars > HORIZ_BARGRAPH_MAX_POINTS) total_bars = HORIZ_BARGRAPH_MAX_POINTS;
    graph->data_count = total_bars;

    if (graph->lbl_title) {
        lv_obj_add_flag(graph->lbl_title, LV_OBJ_FLAG_HIDDEN);
    }

    uint16_t chart_w = (graph->width > 12) ? (graph->width - 12) : 50;
    bool is_compact = (graph->height <= 96);
    uint8_t accumulated_bars = 0;
    uint16_t divider_height = graph->height / 4; /* Top 25% height */

    if (!is_compact && graph->container && total_bars > 0) {
        for (uint8_t z = 0; z < graph->zone_count; z++) {
            int16_t start_x = (int16_t)((accumulated_bars * chart_w) / total_bars);
            accumulated_bars += graph->zones[z].count;
            int16_t end_x = (int16_t)((accumulated_bars * chart_w) / total_bars);
            int16_t zone_w = end_x - start_x;

            /* 1. Header label: render only if zone title is non-empty */
            if (graph->zones[z].title[0] != '\0') {
                if (!graph->axis_labels_obj[z]) {
                    graph->axis_labels_obj[z] = lv_label_create(graph->container);
                    lv_obj_set_style_text_font(graph->axis_labels_obj[z], graph->font, LV_PART_MAIN);
                    lv_obj_set_style_text_color(graph->axis_labels_obj[z], graph->text_color, LV_PART_MAIN);
                    lv_label_set_long_mode(graph->axis_labels_obj[z], LV_LABEL_LONG_CLIP);
                }
                lv_label_set_text(graph->axis_labels_obj[z], graph->zones[z].title);
                lv_obj_remove_flag(graph->axis_labels_obj[z], LV_OBJ_FLAG_HIDDEN);
                lv_obj_set_pos(graph->axis_labels_obj[z], start_x, 2);
                lv_obj_set_width(graph->axis_labels_obj[z], zone_w);
                lv_obj_set_style_text_align(graph->axis_labels_obj[z], LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
            } else if (graph->axis_labels_obj[z]) {
                lv_obj_add_flag(graph->axis_labels_obj[z], LV_OBJ_FLAG_HIDDEN);
            }

            /* 2. Vertical divider line between this zone and the next */
            if (z < graph->zone_count - 1) {
                if (!graph->zone_dividers[z]) {
                    graph->zone_dividers[z] = lv_obj_create(graph->container);
                    lv_obj_remove_flag(graph->zone_dividers[z], LV_OBJ_FLAG_SCROLLABLE);
                    lv_obj_remove_flag(graph->zone_dividers[z], LV_OBJ_FLAG_CLICKABLE);
                    lv_obj_set_style_radius(graph->zone_dividers[z], 0, LV_PART_MAIN);
                    lv_obj_set_style_border_width(graph->zone_dividers[z], 0, LV_PART_MAIN);
                    lv_obj_set_style_bg_color(graph->zone_dividers[z], lv_color_hex(0x555555), LV_PART_MAIN);
                    lv_obj_set_style_bg_opa(graph->zone_dividers[z], LV_OPA_COVER, LV_PART_MAIN);
                }
                /* Thin 1px line from y=2 down to divider_height */
                lv_obj_set_size(graph->zone_dividers[z], 1, divider_height);
                lv_obj_set_pos(graph->zone_dividers[z], end_x, 2);
                lv_obj_remove_flag(graph->zone_dividers[z], LV_OBJ_FLAG_HIDDEN);
            }
        }

        /* Hide unused labels & dividers */
        for (uint8_t z = graph->zone_count; z < HORIZ_BARGRAPH_MAX_LABELS; z++) {
            if (graph->axis_labels_obj[z]) lv_obj_add_flag(graph->axis_labels_obj[z], LV_OBJ_FLAG_HIDDEN);
        }
        for (uint8_t z = graph->zone_count - 1; z < HORIZ_BARGRAPH_MAX_ZONES - 1; z++) {
            if (graph->zone_dividers[z]) lv_obj_add_flag(graph->zone_dividers[z], LV_OBJ_FLAG_HIDDEN);
        }
    }

    if (graph->chart) {
        lv_chart_set_point_count(graph->chart, total_bars > 0 ? total_bars : 1);
        lv_chart_refresh(graph->chart);
    }

    lv_port_sem_give();
}

void horiz_bargraph_update_zone_data(horiz_bargraph_t *graph, uint8_t zone_idx,
                                     const chart_data_point_t *points, uint16_t count) {
    if (!graph || !graph->chart || !graph->series || zone_idx >= graph->zone_count) return;

    lv_port_sem_take();

    /* 1. Calculate zone starting slot */
    uint8_t start_offset = 0;
    for (uint8_t z = 0; z < zone_idx; z++) {
        start_offset += graph->zones[z].count;
    }

    uint8_t zone_capacity = graph->zones[zone_idx].count;

    /* 2. Clear or populate slots */
    if (!points || count == 0) {
        for (uint8_t i = 0; i < zone_capacity; i++) {
            uint8_t target_idx = start_offset + i;
            if (target_idx < HORIZ_BARGRAPH_MAX_POINTS) {
                graph->data[target_idx] = 0.0f;
                graph->has_data[target_idx] = false; /* Invisible gap */
                graph->is_estimated[target_idx] = false;
                graph->alarm_level[target_idx] = GUI_ALARM_NONE;
                lv_chart_set_value_by_id(graph->chart, graph->series, target_idx, 0);
            }
        }
    } else {
        uint8_t to_copy = (count < zone_capacity) ? (uint8_t)count : zone_capacity;
        uint8_t pad_left = zone_capacity - to_copy;
        uint16_t points_start_idx = (count > zone_capacity) ? (count - zone_capacity) : 0;

        /* Fill unused slots on the left (if any) as empty gaps */
        for (uint8_t p = 0; p < pad_left; p++) {
            uint8_t target_idx = start_offset + p;
            if (target_idx < HORIZ_BARGRAPH_MAX_POINTS) {
                graph->data[target_idx] = 0.0f;
                graph->has_data[target_idx] = false;
                graph->is_estimated[target_idx] = false;
                graph->alarm_level[target_idx] = GUI_ALARM_NONE;
                lv_chart_set_value_by_id(graph->chart, graph->series, target_idx, 0);
            }
        }

        /* Populate points: NO_DATA or NAN becomes an invisible physical gap */
        for (uint8_t i = 0; i < to_copy; i++) {
            uint8_t target_idx = start_offset + pad_left + i;
            const chart_data_point_t *pt = &points[points_start_idx + i];

            if (target_idx < HORIZ_BARGRAPH_MAX_POINTS) {
                bool is_no_data = ((pt->flags & DATA_FLAG_NO_DATA) != 0) || isnan(pt->value) || isinf(pt->value);

                graph->data[target_idx] = is_no_data ? 0.0f : pt->value;
                graph->has_data[target_idx] = !is_no_data; /* FALSE = 100% transparent in draw callback */
                graph->is_estimated[target_idx] = !is_no_data && ((pt->flags & DATA_FLAG_ESTIMATED) != 0);
                gui_alarm_level_t lvl = GUI_ALARM_NONE;
                if (!is_no_data) {
                    if (pt->flags & DATA_FLAG_ALARM_DANGER) lvl = GUI_ALARM_DANGER;
                    else if (pt->flags & DATA_FLAG_ALARM_WARN) lvl = GUI_ALARM_WARNING;
                }
                graph->alarm_level[target_idx] = lvl;

                lv_chart_set_value_by_id(graph->chart, graph->series, target_idx,
                                         is_no_data ? 0 : _chart_val(graph, pt->value));
            }
        }
    }

    /* Refresh internal bezel color based on active alarm status */
    _horiz_bargraph_refresh_border(graph);

    /* Periodic (history) zone update -> rescan the band for DS/FOC. The live zone (the last one)
     * only sets its single value with the current scaling, so the band stays steady between the
     * 5-minute history refreshes instead of jumping on every live packet. */
    bool is_live_zone = (graph->zone_count > 1 && zone_idx == graph->zone_count - 1);
    if (!is_live_zone) {
        _recompute_scale(graph);
    } else {
        lv_chart_refresh(graph->chart);
    }
    lv_port_sem_give();
}

void horiz_bargraph_set_range(horiz_bargraph_t *graph, float min_val, float max_val) {
    if (!graph || !graph->chart) return;
    lv_port_sem_take();
    graph->min_value = min_val;
    graph->max_value = max_val;
    _recompute_scale(graph);   /* re-render in the active scaling mode with the new device range */
    lv_port_sem_give();
}

void horiz_bargraph_set_scale_mode(horiz_bargraph_t *graph, uint8_t mode) {
    if (!graph || !graph->chart || mode >= HORIZ_BARGRAPH_SCALE_COUNT) return;
    lv_port_sem_take();
    graph->scale_mode = mode;
    _recompute_scale(graph);
    lv_port_sem_give();
}

uint8_t horiz_bargraph_get_scale_mode(const horiz_bargraph_t *graph) {
    return graph ? graph->scale_mode : HORIZ_BARGRAPH_SCALE_LIN;
}

void horiz_bargraph_refresh_scale(horiz_bargraph_t *graph) {
    if (!graph || !graph->chart) return;
    lv_port_sem_take();
    _recompute_scale(graph);
    lv_port_sem_give();
}

void horiz_bargraph_get_disp_range(const horiz_bargraph_t *graph, float *min_out, float *max_out) {
    if (!graph) return;
    if (min_out) *min_out = graph->disp_min;
    if (max_out) *max_out = graph->disp_max;
}

void horiz_bargraph_set_type(horiz_bargraph_t *graph, horiz_bargraph_type_t chart_type) {
    if (!graph || !graph->chart) return;
    lv_port_sem_take();
    graph->chart_type = chart_type;
    switch (chart_type) {
        case HORIZ_BARGRAPH_TYPE_LINE:
            lv_chart_set_type(graph->chart, LV_CHART_TYPE_LINE);
            lv_obj_set_style_line_width(graph->chart, 2, LV_PART_ITEMS);
            break;
        case HORIZ_BARGRAPH_TYPE_POINT:
            lv_chart_set_type(graph->chart, LV_CHART_TYPE_LINE);
            lv_obj_set_style_line_width(graph->chart, 0, LV_PART_ITEMS);
            break;
        case HORIZ_BARGRAPH_TYPE_BAR:
        default:
            lv_chart_set_type(graph->chart, LV_CHART_TYPE_BAR);
            break;
    }
    lv_chart_refresh(graph->chart);
    lv_port_sem_give();
}

void horiz_bargraph_set_media_color(horiz_bargraph_t *graph, lv_color_t color) {
    if (!graph) return;
    lv_port_sem_take();
    graph->bar_color = color;
    if (graph->chart && graph->series) {
        lv_chart_set_series_color(graph->chart, graph->series, color);
        lv_chart_refresh(graph->chart);
    }
    lv_port_sem_give();
}

void horiz_bargraph_destroy(horiz_bargraph_t *graph) {
    if (!graph) return;
    lv_port_sem_take();
    if (graph->container) {
        lv_obj_delete(graph->container);
        graph->container = NULL;
    }
    graph->chart = NULL;
    graph->series = NULL;
    graph->lbl_title = NULL;
    for (uint8_t i = 0; i < HORIZ_BARGRAPH_MAX_LABELS; i++) {
        graph->axis_labels_obj[i] = NULL;
    }
    graph->focus_line[0] = NULL;
    graph->focus_line[1] = NULL;
    lv_port_sem_give();
}

/* ── Generic widget_base.h Bridge Implementation ────────────────────────── */

static void _horiz_bargraph_widget_update(widget_t *self, float value, const char *unit) {
    if (!self || !self->user_data) return;
    horiz_bargraph_t *graph = (horiz_bargraph_t *)self->user_data;
    uint8_t target_idx = (graph->data_count > 0) ? (graph->data_count - 1) : 0;

    /* Check alarm threshold against configured bounds (NAN != 0) */
    gui_alarm_level_t level = GUI_ALARM_NONE;
    /* Generic widget mode: values outside the scale count as danger (as before, when the
     * always-set default alarm color enabled this check) */
    if (!isnan(value) && !isinf(value)) {
        if (value < graph->min_value || value > graph->max_value) level = GUI_ALARM_DANGER;
    }
    horiz_bargraph_update_point(graph, target_idx, value, false, level);
}

static void _horiz_bargraph_widget_destroy(widget_t *self) {
    if (!self) return;
    if (self->user_data) {
        horiz_bargraph_destroy((horiz_bargraph_t *)self->user_data);
        free(self->user_data);
        self->user_data = NULL;
    }
    free(self);
}

widget_t* horiz_bargraph_create(lv_obj_t *parent, const char *id, const char *binding_key,
                                int16_t x, int16_t y, uint16_t w, uint16_t h) {
    if (!parent || !id) return NULL;
    widget_t *base = (widget_t *)calloc(1, sizeof(widget_t));
    if (!base) return NULL;
    horiz_bargraph_t *graph = (horiz_bargraph_t *)calloc(1, sizeof(horiz_bargraph_t));
    if (!graph) { free(base); return NULL; }

    strncpy(base->id, id, sizeof(base->id) - 1);
    if (binding_key) strncpy(base->binding_key, binding_key, sizeof(base->binding_key) - 1);

    graph->parent = parent;
    graph->x = x;
    graph->y = y;
    graph->width = w;
    graph->height = h;

    if (horiz_bargraph_init(graph) != 0) {
        free(graph);
        free(base);
        return NULL;
    }

    base->container = graph->container;
    base->user_data = graph;
    base->update_val = _horiz_bargraph_widget_update;
    base->update_st = NULL;
    base->destroy = _horiz_bargraph_widget_destroy;
    return base;
}