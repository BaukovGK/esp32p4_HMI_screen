/**
 * @file scr_diagnostics.c
 * @brief Экран "Отладка" — переработан под proto/debug.html.
 *
 * Layout (1280×692):
 *   Left log panel (~924 px):
 *     - Header: "Журнал событий"
 *     - Scrollable list of alarm rows (time, msg, badge)
 *   Right column (320 px):
 *     - Card: Диагностика (uptime, heap, MQTT + controller availability)
 *     - Card: Modbus устройства (status by slave address)
 *     - Card: KWS-306L LP/HP (V/A/W/kWh/°C)
 */

#include "scr_diagnostics.h"
#include "ui_tokens.h"
#include "ui_fonts.h"
#include "ui_common.h"   /* ui_fmt_uptime */
#include "lang.h"
#include "alarm_ring.h"
#include "mqtt_app.h"
#include "eth_init.h"
#include "ota_hmi.h"
#include <stdio.h>
#include <string.h>
#include <inttypes.h>
#include <math.h>

#define PAGE_PAD       12
#define COL_GAP        12
#define RIGHT_W        320
#define LEFT_W         (UI_SCREEN_W - 2 * PAGE_PAD - COL_GAP - RIGHT_W)
#define INNER_H        (UI_CONTENT_H - 2 * PAGE_PAD)
#define OTA_CARD_H     100
#define OTA_ARM_MS     4000U

#define MB_DEVICE_COUNT 5
#define POWER_ROW_COUNT 6

typedef struct {
    lv_obj_t *lbl_hmi_fw;
    lv_obj_t *lbl_hmi_ip;
    lv_obj_t *lbl_plc_ip;
    lv_obj_t *lbl_uptime;
    lv_obj_t *lbl_heap_free;
    lv_obj_t *lbl_heap_min;
    lv_obj_t *lbl_mqtt_status;
    lv_obj_t *lbl_controller_status;
    lv_obj_t *lbl_ota_hmi_info;
    lv_obj_t *lbl_ota_plc_info;
    lv_obj_t *bar_ota;
    lv_obj_t *btn_ota_hmi;
    lv_obj_t *lbl_btn_hmi;
    lv_obj_t *btn_ota_plc;
    lv_obj_t *lbl_btn_plc;
    uint32_t  hmi_arm_tick;
    uint32_t  plc_arm_tick;
    lv_obj_t *power_row[POWER_ROW_COUNT];
    lv_obj_t *mb_badge[MB_DEVICE_COUNT];
    lv_obj_t *mb_err[MB_DEVICE_COUNT];
} debug_widgets_t;

static void widgets_free_cb(lv_event_t *e)
{
    void *p = lv_obj_get_user_data(lv_event_get_target(e));
    if (p) lv_free(p);
}

/* ─── helpers ─────────────────────────────────────────────────────── */

static lv_obj_t *make_card(lv_obj_t *parent, int x, int y, int w, int h,
                            const char *title)
{
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_set_pos(card, x, y);
    lv_obj_set_size(card, w, h);
    lv_obj_set_style_bg_color(card, ui_token_bg_card(), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(card, ui_token_border(), 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_radius(card, UI_RADIUS_LG, 0);
    lv_obj_set_style_pad_all(card, UI_GAP_MD, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(card, UI_GAP_XS, 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    if (title) {
        lv_obj_t *t = lv_label_create(card);
        lv_label_set_text(t, title);
        lv_obj_set_style_text_color(t, ui_token_text_muted(), 0);
        lv_obj_set_style_text_font(t, UI_FONT_XS, 0);
        lv_obj_set_style_pad_bottom(t, UI_GAP_XS, 0);
    }
    return card;
}

static lv_obj_t *make_kv_row(lv_obj_t *parent, const char *key,
                              const char *initial)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *k = lv_label_create(row);
    lv_label_set_text(k, key);
    lv_obj_set_style_text_color(k, ui_token_text_secondary(), 0);
    lv_obj_set_style_text_font(k, UI_FONT_SM, 0);

    lv_obj_t *v = lv_label_create(row);
    lv_label_set_text(v, initial ? initial : "--");
    lv_obj_set_style_text_color(v, ui_token_text_primary(), 0);
    lv_obj_set_style_text_font(v, UI_FONT_SM, 0);
    return v;
}

/* ─── alarm row in log panel ──────────────────────────────────────── */

static const char *cat_badge_text(alarm_category_t c)
{
    switch (c) {
    case ALARM_CAT_CRITICAL: return "CRIT";
    case ALARM_CAT_ALARM:    return "ALARM";
    case ALARM_CAT_WARNING:  return "WARN";
    default:                 return "INFO";
    }
}

static lv_color_t cat_color(alarm_category_t c)
{
    switch (c) {
    case ALARM_CAT_CRITICAL:
    case ALARM_CAT_ALARM:   return ui_token_danger();
    case ALARM_CAT_WARNING: return ui_token_warning();
    default:                return ui_token_text_muted();
    }
}

static void add_alarm_row(lv_obj_t *list, const alarm_entry_t *a)
{
    lv_obj_t *row = lv_obj_create(list);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(row, a->active ? ui_token_bg_mute() : ui_token_bg_card(), 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(row, cat_color(a->cat), 0);
    lv_obj_set_style_border_width(row, 3, 0);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_LEFT, 0);
    lv_obj_set_style_radius(row, UI_RADIUS_SM, 0);
    lv_obj_set_style_pad_all(row, UI_GAP_SM, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, UI_GAP_MD, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    /* Time (uptime → HH:MM:SS). */
    char tbuf[12];
    int total_s = (int)a->ts;
    snprintf(tbuf, sizeof(tbuf), "%02d:%02d:%02d",
             (total_s / 3600) % 24, (total_s / 60) % 60, total_s % 60);
    lv_obj_t *time_lbl = lv_label_create(row);
    lv_label_set_text(time_lbl, tbuf);
    lv_obj_set_style_text_color(time_lbl, ui_token_text_muted(), 0);
    lv_obj_set_style_text_font(time_lbl, UI_FONT_XS, 0);
    lv_obj_set_width(time_lbl, 70);

    /* Category + code. */
    char mbuf[80];
    snprintf(mbuf, sizeof(mbuf), "%s - %s", cat_badge_text(a->cat), lang_alarm_text(a->code));
    lv_obj_t *msg = lv_label_create(row);
    lv_label_set_text(msg, mbuf);
    lv_obj_set_style_text_color(msg, ui_token_text_primary(), 0);
    lv_obj_set_style_text_font(msg, UI_FONT_SM, 0);
    lv_obj_set_flex_grow(msg, 1);
    lv_label_set_long_mode(msg, LV_LABEL_LONG_DOT);

    /* Badge. */
    lv_obj_t *badge = lv_obj_create(row);
    lv_obj_set_size(badge, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(badge, cat_color(a->cat), 0);
    lv_obj_set_style_bg_opa(badge, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(badge, 10, 0);
    lv_obj_set_style_border_width(badge, 0, 0);
    lv_obj_set_style_pad_hor(badge, UI_GAP_SM, 0);
    lv_obj_set_style_pad_ver(badge, 2, 0);
    lv_obj_remove_flag(badge, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *bl = lv_label_create(badge);
    lv_label_set_text(bl, cat_badge_text(a->cat));
    lv_obj_set_style_text_color(bl, ui_token_text_inverse(), 0);
    lv_obj_set_style_text_font(bl, UI_FONT_XS, 0);
}

/* ─── modbus row ─────────────────────────────────────────────────── */

static const struct {
    int         addr;
    const char *name;
} MB_DEVICES[MB_DEVICE_COUNT] = {
    {  1, "Waveshare AI 8CH"  },
    {  2, "УРЖ2КМ (расход)"   },
    { 10, "СЛ21-201 (S1,S2)"  },
    { 11, "СЛ21-101 (S3)"     },
    { 20, "KWS-306L (3ф сеть)" },
};

static void create_mb_row(lv_obj_t *parent, int idx, debug_widgets_t *w)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 2, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, UI_GAP_SM, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    char abuf[8];
    snprintf(abuf, sizeof(abuf), "%d", MB_DEVICES[idx].addr);
    lv_obj_t *addr = lv_label_create(row);
    lv_label_set_text(addr, abuf);
    lv_obj_set_style_text_color(addr, ui_token_text_muted(), 0);
    lv_obj_set_style_text_font(addr, UI_FONT_SM, 0);
    lv_obj_set_width(addr, 28);

    lv_obj_t *name = lv_label_create(row);
    lv_label_set_text(name, MB_DEVICES[idx].name);
    lv_obj_set_style_text_color(name, ui_token_text_primary(), 0);
    lv_obj_set_style_text_font(name, UI_FONT_SM, 0);
    lv_obj_set_flex_grow(name, 1);

    lv_obj_t *dot = lv_obj_create(row);
    lv_obj_set_size(dot, 10, 10);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(dot, ui_token_text_muted(), 0);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(dot, 0, 0);
    lv_obj_set_style_pad_all(dot, 0, 0);
    lv_obj_remove_flag(dot, LV_OBJ_FLAG_SCROLLABLE);
    w->mb_badge[idx] = dot;

    lv_obj_t *err = lv_label_create(row);
    lv_label_set_text(err, "0");
    lv_obj_set_style_text_color(err, ui_token_text_secondary(), 0);
    lv_obj_set_style_text_font(err, UI_FONT_SM, 0);
    lv_obj_set_width(err, 28);
    lv_obj_set_style_text_align(err, LV_TEXT_ALIGN_RIGHT, 0);
    w->mb_err[idx] = err;
}

/* ─── OTA button callbacks (2-tap protection against accidental touch) ── */

static void on_ota_hmi_click(lv_event_t *e)
{
    debug_widgets_t *w = lv_event_get_user_data(e);
    if (!w) return;
    uint32_t now = lv_tick_get();

    if (w->hmi_arm_tick == 0 || (now - w->hmi_arm_tick) > OTA_ARM_MS) {
        w->hmi_arm_tick = now ? now : 1U;
        lv_label_set_text(w->lbl_btn_hmi, "Подтв. HMI?");
        lv_obj_set_style_bg_color(w->btn_ota_hmi, ui_token_warning(), 0);
        return;
    }

    w->hmi_arm_tick = 0;
    char err_msg[96] = {0};
    esp_err_t r = ota_hmi_start_pull(NULL, err_msg, sizeof(err_msg));
    if (r == ESP_OK) {
        lv_label_set_text(w->lbl_btn_hmi, "Загрузка...");
    } else {
        lv_label_set_text(w->lbl_btn_hmi, "Ошибка OTA");
    }
    lv_obj_set_style_bg_color(w->btn_ota_hmi, ui_token_accent(), 0);
}

static void on_ota_plc_click(lv_event_t *e)
{
    debug_widgets_t *w = lv_event_get_user_data(e);
    if (!w) return;
    uint32_t now = lv_tick_get();

    if (w->plc_arm_tick == 0 || (now - w->plc_arm_tick) > OTA_ARM_MS) {
        w->plc_arm_tick = now ? now : 1U;
        lv_label_set_text(w->lbl_btn_plc, "Подтв. ПЛК?");
        lv_obj_set_style_bg_color(w->btn_ota_plc, ui_token_warning(), 0);
        return;
    }

    w->plc_arm_tick = 0;
    esp_err_t r = mqtt_publish_plc_ota_cmd(ota_hmi_get_default_plc_url());
    lv_label_set_text(w->lbl_btn_plc, (r == ESP_OK) ? "Команда отпр." : "Отказ MQTT");
    lv_obj_set_style_bg_color(w->btn_ota_plc, ui_token_accent(), 0);
}

static void set_ota_btn_enabled(lv_obj_t *btn, lv_obj_t *lbl, bool enabled)
{
    if (!btn) return;
    if (enabled) {
        lv_obj_remove_state(btn, LV_STATE_DISABLED);
    } else {
        lv_obj_add_state(btn, LV_STATE_DISABLED);
    }
    lv_obj_set_style_bg_color(btn, enabled ? ui_token_accent() : ui_token_bg_mute(), 0);
    lv_obj_set_style_border_width(btn, enabled ? 0 : 1, 0);
    lv_obj_set_style_border_color(btn, ui_token_border(), 0);
    if (lbl) {
        lv_obj_set_style_text_color(lbl,
            enabled ? lv_color_white() : ui_token_text_secondary(), 0);
    }
}

static lv_obj_t *make_ota_btn(lv_obj_t *parent, const char *caption,
                              lv_event_cb_t cb, debug_widgets_t *w,
                              lv_obj_t **out_lbl)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, 138, 36);
    lv_obj_set_style_bg_color(btn, ui_token_accent(), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_opa(btn, LV_OPA_COVER, LV_STATE_DISABLED);
    lv_obj_set_style_color_filter_opa(btn, LV_OPA_TRANSP, LV_STATE_DISABLED);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_radius(btn, UI_RADIUS_SM, 0);
    lv_obj_set_style_pad_hor(btn, UI_GAP_SM, 0);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, w);

    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, caption);
    lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
    lv_obj_set_style_text_font(lbl, UI_FONT_XS, 0);
    lv_obj_center(lbl);
    if (out_lbl) *out_lbl = lbl;
    return btn;
}

/* ─── create screen ──────────────────────────────────────────────── */

lv_obj_t *scr_diagnostics_create(lv_obj_t *parent)
{
    lv_obj_t *root = lv_obj_create(parent);
    lv_obj_set_size(root, UI_SCREEN_W, UI_CONTENT_H);
    lv_obj_set_pos(root, 0, 0);
    lv_obj_set_style_bg_color(root, ui_token_bg_base(), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(root, 0, 0);
    lv_obj_set_style_pad_all(root, 0, 0);
    lv_obj_remove_flag(root, LV_OBJ_FLAG_SCROLLABLE);

    debug_widgets_t *w = lv_malloc_zeroed(sizeof(*w));
    if (!w) return root;
    lv_obj_set_user_data(root, w);
    lv_obj_add_event_cb(root, widgets_free_cb, LV_EVENT_DELETE, NULL);

    /* Left top: log panel. */
    int log_h = INNER_H - OTA_CARD_H - UI_GAP_MD;
    lv_obj_t *log_card = make_card(root, PAGE_PAD, PAGE_PAD, LEFT_W, log_h,
                                    "ЖУРНАЛ СОБЫТИЙ");

    /* Log list — scrollable. */
    lv_obj_t *list = lv_obj_create(log_card);
    lv_obj_set_size(list, LV_PCT(100), log_h - 60);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(list, 0, 0);
    lv_obj_set_style_pad_all(list, 0, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(list, UI_GAP_XS, 0);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);

    /* Заполнить активными авариями. */
    alarm_entry_t entries[16];
    int n = alarm_ring_get_active(entries, 16);
    for (int i = 0; i < n; i++) {
        add_alarm_row(list, &entries[i]);
    }
    if (n == 0) {
        lv_obj_t *empty = lv_label_create(list);
        lv_label_set_text(empty, "Нет активных событий");
        lv_obj_set_style_text_color(empty, ui_token_text_muted(), 0);
        lv_obj_set_style_text_font(empty, UI_FONT_MD, 0);
        lv_obj_set_style_pad_all(empty, UI_GAP_LG, 0);
    }

    /* Left bottom: OTA Firmware Update card. */
    int ota_y = PAGE_PAD + log_h + UI_GAP_MD;
    lv_obj_t *ota_card = make_card(root, PAGE_PAD, ota_y, LEFT_W, OTA_CARD_H,
                                    "ОБНОВЛЕНИЕ ПРОШИВКИ ПО СЕТИ (OTA)");

    lv_obj_t *ota_row = lv_obj_create(ota_card);
    lv_obj_set_size(ota_row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(ota_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(ota_row, 0, 0);
    lv_obj_set_style_pad_all(ota_row, 0, 0);
    lv_obj_set_flex_flow(ota_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(ota_row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(ota_row, UI_GAP_MD, 0);
    lv_obj_remove_flag(ota_row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *ota_info_col = lv_obj_create(ota_row);
    lv_obj_set_size(ota_info_col, 0, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(ota_info_col, 1);
    lv_obj_set_style_bg_opa(ota_info_col, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(ota_info_col, 0, 0);
    lv_obj_set_style_pad_all(ota_info_col, 0, 0);
    lv_obj_set_flex_flow(ota_info_col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(ota_info_col, 3, 0);
    lv_obj_remove_flag(ota_info_col, LV_OBJ_FLAG_SCROLLABLE);

    w->lbl_ota_hmi_info = lv_label_create(ota_info_col);
    lv_obj_set_width(w->lbl_ota_hmi_info, LV_PCT(100));
    lv_label_set_long_mode(w->lbl_ota_hmi_info, LV_LABEL_LONG_DOT);
    lv_label_set_text(w->lbl_ota_hmi_info, "HMI: --");
    lv_obj_set_style_text_color(w->lbl_ota_hmi_info, ui_token_text_primary(), 0);
    lv_obj_set_style_text_font(w->lbl_ota_hmi_info, UI_FONT_XS, 0);

    w->lbl_ota_plc_info = lv_label_create(ota_info_col);
    lv_obj_set_width(w->lbl_ota_plc_info, LV_PCT(100));
    lv_label_set_long_mode(w->lbl_ota_plc_info, LV_LABEL_LONG_DOT);
    lv_label_set_text(w->lbl_ota_plc_info, "ПЛК: --");
    lv_obj_set_style_text_color(w->lbl_ota_plc_info, ui_token_text_secondary(), 0);
    lv_obj_set_style_text_font(w->lbl_ota_plc_info, UI_FONT_XS, 0);

    w->bar_ota = lv_bar_create(ota_info_col);
    lv_obj_set_size(w->bar_ota, LV_PCT(100), 8);
    lv_bar_set_range(w->bar_ota, 0, 100);
    lv_bar_set_value(w->bar_ota, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(w->bar_ota, ui_token_bg_mute(), LV_PART_MAIN);
    lv_obj_set_style_bg_color(w->bar_ota, ui_token_accent(), LV_PART_INDICATOR);

    lv_obj_t *ota_btns = lv_obj_create(ota_row);
    lv_obj_set_size(ota_btns, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(ota_btns, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(ota_btns, 0, 0);
    lv_obj_set_style_pad_all(ota_btns, 0, 0);
    lv_obj_set_flex_flow(ota_btns, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(ota_btns, UI_GAP_SM, 0);
    lv_obj_remove_flag(ota_btns, LV_OBJ_FLAG_SCROLLABLE);

    w->btn_ota_hmi = make_ota_btn(ota_btns, "Обновить HMI", on_ota_hmi_click, w, &w->lbl_btn_hmi);
    w->btn_ota_plc = make_ota_btn(ota_btns, "Обновить ПЛК", on_ota_plc_click, w, &w->lbl_btn_plc);

    /* Right column. */
    int right_x = PAGE_PAD + LEFT_W + COL_GAP;
    int right_y = PAGE_PAD;

    int diag_h = 232;
    lv_obj_t *diag_card = make_card(root, right_x, right_y, RIGHT_W, diag_h,
                                     "ДИАГНОСТИКА");
    w->lbl_hmi_fw  = make_kv_row(diag_card, "ПО HMI",         "v1.0.0");
    w->lbl_hmi_ip  = make_kv_row(diag_card, "IP экрана",      "ro-hmi.local");
    w->lbl_plc_ip  = make_kv_row(diag_card, "IP ПЛК",         "ro-plant.local");
    w->lbl_controller_status = make_kv_row(diag_card, lang_str(STR_DIAG_CONTROLLER), "--");
    w->lbl_uptime    = make_kv_row(diag_card, "Uptime ПЛК",   "00:00:00");
    w->lbl_heap_free = make_kv_row(diag_card, "Heap свободно", "0 B");
    w->lbl_heap_min  = make_kv_row(diag_card, "Heap мин.",     "0 B");
    w->lbl_mqtt_status = make_kv_row(diag_card, lang_str(STR_DIAG_MQTT_BROKER), "--");

    right_y += diag_h + UI_GAP_MD;
    int mb_h = 176;
    lv_obj_t *mb_card = make_card(root, right_x, right_y, RIGHT_W, mb_h,
                                   "MODBUS RTU (9600 8N2)");
    for (int i = 0; i < MB_DEVICE_COUNT; i++) {
        create_mb_row(mb_card, i, w);
    }

    right_y += mb_h + UI_GAP_MD;
    int power_h = INNER_H - diag_h - mb_h - 2 * UI_GAP_MD;
    lv_obj_t *power_card = make_card(root, right_x, right_y, RIGHT_W, power_h,
                                      "СЕТЬ 3Ф (KWS-306L)");
    static const char *power_keys[POWER_ROW_COUNT] = {
        "L1 (Ua / Ia)",
        "L2 (Ub / Ib)",
        "L3 (Uc / Ic)",
        "Мощность P",
        "Энергия общ.",
        "Сеть / Счётч.",
    };
    for (int i = 0; i < POWER_ROW_COUNT; i++) {
        w->power_row[i] = make_kv_row(power_card, power_keys[i], "--");
    }

    return root;
}

/* ─── update ─────────────────────────────────────────────────────── */

void scr_diagnostics_update(lv_obj_t *container, const plant_data_t *data, uint32_t dirty)
{
    (void)dirty;
    if (!container || !data) return;
    debug_widgets_t *w = lv_obj_get_user_data(container);
    if (!w) return;

    char buf[32];

    if (w->lbl_uptime) {
        ui_fmt_uptime(buf, sizeof(buf), data->diagnostics.uptime_s);
        lv_label_set_text(w->lbl_uptime, buf);
    }
    if (w->lbl_heap_free) {
        snprintf(buf, sizeof(buf), "%" PRIu32 " B", data->diagnostics.heap_free);
        lv_label_set_text(w->lbl_heap_free, buf);
        lv_obj_set_style_text_color(w->lbl_heap_free,
            data->diagnostics.heap_free < 32 * 1024 ? ui_token_danger()
                                                    : ui_token_text_primary(), 0);
    }
    if (w->lbl_heap_min) {
        snprintf(buf, sizeof(buf), "%" PRIu32 " B", data->diagnostics.heap_min);
        lv_label_set_text(w->lbl_heap_min, buf);
    }
    if (w->lbl_mqtt_status) {
        lv_label_set_text(w->lbl_mqtt_status,
            data->mqtt_connected ? "Подключено" : "Нет связи");
        lv_obj_set_style_text_color(w->lbl_mqtt_status,
            data->mqtt_connected ? ui_token_success() : ui_token_danger(), 0);
    }
    if (w->lbl_controller_status) {
        bool online = data->mqtt_connected && data->controller_online;
        lv_label_set_text(w->lbl_controller_status, online ? "Online" : "Offline");
        lv_obj_set_style_text_color(w->lbl_controller_status,
            online ? ui_token_success() : ui_token_danger(), 0);
    }

    /* Обновление статуса прошивки и OTA (HMI + ПЛК) */
    {
        hmi_ota_status_t hst;
        ota_hmi_get_status(&hst);
        char ip_str[24] = {0};
        eth_get_ip_str(ip_str, sizeof(ip_str));

        if (w->lbl_hmi_fw) {
            char fw_buf[80];
            snprintf(fw_buf, sizeof(fw_buf), "%s (%s)",
                     hst.running_version[0] ? hst.running_version : "--",
                     hst.running_partition[0] ? hst.running_partition : "--");
            lv_label_set_text(w->lbl_hmi_fw, fw_buf);
        }
        if (w->lbl_hmi_ip) {
            lv_label_set_text(w->lbl_hmi_ip, ip_str[0] ? ip_str : "ro-hmi.local");
        }
        if (w->lbl_plc_ip) {
            lv_label_set_text(w->lbl_plc_ip,
                              data->plc_ota.ip[0] ? data->plc_ota.ip : "ro-plant.local");
        }
        if (w->lbl_ota_hmi_info) {
            char hinfo[320];
            snprintf(hinfo, sizeof(hinfo),
                     "HMI: %s [%s] | ro-hmi.local (%s) | OTA: %s (%u%%)%s%s",
                     hst.running_version[0] ? hst.running_version : "--",
                     hst.running_partition[0] ? hst.running_partition : "ota_0",
                     ip_str,
                     ota_hmi_state_str(hst.state),
                     (unsigned)hst.progress_pct,
                     hst.last_error[0] ? " - " : "",
                     hst.last_error);
            lv_label_set_text(w->lbl_ota_hmi_info, hinfo);
        }
        if (w->lbl_ota_plc_info) {
            char pinfo[320];
            if (data->plc_ota.known) {
                snprintf(pinfo, sizeof(pinfo),
                         "ПЛК: %s [%s] | ro-plant.local | %s | OTA: %s (%u%%)%s%s",
                         data->plc_ota.version[0] ? data->plc_ota.version : "--",
                         data->plc_ota.partition[0] ? data->plc_ota.partition : "ota_0",
                         data->plc_ota.allowed ? "IDLE OK" : "блок.",
                         data->plc_ota.state[0] ? data->plc_ota.state : "idle",
                         (unsigned)data->plc_ota.progress,
                         data->plc_ota.error[0] ? " - " : "",
                         data->plc_ota.error);
            } else {
                snprintf(pinfo, sizeof(pinfo),
                         "ПЛК: ro-plant.local (ожидание ro_plant/status/ota...)");
            }
            lv_label_set_text(w->lbl_ota_plc_info, pinfo);
        }

        uint8_t active_pct = hst.progress_pct;
        if (hst.state == HMI_OTA_IDLE && data->plc_ota.known &&
            strcmp(data->plc_ota.state, "idle") != 0) {
            active_pct = data->plc_ota.progress;
        }
        if (w->bar_ota) {
            lv_bar_set_value(w->bar_ota, active_pct, LV_ANIM_OFF);
        }

        /* Автосброс 2-tap подтверждения через 4 секунды */
        uint32_t now = lv_tick_get();
        bool hmi_busy = (hst.state == HMI_OTA_RECEIVING ||
                         hst.state == HMI_OTA_PULLING ||
                         hst.state == HMI_OTA_VERIFYING ||
                         hst.state == HMI_OTA_REBOOTING);
        if (w->btn_ota_hmi) {
            if (hmi_busy) {
                set_ota_btn_enabled(w->btn_ota_hmi, w->lbl_btn_hmi, false);
            } else {
                if (w->hmi_arm_tick != 0 && (now - w->hmi_arm_tick) > OTA_ARM_MS) {
                    w->hmi_arm_tick = 0;
                    lv_label_set_text(w->lbl_btn_hmi, "Обновить HMI");
                }
                set_ota_btn_enabled(w->btn_ota_hmi, w->lbl_btn_hmi, true);
                if (w->hmi_arm_tick != 0) {
                    lv_obj_set_style_bg_color(w->btn_ota_hmi, ui_token_warning(), 0);
                }
            }
        }

        bool plc_allowed = data->mqtt_connected && data->controller_online &&
                           (data->state == PLANT_STATE_IDLE) &&
                           (!data->plc_ota.known || data->plc_ota.allowed);
        if (w->btn_ota_plc) {
            if (!plc_allowed) {
                w->plc_arm_tick = 0;
                lv_label_set_text(w->lbl_btn_plc, "ПЛК (нужен IDLE)");
                set_ota_btn_enabled(w->btn_ota_plc, w->lbl_btn_plc, false);
            } else {
                if (w->plc_arm_tick == 0 || (now - w->plc_arm_tick) > OTA_ARM_MS) {
                    w->plc_arm_tick = 0;
                    lv_label_set_text(w->lbl_btn_plc, "Обновить ПЛК");
                }
                set_ota_btn_enabled(w->btn_ota_plc, w->lbl_btn_plc, true);
                if (w->plc_arm_tick != 0) {
                    lv_obj_set_style_bg_color(w->btn_ota_plc, ui_token_warning(), 0);
                }
            }
        }
    }

    /* Вводной трёхфазный счётчик электроэнергии KWS-306L (Slave 20) */
    {
        const power_meter_data_t *pm = &data->mains_power;
        char pbuf[48];
        if (!pm->online) {
            for (int i = 0; i < POWER_ROW_COUNT; i++) {
                if (!w->power_row[i]) continue;
                lv_label_set_text(w->power_row[i], (i == 0) ? "Offline" : "--");
                lv_obj_set_style_text_color(w->power_row[i],
                    (i == 0) ? ui_token_danger() : ui_token_text_muted(), 0);
            }
        } else {
            snprintf(pbuf, sizeof(pbuf), "%.1f V / %.2f A", (double)pm->ua, (double)pm->ia);
            if (w->power_row[0]) lv_label_set_text(w->power_row[0], pbuf);

            snprintf(pbuf, sizeof(pbuf), "%.1f V / %.2f A", (double)pm->ub, (double)pm->ib);
            if (w->power_row[1]) lv_label_set_text(w->power_row[1], pbuf);

            snprintf(pbuf, sizeof(pbuf), "%.1f V / %.2f A", (double)pm->uc, (double)pm->ic);
            if (w->power_row[2]) lv_label_set_text(w->power_row[2], pbuf);

            snprintf(pbuf, sizeof(pbuf), "%.0f W (PF %.2f)", (double)pm->p_total, (double)pm->pf);
            if (w->power_row[3]) lv_label_set_text(w->power_row[3], pbuf);

            snprintf(pbuf, sizeof(pbuf), "%.2f kWh", (double)pm->energy_total);
            if (w->power_row[4]) lv_label_set_text(w->power_row[4], pbuf);

            snprintf(pbuf, sizeof(pbuf), "%.1f Hz / %.1f °C", (double)pm->freq, (double)pm->temp);
            if (w->power_row[5]) lv_label_set_text(w->power_row[5], pbuf);

            for (int i = 0; i < POWER_ROW_COUNT; i++) {
                if (w->power_row[i]) {
                    lv_obj_set_style_text_color(w->power_row[i], ui_token_text_primary(), 0);
                }
            }
        }
    }

    /* Modbus device status сопоставляется по slave-адресу, не по позиции. */
    for (int i = 0; i < MB_DEVICE_COUNT && i < DIAG_MAX_MB_DEVICES; i++) {
        int found = -1;
        for (int j = 0; j < data->diagnostics.modbus_count; j++) {
            if (data->diagnostics.modbus_addr[j] == MB_DEVICES[i].addr) {
                found = j;
                break;
            }
        }
        bool online = found >= 0 && data->diagnostics.modbus_online[found];
        uint32_t errs = found >= 0 ? data->diagnostics.modbus_errors[found] : 0;
        if (w->mb_badge[i]) {
            lv_obj_set_style_bg_color(w->mb_badge[i],
                found < 0 ? ui_token_text_muted()
                          : (online ? (errs > 0 ? ui_token_warning() : ui_token_success())
                                    : ui_token_danger()), 0);
        }
        if (w->mb_err[i]) {
            if (found < 0) snprintf(buf, sizeof(buf), "--");
            else           snprintf(buf, sizeof(buf), "%" PRIu32, errs);
            lv_label_set_text(w->mb_err[i], buf);
            lv_obj_set_style_text_color(w->mb_err[i],
                found >= 0 && errs > 0 ? ui_token_warning() : ui_token_text_secondary(), 0);
        }
    }
}
