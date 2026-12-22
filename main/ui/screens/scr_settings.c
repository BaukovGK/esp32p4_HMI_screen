/**
 * @file scr_settings.c
 * @brief Редактирование уставок с подтверждением контроллера по MQTT.
 */
#include "scr_settings.h"
#include "ui_tokens.h"
#include "ui_fonts.h"
#include "ui_events.h"
#include "lang.h"
#include "plant_data.h"
#include "hmi_config.h"
#include "eth_init.h"
#include "ota_hmi.h"
#include "mqtt_app.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PAGE_PAD       12
#define COL_GAP        12
#define NAV_W          220
#define PANEL_W        (UI_SCREEN_W - 2 * PAGE_PAD - COL_GAP - NAV_W)
#define INNER_H        (UI_CONTENT_H - 2 * PAGE_PAD)
#define CATEGORY_COUNT 6
#define ACK_TIMEOUT_MS 10000

typedef enum {
    CAT_PRESSURE = 0,
    CAT_DOSER,
    CAT_WASHING,
    CAT_TIMEOUTS,
    CAT_NETWORK,
    CAT_ABOUT,
} settings_category_t;

typedef enum {
    F_P1_MAX,
    F_P3_MAX,
    F_P4_MAX,
    F_FILTER_DP,
    F_DOSER_RUN,
    F_DOSER_CYCLE,
    F_WASH_TARGET,
    F_WASH_MAX,
    F_WASH_OVERSHOOT,
    F_WASH_HYSTERESIS,
    F_WASH_HEAT_TIMEOUT,
    F_WASH_SUPPLY,
    F_WASH_DRAIN,
    F_WASH_DOSER_TIME,
    F_PUMP_CONFIRM,
    F_PUMP_RAMP,
    F_STEP_TIMEOUT,
    F_COUNT
} field_id_t;

typedef struct {
    const char *name;
    const char *description;
    bool is_int;
    float min;
    float max;
} field_def_t;

static const field_def_t FIELD_DEFS[F_COUNT] = {
    [F_P1_MAX] = { "Макс. P1", "1..10 bar", false, 1.0f, 10.0f },
    [F_P3_MAX] = { "Макс. P3", "10..60 bar", false, 10.0f, 60.0f },
    [F_P4_MAX] = { "Макс. P4", "2..20 bar", false, 2.0f, 20.0f },
    [F_FILTER_DP] = { "dP фильтра", "0.5..3.0 bar", false, 0.5f, 3.0f },
    [F_DOSER_RUN] = { "Работа дозатора", "1..60 мин, меньше цикла", true, 1, 60 },
    [F_DOSER_CYCLE] = { "Цикл дозатора", "10..1440 мин", true, 10, 1440 },
    [F_WASH_TARGET] = { "Целевая температура", "20..40 °C", false, 20.0f, 40.0f },
    [F_WASH_MAX] = { "Макс. температура", "25..50 °C", false, 25.0f, 50.0f },
    [F_WASH_OVERSHOOT] = { "Аварийная температура", "30..60 °C", false, 30.0f, 60.0f },
    [F_WASH_HYSTERESIS] = { "Гистерезис", "0.5..10.0 °C", false, 0.5f, 10.0f },
    [F_WASH_HEAT_TIMEOUT] = { "Таймаут нагрева", "5..120 мин", true, 5, 120 },
    [F_WASH_SUPPLY] = { "Время подачи к мембр.", "5..120 мин", true, 5, 120 },
    [F_WASH_DRAIN] = { "Время промывки / слива", "1..60 мин", true, 1, 60 },
    [F_WASH_DOSER_TIME] = { "Подача реагента RO5", "0..3600 с (1-я стадия)", true, 0, 3600 },
    [F_PUMP_CONFIRM] = { "Подтверждение насоса", "1000..10000 мс", true, 1000, 10000 },
    [F_PUMP_RAMP] = { "Время разгона", "5000..30000 мс", true, 5000, 30000 },
    [F_STEP_TIMEOUT] = { "Таймаут шага AUTO", "10..600 с", true, 10, 600 },
};

static const field_id_t PRESSURE_FIELDS[] = {
    F_P1_MAX, F_P3_MAX, F_P4_MAX, F_FILTER_DP
};
static const field_id_t DOSER_FIELDS[] = {
    F_DOSER_RUN, F_DOSER_CYCLE
};
static const field_id_t WASHING_FIELDS[] = {
    F_WASH_TARGET, F_WASH_MAX, F_WASH_OVERSHOOT, F_WASH_HYSTERESIS,
    F_WASH_HEAT_TIMEOUT, F_WASH_SUPPLY, F_WASH_DRAIN, F_WASH_DOSER_TIME
};
static const field_id_t TIMEOUT_FIELDS[] = {
    F_PUMP_CONFIRM, F_PUMP_RAMP, F_STEP_TIMEOUT
};

typedef struct {
    lv_obj_t *nav_btn[CATEGORY_COUNT];
    lv_obj_t *panel;
    lv_obj_t *title_label;
    lv_obj_t *badge;
    settings_category_t current_cat;
    lv_obj_t *fields[F_COUNT];
    lv_obj_t *net_host_ta;
    lv_obj_t *net_port_ta;
    char      net_scheme[12];
    lv_obj_t *active_ta;
    uint32_t editing_mask;
    uint32_t previous_pending;
} settings_widgets_t;

static settings_widgets_t *s_active_widgets = NULL;

static const struct {
    const char *name;
    const char *subtitle;
} CATEGORIES[CATEGORY_COUNT] = {
    [CAT_PRESSURE] = { "Давление", "Уставки максимальных давлений" },
    [CAT_DOSER] = { "Дозатор", "Параметры реагента" },
    [CAT_WASHING] = { "Промывка", "Температура и тайминги CIP" },
    [CAT_TIMEOUTS] = { "Таймауты", "Подтверждение и разгон насосов" },
    [CAT_NETWORK] = { "Сеть", "MQTT / Modbus / Ethernet" },
    [CAT_ABOUT] = { "О системе", "Версия прошивки и контакты" },
};

static void widgets_free_cb(lv_event_t *e)
{
    void *p = lv_obj_get_user_data(lv_event_get_target(e));
    if (s_active_widgets == p) s_active_widgets = NULL;
    if (p) lv_free(p);
}

static const field_id_t *category_fields(settings_category_t cat, size_t *count)
{
    switch (cat) {
    case CAT_PRESSURE:
        *count = sizeof(PRESSURE_FIELDS) / sizeof(PRESSURE_FIELDS[0]);
        return PRESSURE_FIELDS;
    case CAT_DOSER:
        *count = sizeof(DOSER_FIELDS) / sizeof(DOSER_FIELDS[0]);
        return DOSER_FIELDS;
    case CAT_WASHING:
        *count = sizeof(WASHING_FIELDS) / sizeof(WASHING_FIELDS[0]);
        return WASHING_FIELDS;
    case CAT_TIMEOUTS:
        *count = sizeof(TIMEOUT_FIELDS) / sizeof(TIMEOUT_FIELDS[0]);
        return TIMEOUT_FIELDS;
    default:
        *count = 0;
        return NULL;
    }
}

static float field_value(field_id_t id, const plant_data_t *data)
{
    switch (id) {
    case F_P1_MAX: return data->set_pressure.p1_max;
    case F_P3_MAX: return data->set_pressure.p3_max;
    case F_P4_MAX: return data->set_pressure.p4_max;
    case F_FILTER_DP: return data->set_pressure.filter_dp_warn;
    case F_DOSER_RUN: return data->set_doser.run_time_min;
    case F_DOSER_CYCLE: return data->set_doser.cycle_time_min;
    case F_WASH_TARGET: return data->set_washing.target_temp_C;
    case F_WASH_MAX: return data->set_washing.max_temp_C;
    case F_WASH_OVERSHOOT: return data->set_washing.t_overshoot_C;
    case F_WASH_HYSTERESIS: return data->set_washing.hysteresis_C;
    case F_WASH_HEAT_TIMEOUT: return data->set_washing.heat_timeout_min;
    case F_WASH_SUPPLY: return data->set_washing.supply_time_min;
    case F_WASH_DRAIN: return data->set_washing.drain_time_min;
    case F_WASH_DOSER_TIME: return data->set_washing.doser_time_s;
    case F_PUMP_CONFIRM: return data->set_timeouts.pump_confirm_ms;
    case F_PUMP_RAMP: return data->set_timeouts.pump_ramp_ms;
    case F_STEP_TIMEOUT: return data->set_timeouts.step_timeout_s;
    default: return NAN;
    }
}

static void field_set_text(field_id_t id, lv_obj_t *ta, const plant_data_t *data)
{
    if (!ta) return;
    char buf[32];
    float value = field_value(id, data);
    if (FIELD_DEFS[id].is_int) snprintf(buf, sizeof(buf), "%d", (int)value);
    else                       snprintf(buf, sizeof(buf), "%.2f", value);
    lv_textarea_set_text(ta, buf);
}

static void refresh_fields(settings_widgets_t *w, const plant_data_t *data)
{
    for (int i = 0; i < F_COUNT; i++) {
        if (w->fields[i] && !(w->editing_mask & (1u << i))) {
            field_set_text((field_id_t)i, w->fields[i], data);
        }
    }
}

static void ta_select_cb(lv_event_t *e)
{
    settings_widgets_t *w = lv_event_get_user_data(e);
    if (!w) return;
    if (w->active_ta) {
        lv_obj_set_style_border_color(w->active_ta, ui_token_border_strong(), 0);
        lv_obj_set_style_border_width(w->active_ta, 1, 0);
    }
    w->active_ta = lv_event_get_target(e);
    lv_obj_set_style_border_color(w->active_ta, ui_token_success(), 0);
    lv_obj_set_style_border_width(w->active_ta, 2, 0);

    size_t count = 0;
    const field_id_t *ids = category_fields(w->current_cat, &count);
    for (size_t i = 0; i < count; i++) {
        if (w->fields[ids[i]] == w->active_ta) {
            w->editing_mask |= 1u << ids[i];
            break;
        }
    }
}

static lv_obj_t *make_field(lv_obj_t *parent, settings_widgets_t *w, field_id_t id)
{
    const field_def_t *def = &FIELD_DEFS[id];
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_color(row, ui_token_border(), 0);
    lv_obj_set_style_pad_ver(row, UI_GAP_SM, 0);
    lv_obj_set_style_pad_hor(row, 0, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, UI_GAP_MD, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *label_block = lv_obj_create(row);
    lv_obj_set_size(label_block, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(label_block, 1);
    lv_obj_set_style_bg_opa(label_block, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(label_block, 0, 0);
    lv_obj_set_style_pad_all(label_block, 0, 0);
    lv_obj_set_flex_flow(label_block, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(label_block, 2, 0);
    lv_obj_remove_flag(label_block, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *name = lv_label_create(label_block);
    lv_label_set_text(name, def->name);
    lv_obj_set_style_text_color(name, ui_token_text_primary(), 0);
    lv_obj_set_style_text_font(name, UI_FONT_MD, 0);

    lv_obj_t *desc = lv_label_create(label_block);
    lv_label_set_text(desc, def->description);
    lv_obj_set_style_text_color(desc, ui_token_text_muted(), 0);
    lv_obj_set_style_text_font(desc, UI_FONT_XS, 0);

    lv_obj_t *ta = lv_textarea_create(row);
    lv_obj_set_size(ta, 150, 44);
    lv_textarea_set_one_line(ta, true);
    lv_textarea_set_text(ta, "");
    lv_obj_set_style_bg_color(ta, ui_token_bg_mute(), 0);
    lv_obj_set_style_text_color(ta, ui_token_text_primary(), 0);
    lv_obj_set_style_text_font(ta, UI_FONT_MD, 0);
    lv_obj_set_style_border_color(ta, ui_token_border_strong(), 0);
    lv_obj_set_style_border_width(ta, 1, 0);
    lv_obj_set_style_radius(ta, UI_RADIUS_MD, 0);
    lv_obj_add_event_cb(ta, ta_select_cb, LV_EVENT_CLICKED, w);
    return ta;
}

static void numpad_digit_cb(lv_event_t *e)
{
    settings_widgets_t *w = s_active_widgets;
    if (!w || !w->active_ta) return;
    const char *text = lv_textarea_get_text(w->active_ta);
    const char *digit = lv_event_get_user_data(e);
    if (!digit) return;

    bool is_ip_host = (w->active_ta == w->net_host_ta);
    if (digit[0] == '.') {
        if (w->active_ta == w->net_port_ta) return;
        if (!is_ip_host && text && strchr(text, '.')) return;
        if (is_ip_host && text) {
            int dots = 0;
            for (const char *p = text; *p; p++) {
                if (*p == '.') dots++;
            }
            if (dots >= 3) return;
        }
    }
    size_t max_chars = is_ip_host ? 24 : 10;
    if (text && strlen(text) >= max_chars) return;
    lv_textarea_add_text(w->active_ta, digit);
}

static void numpad_delete_cb(lv_event_t *e)
{
    settings_widgets_t *w = lv_event_get_user_data(e);
    if (!w || !w->active_ta) return;
    lv_textarea_delete_char(w->active_ta);
}

static void numpad_clear_cb(lv_event_t *e)
{
    settings_widgets_t *w = lv_event_get_user_data(e);
    if (!w || !w->active_ta) return;
    lv_textarea_set_text(w->active_ta, "");
}

static void numpad_enter_cb(lv_event_t *e)
{
    settings_widgets_t *w = lv_event_get_user_data(e);
    if (!w || !w->active_ta) return;
    lv_obj_remove_state(w->active_ta, LV_STATE_FOCUSED);
    lv_obj_remove_state(w->active_ta, LV_STATE_FOCUS_KEY);
}

static void make_numpad_button(lv_obj_t *parent, const char *text,
                               settings_widgets_t *w, lv_event_cb_t cb,
                               int x, int y, int width)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, width, 52);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_style_radius(btn, UI_RADIUS_MD, 0);
    lv_obj_set_style_bg_color(btn, ui_token_bg_mute(), 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    void *user_data = (cb == numpad_digit_cb) ? (void *)text : (void *)w;
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, user_data);

    lv_obj_t *label = lv_label_create(btn);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_color(label, ui_token_text_primary(), 0);
    lv_obj_set_style_text_font(label, UI_FONT_MD, 0);
    lv_obj_center(label);
}

static void create_numpad(lv_obj_t *parent, settings_widgets_t *w)
{
    lv_obj_t *pad = lv_obj_create(parent);
    lv_obj_set_size(pad, 260, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(pad, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(pad, 0, 0);
    lv_obj_set_style_pad_all(pad, 4, 0);
    lv_obj_remove_flag(pad, LV_OBJ_FLAG_SCROLLABLE);

    static const char *digits[] = { "1", "2", "3", "4", "5", "6", "7", "8", "9", "." };
    const int bw = 56;
    const int gap = 6;
    for (int i = 0; i < 3; i++) {
        make_numpad_button(pad, digits[i], w, numpad_digit_cb, i * (bw + gap), 0, bw);
        make_numpad_button(pad, digits[i + 3], w, numpad_digit_cb, i * (bw + gap), 58, bw);
        make_numpad_button(pad, digits[i + 6], w, numpad_digit_cb, i * (bw + gap), 116, bw);
    }
    make_numpad_button(pad, "Del", w, numpad_delete_cb, 3 * (bw + gap), 0, bw);
    make_numpad_button(pad, "AC", w, numpad_clear_cb, 3 * (bw + gap), 58, bw);
    make_numpad_button(pad, ".", w, numpad_digit_cb, 3 * (bw + gap), 116, bw);
    make_numpad_button(pad, "0", w, numpad_digit_cb, 0, 174, 3 * bw + 2 * gap);
    make_numpad_button(pad, "OK", w, numpad_enter_cb, 3 * (bw + gap), 174, bw);
}

static lv_obj_t *make_action_button(lv_obj_t *parent, const char *text,
                                     settings_widgets_t *w, lv_event_cb_t cb,
                                     bool primary)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, 140, 42);
    lv_obj_set_style_bg_color(btn, primary ? ui_token_accent() : ui_token_bg_mute(), 0);
    lv_obj_set_style_radius(btn, UI_RADIUS_MD, 0);
    lv_obj_set_style_border_width(btn, primary ? 0 : 1, 0);
    lv_obj_set_style_border_color(btn, ui_token_border(), 0);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, w);

    lv_obj_t *label = lv_label_create(btn);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_color(label,
        primary ? ui_token_text_inverse() : ui_token_text_primary(), 0);
    lv_obj_set_style_text_font(label, UI_FONT_MD, 0);
    lv_obj_center(label);
    return btn;
}

static bool read_number(lv_obj_t *ta, bool is_int, float *out)
{
    const char *text = lv_textarea_get_text(ta);
    if (!text || !*text) return false;
    char *end = NULL;
    float value = strtof(text, &end);
    if (end == text || !end || *end != '\0' || !isfinite(value)) return false;
    if (is_int && value != floorf(value)) return false;
    *out = value;
    return true;
}

static bool validate_category(settings_widgets_t *w)
{
    size_t count = 0;
    const field_id_t *ids = category_fields(w->current_cat, &count);
    for (size_t i = 0; i < count; i++) {
        field_id_t id = ids[i];
        float value;
        if (!read_number(w->fields[id], FIELD_DEFS[id].is_int, &value) ||
            value < FIELD_DEFS[id].min || value > FIELD_DEFS[id].max) {
            return false;
        }
    }
    if (w->current_cat == CAT_DOSER) {
        float run, cycle;
        if (!read_number(w->fields[F_DOSER_RUN], true, &run) ||
            !read_number(w->fields[F_DOSER_CYCLE], true, &cycle) || run >= cycle) {
            return false;
        }
    }
    return true;
}

static void evt_cancel(lv_event_t *e)
{
    settings_widgets_t *w = lv_event_get_user_data(e);
    if (!w) return;
    if (plant_data_lock(10)) {
        refresh_fields(w, plant_data_get());
        plant_data_unlock();
    }
    w->editing_mask = 0;
    lv_label_set_text(w->badge, "");
}

static void evt_save(lv_event_t *e)
{
    settings_widgets_t *w = lv_event_get_user_data(e);
    if (!w) return;
    if (!mqtt_client_is_connected() || !plant_data_get_controller_online()) {
        lv_label_set_text(w->badge, "Нет связи");
        return;
    }
    if (!validate_category(w)) {
        lv_label_set_text(w->badge, "Проверьте значения");
        return;
    }

    esp_err_t result = ESP_FAIL;
    uint32_t section = SETTINGS_PRESSURE;
    if (w->current_cat == CAT_DOSER) section = SETTINGS_DOSER;
    else if (w->current_cat == CAT_WASHING) section = SETTINGS_WASHING;
    else if (w->current_cat == CAT_TIMEOUTS) section = SETTINGS_TIMEOUTS;
    switch (w->current_cat) {
    case CAT_PRESSURE: {
        settings_pressure_t s = {
            .p1_max = 0, .p3_max = 0, .p4_max = 0, .filter_dp_warn = 0
        };
        read_number(w->fields[F_P1_MAX], false, &s.p1_max);
        read_number(w->fields[F_P3_MAX], false, &s.p3_max);
        read_number(w->fields[F_P4_MAX], false, &s.p4_max);
        read_number(w->fields[F_FILTER_DP], false, &s.filter_dp_warn);
        plant_data_settings_begin(SETTINGS_PRESSURE);
        result = mqtt_publish_settings_pressure(&s);
        break;
    }
    case CAT_DOSER: {
        settings_doser_t s = {0};
        float run, cycle;
        read_number(w->fields[F_DOSER_RUN], true, &run);
        read_number(w->fields[F_DOSER_CYCLE], true, &cycle);
        s.run_time_min = (int)run;
        s.cycle_time_min = (int)cycle;
        plant_data_settings_begin(SETTINGS_DOSER);
        result = mqtt_publish_settings_doser(&s);
        break;
    }
    case CAT_WASHING: {
        settings_washing_t s = {0};
        read_number(w->fields[F_WASH_TARGET], false, &s.target_temp_C);
        read_number(w->fields[F_WASH_MAX], false, &s.max_temp_C);
        read_number(w->fields[F_WASH_OVERSHOOT], false, &s.t_overshoot_C);
        read_number(w->fields[F_WASH_HYSTERESIS], false, &s.hysteresis_C);
        float heat, supply, drain, doser_s;
        read_number(w->fields[F_WASH_HEAT_TIMEOUT], true, &heat);
        read_number(w->fields[F_WASH_SUPPLY], true, &supply);
        read_number(w->fields[F_WASH_DRAIN], true, &drain);
        read_number(w->fields[F_WASH_DOSER_TIME], true, &doser_s);
        s.heat_timeout_min = (int)heat;
        s.supply_time_min = (int)supply;
        s.drain_time_min = (int)drain;
        s.doser_time_s = (int)doser_s;
        plant_data_settings_begin(SETTINGS_WASHING);
        result = mqtt_publish_settings_washing(&s);
        break;
    }
    case CAT_TIMEOUTS: {
        settings_timeouts_t s = {0};
        float confirm, ramp, step;
        read_number(w->fields[F_PUMP_CONFIRM], true, &confirm);
        read_number(w->fields[F_PUMP_RAMP], true, &ramp);
        read_number(w->fields[F_STEP_TIMEOUT], true, &step);
        s.pump_confirm_ms = (int)confirm;
        s.pump_ramp_ms = (int)ramp;
        s.step_timeout_s = (int)step;
        plant_data_settings_begin(SETTINGS_TIMEOUTS);
        result = mqtt_publish_settings_timeouts(&s);
        break;
    }
    default:
        return;
    }

    if (result == ESP_OK) {
        w->previous_pending |= section;
        w->editing_mask = 0;
        lv_label_set_text(w->badge, "Ожидание подтверждения...");
    } else {
        plant_data_settings_error(section);
        lv_label_set_text(w->badge, "Ошибка отправки");
    }
}

static void parse_broker_uri_parts(const char *uri,
                                   char *scheme, size_t scheme_len,
                                   char *host, size_t host_len,
                                   char *port, size_t port_len)
{
    snprintf(scheme, scheme_len, "mqtt://");
    snprintf(host, host_len, "192.168.88.10");
    snprintf(port, port_len, "1883");
    if (!uri || !uri[0]) return;

    const char *p = uri;
    if (strncmp(uri, "mqtts://", 8) == 0) {
        snprintf(scheme, scheme_len, "mqtts://");
        p = uri + 8;
    } else if (strncmp(uri, "mqtt://", 7) == 0) {
        snprintf(scheme, scheme_len, "mqtt://");
        p = uri + 7;
    }

    const char *colon = strchr(p, ':');
    const char *slash = strchr(p, '/');
    if (colon && (!slash || colon < slash)) {
        size_t hlen = (size_t)(colon - p);
        if (hlen > 0 && hlen < host_len) {
            memcpy(host, p, hlen);
            host[hlen] = '\0';
        }
        size_t plen = slash ? (size_t)(slash - (colon + 1)) : strlen(colon + 1);
        if (plen > 0 && plen < port_len) {
            memcpy(port, colon + 1, plen);
            port[plen] = '\0';
        }
    } else {
        size_t hlen = slash ? (size_t)(slash - p) : strlen(p);
        if (hlen > 0 && hlen < host_len) {
            memcpy(host, p, hlen);
            host[hlen] = '\0';
        }
    }
}

static lv_obj_t *make_text_input_row(lv_obj_t *parent, settings_widgets_t *w,
                                     const char *title, const char *subtitle,
                                     const char *initial, int ta_width)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_color(row, ui_token_border(), 0);
    lv_obj_set_style_pad_ver(row, UI_GAP_SM, 0);
    lv_obj_set_style_pad_hor(row, 0, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, UI_GAP_MD, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *label_block = lv_obj_create(row);
    lv_obj_set_size(label_block, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(label_block, 1);
    lv_obj_set_style_bg_opa(label_block, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(label_block, 0, 0);
    lv_obj_set_style_pad_all(label_block, 0, 0);
    lv_obj_set_flex_flow(label_block, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(label_block, 2, 0);
    lv_obj_remove_flag(label_block, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *name = lv_label_create(label_block);
    lv_label_set_text(name, title);
    lv_obj_set_style_text_color(name, ui_token_text_primary(), 0);
    lv_obj_set_style_text_font(name, UI_FONT_MD, 0);

    lv_obj_t *desc = lv_label_create(label_block);
    lv_label_set_text(desc, subtitle);
    lv_obj_set_style_text_color(desc, ui_token_text_muted(), 0);
    lv_obj_set_style_text_font(desc, UI_FONT_XS, 0);

    lv_obj_t *ta = lv_textarea_create(row);
    lv_obj_set_size(ta, ta_width, 44);
    lv_textarea_set_one_line(ta, true);
    lv_textarea_set_text(ta, initial ? initial : "");
    lv_obj_set_style_bg_color(ta, ui_token_bg_mute(), 0);
    lv_obj_set_style_text_color(ta, ui_token_text_primary(), 0);
    lv_obj_set_style_text_font(ta, UI_FONT_MD, 0);
    lv_obj_set_style_border_color(ta, ui_token_border_strong(), 0);
    lv_obj_set_style_border_width(ta, 1, 0);
    lv_obj_set_style_radius(ta, UI_RADIUS_MD, 0);
    lv_obj_add_event_cb(ta, ta_select_cb, LV_EVENT_CLICKED, w);
    return ta;
}

static void evt_net_use_mdns(lv_event_t *e)
{
    settings_widgets_t *w = lv_event_get_user_data(e);
    if (!w || !w->net_host_ta) return;
    lv_textarea_set_text(w->net_host_ta, "ro-server.local");
}

static void evt_net_save(lv_event_t *e)
{
    settings_widgets_t *w = lv_event_get_user_data(e);
    if (!w || !w->net_host_ta || !w->net_port_ta) return;

    const char *host = lv_textarea_get_text(w->net_host_ta);
    float port_f = 0;
    if (!host || !host[0] || strchr(host, ' ') != NULL ||
        !read_number(w->net_port_ta, true, &port_f) ||
        port_f < 1.0f || port_f > 65535.0f) {
        lv_label_set_text(w->badge, "Проверьте IP/хост и порт (1..65535)");
        return;
    }

    char new_uri[128];
    snprintf(new_uri, sizeof(new_uri), "%s%s:%d",
             w->net_scheme[0] ? w->net_scheme : "mqtt://",
             host, (int)port_f);

    if (hmi_config_save_mqtt(new_uri, NULL, NULL) != ESP_OK) {
        lv_label_set_text(w->badge, "Ошибка сохранения в NVS");
        return;
    }
    mqtt_client_reconnect();
    lv_label_set_text(w->badge, "Сохранено в NVS, переподключение...");
}

static void make_static_field(lv_obj_t *parent, const char *name, const char *value)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_color(row, ui_token_border(), 0);
    lv_obj_set_style_pad_ver(row, UI_GAP_MD, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *label = lv_label_create(row);
    lv_label_set_text(label, name);
    lv_obj_set_style_text_color(label, ui_token_text_primary(), 0);
    lv_obj_set_style_text_font(label, UI_FONT_MD, 0);
    lv_obj_t *val = lv_label_create(row);
    lv_label_set_text(val, value);
    lv_obj_set_style_text_color(val, ui_token_text_secondary(), 0);
    lv_obj_set_style_text_font(val, UI_FONT_MD, 0);
}

static void rebuild_panel_content(settings_widgets_t *w)
{
    if (!w->panel) return;
    lv_obj_clean(w->panel);
    lv_label_set_text(w->title_label, CATEGORIES[w->current_cat].name);
    lv_label_set_text(w->badge, "");
    w->active_ta = NULL;
    w->net_host_ta = NULL;
    w->net_port_ta = NULL;
    w->editing_mask = 0;
    for (int i = 0; i < F_COUNT; i++) w->fields[i] = NULL;

    lv_obj_t *work = lv_obj_create(w->panel);
    lv_obj_set_size(work, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(work, 1);
    lv_obj_set_style_bg_opa(work, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(work, 0, 0);
    lv_obj_set_style_pad_all(work, 0, 0);
    lv_obj_set_flex_flow(work, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(work, UI_GAP_MD, 0);
    lv_obj_remove_flag(work, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *fields = lv_obj_create(work);
    lv_obj_set_size(fields, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(fields, 1);
    lv_obj_set_style_bg_opa(fields, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(fields, 0, 0);
    lv_obj_set_style_pad_all(fields, 0, 0);
    lv_obj_set_flex_flow(fields, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(fields, LV_DIR_VER);

    size_t count = 0;
    const field_id_t *ids = category_fields(w->current_cat, &count);
    for (size_t i = 0; i < count; i++) {
        w->fields[ids[i]] = make_field(fields, w, ids[i]);
    }

    if (count > 0) {
        lv_obj_t *actions = lv_obj_create(fields);
        lv_obj_set_size(actions, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_style_bg_opa(actions, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(actions, 0, 0);
        lv_obj_set_style_pad_top(actions, UI_GAP_LG, 0);
        lv_obj_set_flex_flow(actions, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(actions, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(actions, UI_GAP_SM, 0);
        lv_obj_remove_flag(actions, LV_OBJ_FLAG_SCROLLABLE);
        make_action_button(actions, "Отмена", w, evt_cancel, false);
        make_action_button(actions, "Сохранить", w, evt_save, true);
        create_numpad(work, w);
    } else if (w->current_cat == CAT_NETWORK) {
        hmi_net_config_t net_cfg;
        hmi_config_get(&net_cfg);
        char host[64], port[16];
        parse_broker_uri_parts(net_cfg.broker_uri,
                               w->net_scheme, sizeof(w->net_scheme),
                               host, sizeof(host), port, sizeof(port));

        char hmi_ip[24] = {0};
        eth_get_ip_str(hmi_ip, sizeof(hmi_ip));
        char hmi_web[64];
        snprintf(hmi_web, sizeof(hmi_web), "%s  (http://ro-hmi.local/)", hmi_ip);

        char plc_web[64] = "http://ro-plant.local/";
        if (plant_data_lock(10)) {
            const plant_data_t *pd = plant_data_get();
            if (pd->plc_ota.ip[0]) {
                snprintf(plc_web, sizeof(plc_web), "%s  (http://ro-plant.local/)", pd->plc_ota.ip);
            }
            plant_data_unlock();
        }

        w->net_host_ta = make_text_input_row(fields, w,
            "Хост / IP брокера MQTT",
            "Нажмите поле и введите IP на панели справа (или ro-server.local)",
            host, 210);
        w->net_port_ta = make_text_input_row(fields, w,
            "Порт MQTT",
            "Стандартный порт Mosquitto: 1883",
            port, 140);

        char user_info[144];
        snprintf(user_info, sizeof(user_info), "%s  (пароль в Web: ro-hmi.local)",
                 net_cfg.username[0] ? net_cfg.username : "без логина");
        make_static_field(fields, "Логин MQTT (NVS)", user_info);
        make_static_field(fields, "Экран HMI", hmi_web);
        make_static_field(fields, "Контроллер ПЛК", plc_web);
        make_static_field(fields, "Шина RS-485", "9600 8N2 (Slave 1, 2, 10, 11, 20)");

        lv_obj_t *actions = lv_obj_create(fields);
        lv_obj_set_size(actions, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_style_bg_opa(actions, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(actions, 0, 0);
        lv_obj_set_style_pad_top(actions, UI_GAP_MD, 0);
        lv_obj_set_flex_flow(actions, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(actions, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(actions, UI_GAP_SM, 0);
        lv_obj_remove_flag(actions, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *b_mdns = make_action_button(actions, "ro-server.local", w, evt_net_use_mdns, false);
        lv_obj_set_width(b_mdns, 170);
        lv_obj_t *b_save = make_action_button(actions, "Применить MQTT", w, evt_net_save, true);
        lv_obj_set_width(b_save, 180);

        create_numpad(work, w);
    } else {
        hmi_ota_status_t hst;
        ota_hmi_get_status(&hst);
        char plc_ver[80] = "--";
        if (plant_data_lock(10)) {
            const plant_data_t *pd = plant_data_get();
            if (pd->plc_ota.version[0]) {
                snprintf(plc_ver, sizeof(plc_ver), "%s (%s)",
                         pd->plc_ota.version,
                         pd->plc_ota.partition[0] ? pd->plc_ota.partition : "ota_0");
            }
            plant_data_unlock();
        }
        make_static_field(fields, "Прошивка HMI (ESP32-P4)",
                          hst.running_version[0] ? hst.running_version : "v1.0.0");
        make_static_field(fields, "Прошивка ПЛК (ESP32-S3)", plc_ver);
        make_static_field(fields, "Графическое ядро LVGL", "9.2.2 (MIPI DSI 1280x800)");
        make_static_field(fields, "Веб-пусконаладка (mDNS)", "http://ro-plant.local / http://ro-hmi.local");
    }

    if (plant_data_lock(10)) {
        refresh_fields(w, plant_data_get());
        plant_data_unlock();
    }
}

static void apply_nav_style(settings_widgets_t *w)
{
    for (int i = 0; i < CATEGORY_COUNT; i++) {
        if (!w->nav_btn[i]) continue;
        bool active = i == (int)w->current_cat;
        lv_obj_set_style_bg_color(w->nav_btn[i],
            active ? ui_token_accent_mute() : ui_token_bg_card(), 0);
        lv_obj_t *label = lv_obj_get_child(w->nav_btn[i], 0);
        if (label) {
            lv_obj_set_style_text_color(label,
                active ? ui_token_accent() : ui_token_text_primary(), 0);
        }
    }
}

static void nav_btn_event_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    lv_obj_t *btn = lv_event_get_target(e);
    lv_obj_t *p = lv_obj_get_parent(btn);
    while (p && lv_obj_get_user_data(p) == NULL) p = lv_obj_get_parent(p);
    if (!p) return;
    settings_widgets_t *w = lv_obj_get_user_data(p);
    if (!w) return;

    w->current_cat = (settings_category_t)idx;
    apply_nav_style(w);
    rebuild_panel_content(w);
}

lv_obj_t *scr_settings_create(lv_obj_t *parent)
{
    lv_obj_t *root = lv_obj_create(parent);
    lv_obj_set_size(root, UI_SCREEN_W, UI_CONTENT_H);
    lv_obj_set_pos(root, 0, 0);
    lv_obj_set_style_bg_color(root, ui_token_bg_base(), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(root, 0, 0);
    lv_obj_set_style_pad_all(root, 0, 0);
    lv_obj_remove_flag(root, LV_OBJ_FLAG_SCROLLABLE);

    settings_widgets_t *w = lv_malloc_zeroed(sizeof(*w));
    if (!w) return root;
    s_active_widgets = w;
    lv_obj_set_user_data(root, w);
    lv_obj_add_event_cb(root, widgets_free_cb, LV_EVENT_DELETE, NULL);

    lv_obj_t *nav = lv_obj_create(root);
    lv_obj_set_pos(nav, PAGE_PAD, PAGE_PAD);
    lv_obj_set_size(nav, NAV_W, INNER_H);
    lv_obj_set_style_bg_color(nav, ui_token_bg_card(), 0);
    lv_obj_set_style_bg_opa(nav, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(nav, ui_token_border(), 0);
    lv_obj_set_style_border_width(nav, 1, 0);
    lv_obj_set_style_radius(nav, UI_RADIUS_LG, 0);
    lv_obj_set_style_pad_all(nav, UI_GAP_SM, 0);
    lv_obj_set_flex_flow(nav, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(nav, 4, 0);
    lv_obj_remove_flag(nav, LV_OBJ_FLAG_SCROLLABLE);

    for (int i = 0; i < CATEGORY_COUNT; i++) {
        lv_obj_t *btn = lv_obj_create(nav);
        lv_obj_set_size(btn, LV_PCT(100), 48);
        lv_obj_set_style_bg_color(btn, ui_token_bg_card(), 0);
        lv_obj_set_style_radius(btn, UI_RADIUS_MD, 0);
        lv_obj_set_style_pad_hor(btn, UI_GAP_MD, 0);
        lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(btn, nav_btn_event_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_remove_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
        w->nav_btn[i] = btn;

        lv_obj_t *label = lv_label_create(btn);
        lv_label_set_text(label, CATEGORIES[i].name);
        lv_obj_set_style_text_color(label, ui_token_text_primary(), 0);
        lv_obj_set_style_text_font(label, UI_FONT_MD, 0);
        lv_obj_align(label, LV_ALIGN_LEFT_MID, 0, 0);
    }

    lv_obj_t *card = lv_obj_create(root);
    lv_obj_set_pos(card, PAGE_PAD + NAV_W + COL_GAP, PAGE_PAD);
    lv_obj_set_size(card, PANEL_W, INNER_H);
    lv_obj_set_style_bg_color(card, ui_token_bg_card(), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(card, ui_token_border(), 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_radius(card, UI_RADIUS_LG, 0);
    lv_obj_set_style_pad_all(card, UI_GAP_LG, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(card, UI_GAP_SM, 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *header = lv_obj_create(card);
    lv_obj_set_size(header, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(header, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(header, 0, 0);
    lv_obj_set_style_pad_all(header, 0, 0);
    lv_obj_set_flex_flow(header, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(header, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(header, LV_OBJ_FLAG_SCROLLABLE);

    w->title_label = lv_label_create(header);
    lv_obj_set_style_text_color(w->title_label, ui_token_text_primary(), 0);
    lv_obj_set_style_text_font(w->title_label, UI_FONT_LG, 0);
    w->badge = lv_label_create(header);
    lv_label_set_text(w->badge, "");
    lv_obj_set_style_text_color(w->badge, ui_token_text_secondary(), 0);
    lv_obj_set_style_text_font(w->badge, UI_FONT_XS, 0);

    w->panel = lv_obj_create(card);
    lv_obj_set_size(w->panel, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(w->panel, 1);
    lv_obj_set_style_bg_opa(w->panel, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(w->panel, 0, 0);
    lv_obj_set_style_pad_all(w->panel, 0, 0);
    lv_obj_set_flex_flow(w->panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_remove_flag(w->panel, LV_OBJ_FLAG_SCROLLABLE);

    w->current_cat = CAT_PRESSURE;
    apply_nav_style(w);
    rebuild_panel_content(w);
    return root;
}

void scr_settings_update(lv_obj_t *container, const plant_data_t *data, uint32_t dirty)
{
    (void)dirty;
    if (!container || !data) return;
    settings_widgets_t *w = lv_obj_get_user_data(container);
    if (!w) return;

    if (data->settings_pending &&
        (int64_t)lv_tick_get() - data->settings_pending_since_ms > ACK_TIMEOUT_MS) {
        /* ui_main уже держит plant_data_lock: повторный захват запрещён. */
        plant_data_t *mutable = plant_data_get_mutable();
        mutable->settings_error |= data->settings_pending;
        mutable->settings_pending = 0;
        mutable->dirty_flags |= DIRTY_SETTINGS;
        data = plant_data_get();
    }

    refresh_fields(w, data);

    if (data->settings_error) {
        lv_label_set_text(w->badge, "Ошибка применения");
    } else if (data->settings_pending) {
        lv_label_set_text(w->badge, "Ожидание подтверждения...");
    } else {
        if (w->previous_pending) lv_label_set_text(w->badge, "Применено");
        w->previous_pending = 0;
    }
    w->previous_pending = data->settings_pending;
}
