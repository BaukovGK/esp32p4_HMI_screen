/**
 * @file ui_equipment_modal.c
 * @brief Equipment details built only from live plant_data and static metadata.
 */
#include "ui_equipment_modal.h"
#include "ui_modal.h"
#include "ui_tokens.h"
#include "ui_fonts.h"
#include "ui_events.h"
#include "plant_data.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

static const char *modal_state_label(ui_modal_state_t s)
{
    switch (s) {
    case UI_MODAL_STATE_OK:      return "НОРМА";
    case UI_MODAL_STATE_WARN:    return "ПРЕДУПРЕЖДЕНИЕ";
    case UI_MODAL_STATE_DANGER:  return "АВАРИЯ";
    case UI_MODAL_STATE_OFFLINE: return "НЕТ ДАННЫХ";
    default: return "?";
    }
}

/** Строка с интерактивным переключателем lv_switch (для ручного режима и дозатора). */
static void add_switch_row(lv_obj_t *section, const char *title_txt,
                           const char *sub_txt, bool checked, bool enabled,
                           lv_event_cb_t cb, void *user_data)
{
    lv_obj_t *row = lv_obj_create(section);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_ver(row, 4, 0);
    lv_obj_set_style_pad_hor(row, 0, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *col = lv_obj_create(row);
    lv_obj_set_size(col, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(col, 1);
    lv_obj_set_style_bg_opa(col, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(col, 0, 0);
    lv_obj_set_style_pad_all(col, 0, 0);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(col, 2, 0);
    lv_obj_remove_flag(col, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *l1 = lv_label_create(col);
    lv_label_set_text(l1, title_txt);
    lv_obj_set_style_text_color(l1, ui_token_text_primary(), 0);
    lv_obj_set_style_text_font(l1, UI_FONT_SM, 0);

    if (sub_txt && sub_txt[0]) {
        lv_obj_t *l2 = lv_label_create(col);
        lv_label_set_text(l2, sub_txt);
        lv_obj_set_style_text_color(l2, ui_token_text_muted(), 0);
        lv_obj_set_style_text_font(l2, UI_FONT_XS, 0);
    }

    lv_obj_t *sw = lv_switch_create(row);
    lv_obj_set_size(sw, 56, 30);
    if (checked) lv_obj_add_state(sw, LV_STATE_CHECKED);
    if (!enabled) lv_obj_add_state(sw, LV_STATE_DISABLED);
    if (cb) lv_obj_add_event_cb(sw, cb, LV_EVENT_VALUE_CHANGED, user_data);
}

static void render_filter_modal(const plant_data_t *data)
{
    lv_obj_t *body = ui_modal_open("Фильтр", "5 мкм картридж");
    if (!body) return;

    lv_obj_t *s1 = ui_modal_add_section(body, "dP - перепад давления (P1 - P2)");
    float dp = data->telemetry.filter_dp;
    float warn = data->set_pressure.filter_dp_warn;
    ui_modal_state_t state = isnan(dp) ? UI_MODAL_STATE_OFFLINE
                                      : (dp >= warn ? UI_MODAL_STATE_WARN : UI_MODAL_STATE_OK);
    char value[32];
    if (isnan(dp)) snprintf(value, sizeof(value), "--");
    else           snprintf(value, sizeof(value), "%.2f", dp);
    ui_modal_add_current_value(s1, value, "bar", state, modal_state_label(state));

    char buf[64];
    snprintf(buf, sizeof(buf), "< %.2f bar", warn);
    ui_modal_add_prop_row(s1, "Норма", buf);
    snprintf(buf, sizeof(buf), ">= %.2f bar", warn);
    ui_modal_add_prop_row(s1, "Предупреждение (засорение)", buf);

    lv_obj_t *s2 = ui_modal_add_section(body, "Наработка картриджа");
    ui_modal_add_prop_row(s2, "Использовано", "--");
    ui_modal_add_prop_row(s2, "До замены", "--");
    ui_modal_add_prop_row(s2, "Установлен", "--");
}

typedef struct {
    const char *id;
    const char *name;
    const char *subtitle;
    const char *model;
    const char *rated_q;
    const char *rated_p;
    uint8_t do_mask;
    uint8_t di_mask;
    int do_bit;
} pump_meta_t;

static const pump_meta_t PUMP_META[] = {
    {
        .id = "pump-pre", .name = "Насос подачи / химмойки",
        .subtitle = "RO1 / DI6", .model = "Grundfos CR 3-4",
        .rated_q = "4 m3/h", .rated_p = "4 bar",
        .do_mask = DO_PUMP1, .di_mask = DI_PUMP1_CONF, .do_bit = 0,
    },
    {
        .id = "pump-st1", .name = "Насос ВД 1-й ступени",
        .subtitle = "RO2 / DI7", .model = "Grundfos BMG 4-15",
        .rated_q = "4 m3/h", .rated_p = "30 bar",
        .do_mask = DO_PUMP2, .di_mask = DI_PUMP2_CONF, .do_bit = 1,
    },
    {
        .id = "pump-st2", .name = "Насос 2-й ступени",
        .subtitle = "RO3 / DI8", .model = "Grundfos CRN 5-12",
        .rated_q = "2.5 m3/h", .rated_p = "8 bar",
        .do_mask = DO_PUMP3, .di_mask = DI_PUMP3_CONF, .do_bit = 2,
    },
};

static const pump_meta_t *find_pump(const char *id)
{
    for (size_t i = 0; i < sizeof(PUMP_META) / sizeof(PUMP_META[0]); i++) {
        if (strcmp(PUMP_META[i].id, id) == 0) return &PUMP_META[i];
    }
    return NULL;
}

static void render_pump_modal(const pump_meta_t *meta, const plant_data_t *data)
{
    char title[128];
    snprintf(title, sizeof(title), "%s", meta->name);
    char subtitle[96];
    snprintf(subtitle, sizeof(subtitle), "%s / %s", meta->subtitle, meta->model);
    lv_obj_t *body = ui_modal_open(title, subtitle);
    if (!body) return;

    const char *state_text = "ОСТАНОВЛЕН";
    ui_modal_state_t state = UI_MODAL_STATE_OFFLINE;
    if (data->state == PLANT_STATE_FAULT) {
        state_text = "АВАРИЯ";
        state = UI_MODAL_STATE_DANGER;
    } else if (data->do_bits & meta->do_mask) {
        if (data->di & meta->di_mask) {
            state_text = "РАБОТАЕТ";
            state = UI_MODAL_STATE_OK;
        } else {
            state_text = "ПУСК";
            state = UI_MODAL_STATE_WARN;
        }
    }

    lv_obj_t *s1 = ui_modal_add_section(body, "Состояние");
    ui_modal_add_current_value(s1, state_text, NULL, state, NULL);

    lv_obj_t *s_ctrl = ui_modal_add_section(body, "Ручное управление");
    bool is_manual = (data->state == PLANT_STATE_MANUAL);
    add_switch_row(s_ctrl,
                   meta->name,
                   is_manual ? "Режим MANUAL активен" : "Доступно только в режиме MANUAL",
                   (data->do_bits & meta->do_mask) != 0,
                   is_manual,
                   ui_evt_pump_toggle,
                   (void *)(intptr_t)meta->do_bit);

    lv_obj_t *s2 = ui_modal_add_section(body, "Время работы");
    ui_modal_add_prop_row(s2, "В текущем цикле", "--");
    ui_modal_add_prop_row(s2, "Запуск цикла", "--");
    ui_modal_add_prop_row(s2, "Общая наработка", "--");
    ui_modal_add_prop_row(s2, "Количество пусков", "--");

    lv_obj_t *s3 = ui_modal_add_section(body, "Характеристики");
    ui_modal_add_prop_row(s3, "Модель", meta->model);
    ui_modal_add_prop_row(s3, "Q ном", meta->rated_q);
    ui_modal_add_prop_row(s3, "P ном", meta->rated_p);
}

typedef struct {
    const char *id;
    const char *name;
    const char *subtitle;
    const char *type_name;
    bool stage2;
} membrane_meta_t;

static const membrane_meta_t MEMBRANE_META[] = {
    {
        .id = "membrane-1", .name = "Мембрана 1-й ступени",
        .subtitle = "2 элемента 4040", .type_name = "RO модуль (BW)", .stage2 = false,
    },
    {
        .id = "membrane-2", .name = "Мембрана 2-й ступени",
        .subtitle = "2 элемента 4040", .type_name = "RO модуль (BW)", .stage2 = true,
    },
};

static const membrane_meta_t *find_membrane(const char *id)
{
    for (size_t i = 0; i < sizeof(MEMBRANE_META) / sizeof(MEMBRANE_META[0]); i++) {
        if (strcmp(MEMBRANE_META[i].id, id) == 0) return &MEMBRANE_META[i];
    }
    return NULL;
}

static void render_membrane_modal(const membrane_meta_t *meta, const plant_data_t *data)
{
    lv_obj_t *body = ui_modal_open(meta->name, meta->subtitle);
    if (!body) return;

    float selectivity = meta->stage2 ? data->telemetry.sel2 : data->telemetry.sel1;
    ui_modal_state_t state = isnan(selectivity) ? UI_MODAL_STATE_OFFLINE
        : (selectivity < 90.0f ? UI_MODAL_STATE_DANGER
                              : (selectivity < 95.0f ? UI_MODAL_STATE_WARN : UI_MODAL_STATE_OK));

    lv_obj_t *s1 = ui_modal_add_section(body, "Селективность (NaCl rejection)");
    char value[32];
    if (isnan(selectivity)) snprintf(value, sizeof(value), "--");
    else                    snprintf(value, sizeof(value), "%.1f", selectivity);
    ui_modal_add_current_value(s1, value, "%", state, modal_state_label(state));

    lv_obj_t *s2 = ui_modal_add_section(body, "Наработка от последней промывки");
    ui_modal_add_prop_row(s2, "Прошло", "--");
    ui_modal_add_prop_row(s2, "Последняя промывка", "--");
    ui_modal_add_prop_row(s2, "До плановой промывки", "--");

    lv_obj_t *s3 = ui_modal_add_section(body, "Общее время работы");
    ui_modal_add_prop_row(s3, "Наработано", "--");
    ui_modal_add_prop_row(s3, "Ресурс остался", "--");
    ui_modal_add_prop_row(s3, "Тип", meta->type_name);
}

static void render_doser_modal(const plant_data_t *data)
{
    lv_obj_t *body = ui_modal_open("Дозатор реагента (RO5)",
                                   "Антискалант в AUTO / подача реагента химмойки / ручной режим");
    if (!body) return;

    bool ro5_on = (data->do_bits & DO_DOSER) != 0;
    const char *st_txt = ro5_on ? "ПОДАЧА (RO5 ON)"
                                : (data->doser.enabled ? "ОЖИДАНИЕ ЦИКЛА" : "ВЫКЛЮЧЕН");
    ui_modal_state_t st = ro5_on ? UI_MODAL_STATE_OK : UI_MODAL_STATE_OFFLINE;

    lv_obj_t *s1 = ui_modal_add_section(body, "Состояние реле RO5");
    ui_modal_add_current_value(s1, st_txt, NULL, st, NULL);

    lv_obj_t *s2 = ui_modal_add_section(body, "Управление дозатором");
    char auto_sub[96];
    snprintf(auto_sub, sizeof(auto_sub), "Цикл AUTO: %d мин раб. / %d мин период",
             data->set_doser.run_time_min, data->set_doser.cycle_time_min);
    add_switch_row(s2, "Циклическое дозирование в AUTO", auto_sub,
                   data->doser.enabled, true, ui_evt_doser_toggle, NULL);

    bool is_manual = (data->state == PLANT_STATE_MANUAL);
    add_switch_row(s2, "Ручное включение дозатора (RO5)",
                   is_manual ? "Прямое управление реле RO5 в MANUAL"
                             : "Переключите в \"Ручной режим\" для прямого включения RO5",
                   ro5_on, is_manual, ui_evt_pump_toggle, (void *)(intptr_t)4);

    lv_obj_t *s3 = ui_modal_add_section(body, "Подача реагента при химмойке");
    char wash_buf[96];
    snprintf(wash_buf, sizeof(wash_buf), "%d сек (на 1-й стадии нагрева)",
             data->set_washing.doser_time_s);
    ui_modal_add_prop_row(s3, "Порция реагента CIP", wash_buf);
}

static void render_manual_do_modal(const plant_data_t *data)
{
    bool is_manual = (data->state == PLANT_STATE_MANUAL);
    lv_obj_t *body = ui_modal_open(
        "Ручное управление RO1..RO5",
        is_manual ? "Режим MANUAL активен - переключение выходов разрешено"
                  : "Внимание: переключите установку в \"Ручной режим\"");
    if (!body) return;

    lv_obj_t *s1 = ui_modal_add_section(body, "Релейные выходы ПЛК (Waveshare 8DI-8RO)");
    add_switch_row(s1, "RO1 - Насос подачи / химмойки",
                   (data->di & DI_PUMP1_CONF) ? "Контактор DI6: замкнут" : "Контактор DI6: разомкнут",
                   (data->do_bits & DO_PUMP1) != 0, is_manual,
                   ui_evt_pump_toggle, (void *)(intptr_t)0);
    add_switch_row(s1, "RO2 - Насос ВД 1-й ступени",
                   (data->di & DI_PUMP2_CONF) ? "Контактор DI7: замкнут" : "Контактор DI7: разомкнут",
                   (data->do_bits & DO_PUMP2) != 0, is_manual,
                   ui_evt_pump_toggle, (void *)(intptr_t)1);
    add_switch_row(s1, "RO3 - Насос 2-й ступени",
                   (data->di & DI_PUMP3_CONF) ? "Контактор DI8: замкнут" : "Контактор DI8: разомкнут",
                   (data->do_bits & DO_PUMP3) != 0, is_manual,
                   ui_evt_pump_toggle, (void *)(intptr_t)2);
    add_switch_row(s1, "RO4 - Нагреватель раствора (ТЭН)",
                   "Контролируйте температуру по датчику T",
                   (data->do_bits & DO_HEATER) != 0, is_manual,
                   ui_evt_pump_toggle, (void *)(intptr_t)3);
    add_switch_row(s1, "RO5 - Дозатор реагента",
                   "Ручная подача реагента / прокачка линии",
                   (data->do_bits & DO_DOSER) != 0, is_manual,
                   ui_evt_pump_toggle, (void *)(intptr_t)4);
}

void ui_equipment_modal_show(const char *equipment_id)
{
    if (!equipment_id) return;

    plant_data_t data;
    memset(&data, 0, sizeof(data));
    if (!plant_data_lock(10)) return;
    data = *plant_data_get();
    plant_data_unlock();

    if (strcmp(equipment_id, "filter") == 0) {
        render_filter_modal(&data);
        return;
    }
    if (strcmp(equipment_id, "doser") == 0) {
        render_doser_modal(&data);
        return;
    }
    if (strcmp(equipment_id, "manual-do") == 0) {
        render_manual_do_modal(&data);
        return;
    }
    const pump_meta_t *pump = find_pump(equipment_id);
    if (pump) {
        render_pump_modal(pump, &data);
        return;
    }
    const membrane_meta_t *membrane = find_membrane(equipment_id);
    if (membrane) {
        render_membrane_modal(membrane, &data);
    }
}
