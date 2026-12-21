/*
 * lvgl_preview.c -- Entry point for LVGL Live Preview extension
 *
 * Provides lvgl_live_preview_init() and stub implementations
 * for all ESP-IDF dependencies (plant_data, alarm_ring, mqtt, etc.)
 *
 * Press Ctrl+Shift+L in VSCode to launch the preview.
 */

#ifdef LVGL_LIVE_PREVIEW

#include "lvgl.h"
#include "ui_main.h"
#include "ui_theme.h"
#include "ui_tokens.h"
#include "ui_common.h"
#include "ui_statusbar.h"
#include "ui_tabbar.h"
#include "ui_fonts.h"
#include "lang.h"
#include "plant_data.h"
#include "hmi_config.h"
#include "alarm_ring.h"
#include "mqtt_app.h"
#include "eth_init.h"
#include "ota_hmi.h"

/* Screen headers */
#include "scr_mnemonic.h"
#include "scr_parameters.h"
#include "scr_washing.h"
#include "scr_alarms.h"
#include "scr_settings.h"
#include "scr_diagnostics.h"

#include <stdio.h>
#include <string.h>
#include <math.h>

/* ================================================================
 *  Stub: plant_data (mock sensor values, no FreeRTOS mutex)
 * ================================================================ */

static plant_data_t s_preview_data;

void plant_data_init(void)
{
    memset(&s_preview_data, 0, sizeof(s_preview_data));

    /* State: running in AUTO mode */
    s_preview_data.state    = PLANT_STATE_AUTO;
    s_preview_data.auto_sub = AUTO_SUB_RUNNING;

    /* Digital I/O: NC-уровни с водой, E-STOP снят и все 3 контактора активны.
     * Полные ёмкости не установлены: DI3/DI4 = 0. */
    s_preview_data.di      = 0xF3;  /* 1111 0011 */
    s_preview_data.do_bits = 0x07;  /* pump1 + pump2 + pump3 */

    /* Pressure P1..P4 (bar) */
    s_preview_data.pressure[0] = (analog_channel_t){ 3.21f, false };
    s_preview_data.pressure[1] = (analog_channel_t){ 2.85f, false };
    s_preview_data.pressure[2] = (analog_channel_t){25.50f, false };
    s_preview_data.pressure[3] = (analog_channel_t){ 5.12f, false };

    /* Temperature */
    s_preview_data.temperature = (analog_channel_t){ 24.5f, false };

    /* Flow Q1..Q4 (m3/h) */
    s_preview_data.flow[0] = (flow_channel_t){ 1.50f, 1234.5f, true };
    s_preview_data.flow[1] = (flow_channel_t){ 1.80f,  987.2f, true };
    s_preview_data.flow[2] = (flow_channel_t){ 2.10f, 2345.6f, true };
    s_preview_data.flow[3] = (flow_channel_t){ 0.35f,  456.7f, true };

    /* Conductivity S1..S3 (-100Т, uS/cm): FEED, PERM1, PERM2 */
    s_preview_data.conductivity[0] = (cond_channel_t){ 450.0f, 24.5f, true };
    s_preview_data.conductivity[1] = (cond_channel_t){  12.3f, 24.8f, true };
    s_preview_data.conductivity[2] = (cond_channel_t){   4.2f, 25.0f, true };

    /* Calculated telemetry */
    s_preview_data.telemetry = (telemetry_t){
        .filter_dp    = 0.42f,
        .stage1_feed  = 3.30f,
        .recovery2    = 75.0f,
        .recovery_sys = 72.5f,
        .sel1         = 97.3f,
        .sel2         = 98.1f,
    };

    /* Subsystems */
    s_preview_data.doser = (doser_status_t){ DOSER_STATE_RUNNING, true };
    s_preview_data.mqtt_connected = true;
    s_preview_data.controller_online = true;

    /* Diagnostics */
    s_preview_data.diagnostics = (diagnostics_t){
        .heap_free      = 180000,
        .heap_min       = 120000,
        .uptime_s       = 86400 + 3661,  /* 1d 1h 1m 1s */
        .stack_modbus   = 2048,
        .stack_io       = 1536,
        .stack_process  = 2560,
        .stack_watchdog = 1024,
        .stack_mqtt     = 3072,
        .modbus_count   = 5,
        .modbus_addr    = { 1, 2, 10, 11, 20 },
        .modbus_online  = { true, true, true, true, true },
        .modbus_errors  = { 0, 1, 0, 0, 0 },
    };
    s_preview_data.mains_power = (power_meter_data_t){
        .ua = 230.5f, .ub = 229.8f, .uc = 231.2f,
        .ia = 4.21f,  .ib = 4.15f,  .ic = 4.30f,
        .pa = 950.0f, .pb = 935.0f, .pc = 975.0f,
        .p_total      = 2860.0f,
        .energy_total = 158.42f,
        .ea = 52.80f, .eb = 52.10f, .ec = 53.52f,
        .pf           = 0.98f,
        .freq         = 50.0f,
        .temp         = 38.0f,
        .alarm_flags  = 0,
        .relay        = true,
        .online       = true,
    };
    s_preview_data.plc_ota = (plc_ota_info_t){
        .version   = "v2.1.0",
        .partition = "ota_0",
        .state     = "idle",
        .error     = "",
        .ip        = "192.168.88.20",
        .progress  = 0,
        .allowed   = false, /* PLANT_STATE_AUTO в превью */
        .known     = true,
    };

    /* Default settings */
    s_preview_data.set_pressure = (settings_pressure_t){
        .p1_max = 5.5f, .p3_max = 35.0f,
        .p4_max = 8.0f, .filter_dp_warn = 1.0f,
    };
    s_preview_data.set_doser = (settings_doser_t){
        .run_time_min = 5, .cycle_time_min = 60,
    };
    s_preview_data.set_washing = (settings_washing_t){
        .target_temp_C = 35.0f, .max_temp_C = 40.0f,
        .t_overshoot_C = 45.0f, .hysteresis_C = 2.0f,
        .heat_timeout_min = 30, .supply_time_min = 20, .drain_time_min = 5,
        .doser_time_s = 60,
    };
    s_preview_data.set_timeouts = (settings_timeouts_t){
        .pump_confirm_ms = 3000, .pump_ramp_ms = 15000, .step_timeout_s = 60,
    };
}

bool plant_data_lock(uint32_t timeout_ms)
{
    (void)timeout_ms;
    return true;
}

void plant_data_unlock(void) { }

const plant_data_t *plant_data_get(void)
{
    return &s_preview_data;
}

plant_data_t *plant_data_get_mutable(void)
{
    return &s_preview_data;
}

uint32_t plant_data_get_and_clear_dirty(void) { return ~0u; }

/* Setters (no-op in preview) */
void plant_data_set_state(plant_state_t s, auto_sub_state_t a,
                          wash_sub_state_t w, uint32_t f)
{ (void)s; (void)a; (void)w; (void)f; }

void plant_data_set_io(uint8_t di, uint8_t d)
{ (void)di; (void)d; }

void plant_data_set_pressure(int i, float v, bool f)
{ (void)i; (void)v; (void)f; }

void plant_data_set_temperature(float v, bool f)
{ (void)v; (void)f; }

void plant_data_set_flow(int i, float fl, float vol, bool ok)
{ (void)i; (void)fl; (void)vol; (void)ok; }

void plant_data_set_conductivity(int i, float c, float t, bool ok)
{ (void)i; (void)c; (void)t; (void)ok; }

void plant_data_set_telemetry(const telemetry_t *t)   { (void)t; }
void plant_data_set_interlocks(uint32_t f, bool e, bool w)
{ (void)f; (void)e; (void)w; }

void plant_data_set_doser(doser_state_t s, bool e)
{ (void)s; (void)e; }

void plant_data_set_diagnostics(const diagnostics_t *d) { (void)d; }
void plant_data_set_plc_ota(const plc_ota_info_t *o) { (void)o; }
void plant_data_set_mqtt_status(bool c) { s_preview_data.mqtt_connected = c; }
void plant_data_set_controller_online(bool online) { s_preview_data.controller_online = online; }

void plant_data_set_mains_power(const power_meter_data_t *d)
{
    if (d) s_preview_data.mains_power = *d;
}

power_meter_data_t plant_data_get_mains_power(void)
{
    return s_preview_data.mains_power;
}

/* NVS save stubs (no-op in preview) */
void plant_data_save_settings_pressure(const settings_pressure_t *s)
{
    if (s) s_preview_data.set_pressure = *s;
}
void plant_data_save_settings_doser(const settings_doser_t *s)
{
    if (s) s_preview_data.set_doser = *s;
}
void plant_data_save_settings_washing(const settings_washing_t *s)
{
    if (s) s_preview_data.set_washing = *s;
}
void plant_data_save_settings_timeouts(const settings_timeouts_t *s)
{
    if (s) s_preview_data.set_timeouts = *s;
}

void plant_data_settings_begin(uint32_t section_mask)
{
    s_preview_data.settings_pending |= section_mask & SETTINGS_ALL;
    s_preview_data.settings_error &= ~(section_mask & SETTINGS_ALL);
    s_preview_data.settings_pending_since_ms = lv_tick_get();
}
void plant_data_settings_confirm(uint32_t section_mask)
{
    s_preview_data.settings_pending &= ~(section_mask & SETTINGS_ALL);
    s_preview_data.settings_error &= ~(section_mask & SETTINGS_ALL);
}
void plant_data_settings_error(uint32_t section_mask)
{
    s_preview_data.settings_pending &= ~(section_mask & SETTINGS_ALL);
    s_preview_data.settings_error |= section_mask & SETTINGS_ALL;
}

/* ================================================================
 *  Stub: alarm_ring (static mock alarms)
 * ================================================================ */

static alarm_entry_t s_mock_alarms[] = {
    { 1, 1000, ALARM_CAT_WARNING,  "FILTER_DP", 1.2f, true  },
    { 2,  900, ALARM_CAT_ALARM,    "P3_HIGH",       36.5f, true  },
    { 3,  800, ALARM_CAT_INFO,     "MQTT_RECONNECT",  NAN, false },
};

void alarm_ring_init(void) { }
void alarm_ring_push(const alarm_entry_t *e) { (void)e; }

int alarm_ring_get_active(alarm_entry_t *out, int max_count)
{
    int n = 0;
    for (int i = 0; i < 3 && n < max_count; i++) {
        if (s_mock_alarms[i].active) out[n++] = s_mock_alarms[i];
    }
    return n;
}

int alarm_ring_get_history(alarm_entry_t *out, int max_count)
{
    int n = (max_count < 3) ? max_count : 3;
    for (int i = 0; i < n; i++) out[i] = s_mock_alarms[i];
    return n;
}

int alarm_ring_active_count(void) { return 2; }
alarm_category_t alarm_ring_worst_active(void) { return ALARM_CAT_ALARM; }
uint32_t alarm_ring_generation(void) { return 1; }
void alarm_ring_clear(void) { }

/* ================================================================
 *  Stub: MQTT publish functions (no-op in preview)
 * ================================================================ */

bool plant_data_get_controller_online(void)       { return s_preview_data.controller_online; }
bool mqtt_client_is_connected(void)              { return s_preview_data.mqtt_connected; }
esp_err_t mqtt_publish_mode_cmd(const char *cmd)
{
    if (!cmd) return 1;
    if (strcmp(cmd, "stop") == 0) {
        s_preview_data.state = PLANT_STATE_IDLE;
        s_preview_data.auto_sub = AUTO_SUB_NONE;
        s_preview_data.wash_sub = WASH_SUB_NONE;
        s_preview_data.do_bits = 0x00;
    } else if (strcmp(cmd, "start_auto") == 0) {
        s_preview_data.state = PLANT_STATE_AUTO;
        s_preview_data.auto_sub = AUTO_SUB_RUNNING;
        s_preview_data.do_bits = DO_PUMP1 | DO_PUMP2 | DO_PUMP3;
    } else if (strcmp(cmd, "set_manual") == 0) {
        s_preview_data.state = PLANT_STATE_MANUAL;
        s_preview_data.auto_sub = AUTO_SUB_NONE;
        s_preview_data.wash_sub = WASH_SUB_NONE;
        s_preview_data.do_bits = 0x00;
    } else if (strcmp(cmd, "start_washing") == 0) {
        s_preview_data.state = PLANT_STATE_WASHING;
        s_preview_data.wash_sub = WASH_SUB_WAIT_HEAT;
        s_preview_data.do_bits = 0x00;
    } else if (strcmp(cmd, "confirm_wash") == 0 && s_preview_data.state == PLANT_STATE_WASHING) {
        if (s_preview_data.wash_sub == WASH_SUB_WAIT_HEAT) {
            s_preview_data.wash_sub = WASH_SUB_HEATING;
            s_preview_data.do_bits = DO_PUMP1 | DO_HEATER | DO_DOSER;
        } else if (s_preview_data.wash_sub == WASH_SUB_WAIT_SUPPLY) {
            s_preview_data.wash_sub = WASH_SUB_SUPPLY;
            s_preview_data.do_bits = DO_PUMP1 | DO_HEATER;
        } else if (s_preview_data.wash_sub == WASH_SUB_WAIT_DRAIN) {
            s_preview_data.wash_sub = WASH_SUB_DRAIN;
            s_preview_data.do_bits = DO_PUMP1;
        }
    } else if (strcmp(cmd, "reset_fault") == 0) {
        s_preview_data.state = PLANT_STATE_IDLE;
        s_preview_data.fault_flags = 0;
    }
    return 0;
}
esp_err_t mqtt_publish_pump_mask(uint8_t mask)
{
    if (s_preview_data.state == PLANT_STATE_MANUAL) {
        s_preview_data.do_bits = mask;
    }
    return 0;
}
esp_err_t mqtt_publish_doser_enable(bool en)
{
    s_preview_data.doser.enabled = en;
    s_preview_data.doser.state = en ? DOSER_STATE_RUNNING : DOSER_STATE_OFF;
    return 0;
}
esp_err_t mqtt_publish_heater(bool on)
{
    if (s_preview_data.state == PLANT_STATE_MANUAL) {
        if (on) s_preview_data.do_bits |= DO_HEATER;
        else    s_preview_data.do_bits &= ~DO_HEATER;
    }
    return 0;
}
esp_err_t mqtt_publish_sync_request(void)         { return 0; }
esp_err_t mqtt_publish_silence(void)              { return 0; }
esp_err_t mqtt_publish_plc_ota_cmd(const char *u) { (void)u; return 0; }
esp_err_t mqtt_client_reconnect(void)             { return 0; }

/* ================================================================
 *  Stub: hmi_config (NVS network config in simulator)
 * ================================================================ */

static hmi_net_config_t s_sim_net_cfg = {
    .broker_uri  = "mqtt://192.168.88.10:1883",
    .username    = "ro_hmi",
    .password    = "ro_hmi_secret",
    .hmi_ota_url = "http://192.168.88.10:8088/ro_hmi.bin",
    .plc_ota_url = "http://192.168.88.10:8088/basic.bin",
};

esp_err_t hmi_config_init(void) { return 0; }

void hmi_config_get(hmi_net_config_t *out)
{
    if (out) *out = s_sim_net_cfg;
}

esp_err_t hmi_config_save_mqtt(const char *broker_uri,
                               const char *username,
                               const char *password)
{
    if (!broker_uri || strncmp(broker_uri, "mqtt", 4) != 0) return 1;
    snprintf(s_sim_net_cfg.broker_uri, sizeof(s_sim_net_cfg.broker_uri), "%s", broker_uri);
    if (username) snprintf(s_sim_net_cfg.username, sizeof(s_sim_net_cfg.username), "%s", username);
    if (password && strcmp(password, "***") != 0) {
        snprintf(s_sim_net_cfg.password, sizeof(s_sim_net_cfg.password), "%s", password);
    }
    return 0;
}

esp_err_t hmi_config_save_ota_urls(const char *hmi_ota_url,
                                   const char *plc_ota_url)
{
    if (hmi_ota_url && hmi_ota_url[0]) {
        snprintf(s_sim_net_cfg.hmi_ota_url, sizeof(s_sim_net_cfg.hmi_ota_url), "%s", hmi_ota_url);
    }
    if (plc_ota_url && plc_ota_url[0]) {
        snprintf(s_sim_net_cfg.plc_ota_url, sizeof(s_sim_net_cfg.plc_ota_url), "%s", plc_ota_url);
    }
    return 0;
}

/* ================================================================
 *  Stub: Ethernet & HMI OTA (for SDL2 simulator / LVGL preview)
 * ================================================================ */

void eth_get_ip_str(char *buf, size_t len)
{
    if (buf && len > 0) snprintf(buf, len, "192.168.88.21");
}

void ota_hmi_get_status(hmi_ota_status_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->state = HMI_OTA_IDLE;
    out->rollback_available = true;
    snprintf(out->running_version, sizeof(out->running_version), "v2.1.0");
    snprintf(out->running_partition, sizeof(out->running_partition), "ota_0");
    snprintf(out->next_partition, sizeof(out->next_partition), "ota_1");
    snprintf(out->build_date, sizeof(out->build_date), "2026-12-21 00:00:00");
}

const char *ota_hmi_state_str(hmi_ota_state_t st)
{
    return (st == HMI_OTA_IDLE) ? "idle" : "pulling";
}

const char *ota_hmi_get_default_plc_url(void)
{
    return "http://192.168.88.10:8088/basic.bin";
}

esp_err_t ota_hmi_start_pull(const char *url, char *err_buf, size_t err_len)
{
    (void)url; (void)err_buf; (void)err_len;
    return 0;
}

esp_err_t ota_hmi_rollback(char *err_buf, size_t err_len)
{
    (void)err_buf; (void)err_len;
    return 0;
}

esp_err_t ota_hmi_confirm_boot(void) { return 0; }

esp_err_t mqtt_publish_settings_pressure(const settings_pressure_t *s)
{
    if (s) s_preview_data.set_pressure = *s;
    plant_data_settings_confirm(SETTINGS_PRESSURE);
    return 0;
}

esp_err_t mqtt_publish_settings_doser(const settings_doser_t *s)
{
    if (s) s_preview_data.set_doser = *s;
    plant_data_settings_confirm(SETTINGS_DOSER);
    return 0;
}

esp_err_t mqtt_publish_settings_washing(const settings_washing_t *s)
{
    if (s) s_preview_data.set_washing = *s;
    plant_data_settings_confirm(SETTINGS_WASHING);
    return 0;
}

esp_err_t mqtt_publish_settings_timeouts(const settings_timeouts_t *s)
{
    if (s) s_preview_data.set_timeouts = *s;
    plant_data_settings_confirm(SETTINGS_TIMEOUTS);
    return 0;
}

/* ================================================================
 *  Screen navigation (simplified version of ui_main.c)
 * ================================================================ */

typedef struct {
    lv_obj_t *(*create)(lv_obj_t *parent);
    void      (*update)(lv_obj_t *container, const plant_data_t *data, uint32_t dirty);
} preview_screen_t;

static const preview_screen_t s_screens[] = {
    { scr_mnemonic_create,    scr_mnemonic_update },
    { scr_parameters_create,  scr_parameters_update },
    { scr_washing_create,     scr_washing_update },
    { scr_alarms_create,      scr_alarms_update },
    { scr_settings_create,    scr_settings_update },
    { scr_diagnostics_create, scr_diagnostics_update },
};

static int       s_current_screen = 0;
static lv_obj_t *s_content        = NULL;
static lv_obj_t *s_statusbar      = NULL;
static lv_obj_t *s_tabbar         = NULL;
static lv_obj_t *s_screen_obj     = NULL;

/* Маппинг screen_id_t (6 экранов) → ui_tab_id_t (4 вкладки tabbar).
 * Для экранов вне tabbar (PARAMETERS, ALARMS) возвращаем UI_TAB_COUNT. */
static ui_tab_id_t screen_to_tab(int screen_id)
{
    switch (screen_id) {
    case SCREEN_MNEMONIC:    return UI_TAB_MAIN;
    case SCREEN_WASHING:     return UI_TAB_WASHING;
    case SCREEN_SETTINGS:    return UI_TAB_SETTINGS;
    case SCREEN_DIAGNOSTICS: return UI_TAB_DEBUG;
    default:                 return UI_TAB_COUNT;
    }
}

static int tab_to_screen(ui_tab_id_t tab)
{
    switch (tab) {
    case UI_TAB_MAIN:     return SCREEN_MNEMONIC;
    case UI_TAB_WASHING:  return SCREEN_WASHING;
    case UI_TAB_SETTINGS: return SCREEN_SETTINGS;
    case UI_TAB_DEBUG:    return SCREEN_DIAGNOSTICS;
    default:              return SCREEN_MNEMONIC;
    }
}

static void preview_switch_screen(int id)
{
    if (id < 0 || id >= SCREEN_COUNT || id == s_current_screen) return;

    if (s_screen_obj) {
        lv_obj_delete(s_screen_obj);
        s_screen_obj = NULL;
    }

    s_current_screen = id;
    s_screen_obj = s_screens[id].create(s_content);

    ui_tab_id_t tab = screen_to_tab(id);
    if (tab != UI_TAB_COUNT) {
        ui_tabbar_set_active(s_tabbar, tab);
    }

    /* Immediately fill with mock data */
    if (s_screens[id].update && s_screen_obj) {
        s_screens[id].update(s_screen_obj, &s_preview_data, ~0u);
    }
}

static void on_tab_select(ui_tab_id_t tab)
{
    preview_switch_screen(tab_to_screen(tab));
}

/* Флаг "нужен rebuild UI после смены темы". Выставляется в
 * on_theme_change (callback из event handler'а), читается в
 * preview_refresh_cb (запускается из lv_timer_handler уже ВНЕ event'а)
 * — так избегаем delete объекта во время обработки его event'а. */
static volatile bool s_theme_rebuild_pending = false;

static void on_theme_change(void)
{
    s_theme_rebuild_pending = true;
}

/* Полный rebuild UI — пересоздаёт statusbar/content/tabbar/текущий
 * экран со свежими цветами активной темы. */
static void rebuild_ui(void)
{
    /* Сохранить идентификатор текущего экрана. */
    int saved_screen = s_current_screen;

    /* Удалить всё. Дети тоже удалятся (s_screen_obj — child s_content). */
    if (s_screen_obj) { lv_obj_delete(s_screen_obj); s_screen_obj = NULL; }
    if (s_content)    { lv_obj_delete(s_content);    s_content = NULL; }
    if (s_tabbar)     { lv_obj_delete(s_tabbar);     s_tabbar = NULL; }
    if (s_statusbar)  { lv_obj_delete(s_statusbar);  s_statusbar = NULL; }

    /* Реинициализация (тот же flow что в lvgl_live_preview_init). */
    ui_theme_init();
    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, ui_token_bg_base(), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);

    s_statusbar = ui_statusbar_create(scr, on_theme_change);

    s_content = lv_obj_create(scr);
    lv_obj_set_size(s_content, UI_SCREEN_W, UI_CONTENT_H);
    lv_obj_set_pos(s_content, 0, UI_STATUSBAR_H);
    lv_obj_set_style_bg_color(s_content, ui_token_bg_base(), 0);
    lv_obj_set_style_bg_opa(s_content, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_content, 0, 0);
    lv_obj_set_style_border_width(s_content, 0, 0);
    lv_obj_set_style_pad_all(s_content, 0, 0);
    lv_obj_remove_flag(s_content, LV_OBJ_FLAG_SCROLLABLE);

    s_tabbar = ui_tabbar_create(scr, on_tab_select);

    /* Восстановить экран. */
    s_current_screen = saved_screen;
    s_screen_obj = s_screens[saved_screen].create(s_content);
    ui_tab_id_t tab = screen_to_tab(saved_screen);
    if (tab != UI_TAB_COUNT) ui_tabbar_set_active(s_tabbar, tab);

    /* Заполнить mock-данными. */
    ui_statusbar_update(s_statusbar, &s_preview_data);
    if (s_screens[saved_screen].update && s_screen_obj) {
        s_screens[saved_screen].update(s_screen_obj, &s_preview_data, ~0u);
    }
}

static void preview_refresh_cb(lv_timer_t *timer)
{
    (void)timer;

    /* Если запрошена смена темы — пересоздать UI ПРЕЖДЕ обычного update.
     * К этому моменту event handler уже завершился, объекты безопасно
     * удалять. */
    if (s_theme_rebuild_pending) {
        s_theme_rebuild_pending = false;
        rebuild_ui();
        return;   /* update будет в следующем тике */
    }

    ui_statusbar_update(s_statusbar, &s_preview_data);
    if (s_screens[s_current_screen].update && s_screen_obj) {
        s_screens[s_current_screen].update(s_screen_obj, &s_preview_data, ~0u);
    }
}

/* ================================================================
 *  Entry point for LVGL Live Preview extension
 * ================================================================ */

void lvgl_live_preview_init(void)
{
    /* Initialize subsystems */
    lang_init(LANG_RU);
    plant_data_init();
    alarm_ring_init();

    /* Theme & background — используем новые токены (light по умолчанию). */
    ui_tokens_set_theme(UI_THEME_LIGHT);
    ui_theme_init();
    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, ui_token_bg_base(), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    /* Statusbar (44px top strip) — новый дизайн прототипа. */
    s_statusbar = ui_statusbar_create(scr, on_theme_change);

    /* Content area (1280 × 692). */
    s_content = lv_obj_create(scr);
    lv_obj_set_size(s_content, UI_SCREEN_W, UI_CONTENT_H);
    lv_obj_set_pos(s_content, 0, UI_STATUSBAR_H);
    lv_obj_set_style_bg_color(s_content, ui_token_bg_base(), 0);
    lv_obj_set_style_bg_opa(s_content, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_content, 0, 0);
    lv_obj_set_style_border_width(s_content, 0, 0);
    lv_obj_set_style_pad_all(s_content, 0, 0);
    lv_obj_remove_flag(s_content, LV_OBJ_FLAG_SCROLLABLE);

    /* Tabbar (64px bottom) — 4 вкладки MVP. */
    s_tabbar = ui_tabbar_create(scr, on_tab_select);

    /* Создание стартового экрана — мнемосхема. */
    s_current_screen = SCREEN_MNEMONIC;
    s_screen_obj = s_screens[SCREEN_MNEMONIC].create(s_content);
    ui_tabbar_set_active(s_tabbar, UI_TAB_MAIN);

    /* Заполнить mock-данными сразу. */
    ui_statusbar_update(s_statusbar, &s_preview_data);
    s_screens[SCREEN_MNEMONIC].update(s_screen_obj, &s_preview_data, ~0u);

    /* Periodic refresh (250 ms, как на реальном HMI). */
    lv_timer_create(preview_refresh_cb, 250, NULL);
}

#endif /* LVGL_LIVE_PREVIEW */
