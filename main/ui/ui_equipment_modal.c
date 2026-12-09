/**
 * @file ui_equipment_modal.c
 * @brief Equipment details built only from live plant_data and static metadata.
 */
#include "ui_equipment_modal.h"
#include "ui_modal.h"
#include "ui_tokens.h"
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

static void format_value(char *buf, size_t size, float value,
                         int decimals, const char *unit, bool online)
{
    if (!online || isnan(value)) {
        snprintf(buf, size, "—");
    } else {
        snprintf(buf, size, "%.*f %s", decimals, value, unit);
    }
}

static void render_filter_modal(const plant_data_t *data)
{
    lv_obj_t *body = ui_modal_open("Фильтр", "5 мкм картридж");
    if (!body) return;

    lv_obj_t *s1 = ui_modal_add_section(body, "ΔP — перепад давления (P1 − P2)");
    float dp = data->telemetry.filter_dp;
    float warn = data->set_pressure.filter_dp_warn;
    ui_modal_state_t state = isnan(dp) ? UI_MODAL_STATE_OFFLINE
                                      : (dp >= warn ? UI_MODAL_STATE_WARN : UI_MODAL_STATE_OK);
    char value[32];
    if (isnan(dp)) snprintf(value, sizeof(value), "—");
    else           snprintf(value, sizeof(value), "%.2f", dp);
    ui_modal_add_current_value(s1, value, "bar", state, modal_state_label(state));

    char buf[64];
    snprintf(buf, sizeof(buf), "< %.2f bar", warn);
    ui_modal_add_prop_row(s1, "Норма", buf);
    snprintf(buf, sizeof(buf), ">= %.2f bar", warn);
    ui_modal_add_prop_row(s1, "Предупреждение (засорение)", buf);

    lv_obj_t *s2 = ui_modal_add_section(body, "Наработка картриджа");
    ui_modal_add_prop_row(s2, "Использовано", "—");
    ui_modal_add_prop_row(s2, "До замены", "—");
    ui_modal_add_prop_row(s2, "Установлен", "—");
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
    int power_index;
} pump_meta_t;

static const pump_meta_t PUMP_META[] = {
    {
        .id = "pump-pre", .name = "Преднагнетательный насос",
        .subtitle = "RO1 / DI6", .model = "Grundfos CR 3-4",
        .rated_q = "4 m3/h", .rated_p = "4 bar",
        .do_mask = DO_PUMP1, .di_mask = DI_PUMP1_CONF, .power_index = 0,
    },
    {
        .id = "pump-st1", .name = "Насос 1-й ступени",
        .subtitle = "RO2 / DI7", .model = "Grundfos BMG 4-15",
        .rated_q = "4 m3/h", .rated_p = "30 bar",
        .do_mask = DO_PUMP2, .di_mask = DI_PUMP2_CONF, .power_index = 1,
    },
    {
        .id = "pump-st2", .name = "Насос 2-й ступени",
        .subtitle = "RO3 / DI8", .model = "Grundfos CRN 5-12",
        .rated_q = "2.5 m3/h", .rated_p = "8 bar",
        .do_mask = DO_PUMP3, .di_mask = DI_PUMP3_CONF, .power_index = -1,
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

    if (meta->power_index >= 0) {
        const power_meter_data_t *pm = &data->pumps[meta->power_index];
        lv_obj_t *power = ui_modal_add_section(body, "Электропитание (KWS-306L)");
        char value[32];
        format_value(value, sizeof(value), pm->voltage, 1, "V", pm->online);
        ui_modal_add_prop_row(power, "Напряжение", value);
        format_value(value, sizeof(value), pm->current, 2, "A", pm->online);
        ui_modal_add_prop_row(power, "Ток", value);
        format_value(value, sizeof(value), pm->power, 1, "W", pm->online);
        ui_modal_add_prop_row(power, "Мощность", value);
        format_value(value, sizeof(value), pm->energy, 2, "kWh", pm->online);
        ui_modal_add_prop_row(power, "Энергия", value);
        format_value(value, sizeof(value), pm->temperature, 1, "°C", pm->online);
        ui_modal_add_prop_row(power, "Температура", value);
    }

    lv_obj_t *s2 = ui_modal_add_section(body, "Время работы");
    ui_modal_add_prop_row(s2, "В текущем цикле", "—");
    ui_modal_add_prop_row(s2, "Запуск цикла", "—");
    ui_modal_add_prop_row(s2, "Общая наработка", "—");
    ui_modal_add_prop_row(s2, "Количество пусков", "—");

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
    if (isnan(selectivity)) snprintf(value, sizeof(value), "—");
    else                    snprintf(value, sizeof(value), "%.1f", selectivity);
    ui_modal_add_current_value(s1, value, "%", state, modal_state_label(state));

    lv_obj_t *s2 = ui_modal_add_section(body, "Наработка от последней промывки");
    ui_modal_add_prop_row(s2, "Прошло", "—");
    ui_modal_add_prop_row(s2, "Последняя промывка", "—");
    ui_modal_add_prop_row(s2, "До плановой промывки", "—");

    lv_obj_t *s3 = ui_modal_add_section(body, "Общее время работы");
    ui_modal_add_prop_row(s3, "Наработано", "—");
    ui_modal_add_prop_row(s3, "Ресурс остался", "—");
    ui_modal_add_prop_row(s3, "Тип", meta->type_name);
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
