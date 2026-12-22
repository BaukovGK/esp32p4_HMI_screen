/**
 * @file ota_hmi.c
 * @brief Реализация сетевого OTA (HTTP Push/Web + HTTP/MQTT Pull + Rollback) для ESP32-P4 HMI.
 */
#ifndef LVGL_LIVE_PREVIEW

#include "ota_hmi.h"
#include "eth_init.h"
#include "hmi_config.h"
#include "mqtt_app.h"
#include "plant_data.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_ota_ops.h"
#include "esp_app_format.h"
#include "esp_image_format.h"
#include "esp_http_client.h"
#include "esp_http_server.h"
#include "mbedtls/base64.h"
#include "mbedtls/constant_time.h"
#include "cJSON.h"
#include "sdkconfig.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "ota_hmi";

#define IMG_MAGIC_BYTE           0xE9U
#define IMG_CHIP_ID_OFFSET       12U
#define APP_DESC_OFFSET          32U
#define APP_DESC_MAGIC_WORD      0xABCD5432UL
#define APP_DESC_VERSION_OFFSET  (APP_DESC_OFFSET + 16U)
#define APP_DESC_PROJECT_OFFSET  (APP_DESC_OFFSET + 48U)

#define OTA_LOCK_TIMEOUT_MS      200U
#define OTA_BOOT_VERIFY_DELAY_US (10ULL * 1000000ULL)
#define OTA_REBOOT_DELAY_US      (1500ULL * 1000ULL)
#define OTA_CHUNK_SIZE           4096U
#define OTA_URL_MAX_LEN          256U

static portMUX_TYPE         s_mux = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t    s_lock = NULL;
static hmi_ota_status_t     s_status;
static hmi_ota_notify_cb_t  s_notify_cb = NULL;
static char                 s_expected_project[36] = "ro_hmi";

static uint8_t              s_hdr_buf[HMI_OTA_HEADER_MIN_BYTES];
static size_t               s_hdr_len = 0;
static bool                 s_hdr_validated = false;
static bool                 s_stream_open = false;
static uint8_t              s_last_notified_pct = 0;

static esp_ota_handle_t       s_ota_handle = 0;
static const esp_partition_t *s_update_part = NULL;
static esp_timer_handle_t     s_verify_timer = NULL;
static esp_timer_handle_t     s_reboot_timer = NULL;
static httpd_handle_t         s_httpd = NULL;
static char                   s_pull_url[OTA_URL_MAX_LEN];
static char                   s_auth_hdr[192] = "";

/* Встроенная HTML-страница быстрой настройки сети/MQTT и OTA экрана (http://ro-hmi.local/) */
static const char HMI_OTA_HTML[] =
    "<!DOCTYPE html><html lang='ru'><head><meta charset='UTF-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>RO HMI 10.1\" — Быстрая настройка и OTA</title>"
    "<style>"
    "body{font-family:system-ui,-apple-system,sans-serif;background:#0f172a;color:#f8fafc;"
    "max-width:680px;margin:28px auto;padding:0 16px}"
    ".card{background:#1e293b;border:1px solid #334155;border-radius:12px;padding:18px;margin-bottom:16px}"
    "h1{font-size:20px;margin:0 0 14px;color:#38bdf8}"
    "h2{font-size:15px;margin:0 0 12px;color:#94a3b8}"
    ".kv{display:flex;justify-content:space-between;padding:6px 0;border-bottom:1px solid #334155;font-size:14px}"
    "label{display:block;font-size:12px;color:#94a3b8;margin-top:8px}"
    "button{background:#0284c7;color:#fff;border:0;border-radius:8px;padding:10px 16px;font-weight:600;cursor:pointer}"
    "button.green{background:#059669}button.red{background:#dc2626}button:disabled{opacity:.5;cursor:default}"
    "input[type=text],input[type=password],input[type=file]{width:100%;box-sizing:border-box;margin:4px 0 8px;"
    "padding:8px;border-radius:6px;border:1px solid #475569;background:#0f172a;color:#f8fafc}"
    ".badge{padding:2px 8px;border-radius:99px;font-size:12px;font-weight:600}"
    ".ok{background:#065f46;color:#6ee7b7}.err{background:#7f1d1d;color:#fca5a5}"
    "a{color:#38bdf8}progress{width:100%;height:18px;margin-top:10px}"
    "</style></head><body>"
    "<h1>Панель оператора RO HMI 10.1\" (ESP32-P4)</h1>"
    "<div class='card'><h2>Состояние связи и прошивки</h2>"
    "<div class='kv'><span>Адрес экрана (mDNS)</span><b id='hip'>ro-hmi.local</b></div>"
    "<div class='kv'><span>Связь с MQTT / ПЛК</span><span id='mlink'>...</span></div>"
    "<div class='kv'><span>Контроллер ПЛК</span><span id='plcip'><a href='http://ro-plant.local/' target='_blank'>http://ro-plant.local/</a></span></div>"
    "<div class='kv'><span>Версия прошивки HMI</span><b id='ver'>...</b></div>"
    "<div class='kv'><span>Слот Flash</span><b id='part'>...</b></div>"
    "<div class='kv'><span>Статус OTA</span><b id='st'>...</b></div></div>"
    "<div class='card'><h2>1. Быстрая привязка MQTT и OTA (сохранение в NVS без перепрошивки)</h2>"
    "<label>URI брокера MQTT (Orange Pi 5)</label>"
    "<input id='m_uri' type='text' placeholder='mqtt://192.168.88.10:1883 или mqtt://ro-server.local:1883'>"
    "<div style='display:grid;grid-template-columns:1fr 1fr;gap:10px'>"
    "<div><label>Логин MQTT</label><input id='m_user' type='text' placeholder='ro_hmi'></div>"
    "<div><label>Пароль MQTT (оставьте *** чтобы не менять)</label><input id='m_pass' type='password' placeholder='***'></div></div>"
    "<label>URL прошивки ПЛК (для кнопки на экране Отладка)</label>"
    "<input id='p_url' type='text' placeholder='http://192.168.88.10:8088/basic.bin'>"
    "<div style='margin-top:8px;display:flex;gap:10px;align-items:center'>"
    "<button class='green' onclick='saveMqtt()'>Сохранить в NVS и переподключить MQTT</button>"
    "<span id='m_msg' style='font-size:13px;color:#cbd5e1'></span></div></div>"
    "<div class='card'><h2>2. Загрузка файла ro_hmi.bin с компьютера</h2>"
    "<input id='f' type='file' accept='.bin'>"
    "<div style='display:flex;gap:10px'>"
    "<button id='up' onclick='upload()'>Загрузить и прошить</button>"
    "<button id='rb' class='red' style='display:none' onclick='rollback()'>Откатить слот</button></div>"
    "<div id='pw' style='display:none'><progress id='p' max='100' value='0'></progress>"
    "<div id='m' style='font-size:13px;margin-top:6px;color:#cbd5e1'></div></div></div>"
    "<div class='card'><h2>3. Обновление HMI с сервера Orange Pi 5 (HTTP Pull)</h2>"
    "<input id='u' type='text' value='" CONFIG_HMI_OTA_DEFAULT_URL "'>"
    "<button onclick='pull()'>Скачать с сервера и сохранить URL</button></div>"
    "<script>"
    "const $=id=>document.getElementById(id);let cfgLoaded=false;"
    "async function loadCfg(){try{const r=await fetch('/api/v1/config/mqtt');const c=await r.json();"
    "if(!cfgLoaded){$('m_uri').value=c.broker_uri||'';$('m_user').value=c.username||'';"
    "$('m_pass').value=c.password||'';if(c.hmi_ota_url)$('u').value=c.hmi_ota_url;"
    "if(c.plc_ota_url)$('p_url').value=c.plc_ota_url;cfgLoaded=true;}"
    "$('mlink').innerHTML=(c.mqtt_connected?'<span class=\"badge ok\">MQTT OK</span>':'<span class=\"badge err\">MQTT Нет связи</span>')+' '+"
    "(c.controller_online?'<span class=\"badge ok\">ПЛК Online</span>':'<span class=\"badge err\">ПЛК Offline</span>');"
    "if(c.plc_ip){$('plcip').innerHTML='<a href=\"http://'+c.plc_ip+'/\" target=\"_blank\">http://'+c.plc_ip+'/</a> (ro-plant.local)';}"
    "}catch(e){}}"
    "async function saveMqtt(){$('m_msg').textContent='Сохранение...';"
    "const body={broker_uri:$('m_uri').value.trim(),username:$('m_user').value.trim(),"
    "password:$('m_pass').value,hmi_ota_url:$('u').value.trim(),plc_ota_url:$('p_url').value.trim()};"
    "const r=await fetch('/api/v1/config/mqtt',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(body)});"
    "const d=await r.json();$('m_msg').textContent=d.ok?'Сохранено! Переподключение...':('Ошибка: '+(d.error||''));setTimeout(loadCfg,1500);}"
    "async function poll(){try{const r=await fetch('/api/v1/ota/status');const d=await r.json();"
    "$('hip').textContent=(d.ip&&d.ip!=='--'&&d.ip!=='—'?d.ip+' / ':'')+'http://ro-hmi.local/';"
    "$('ver').textContent=d.version+(d.pending_verify?' (самодиагностика 10с)':'')+' ('+d.build_date+')';"
    "$('part').textContent=d.partition+' -> '+d.next_partition;"
    "$('st').textContent=d.state+(d.progress?' ('+d.progress+'%)':'')+(d.error?' — '+d.error:'');"
    "$('rb').style.display=d.rollback_available?'':'none';"
    "}catch(e){}loadCfg();}"
    "function upload(){const f=$('f').files[0];if(!f){alert('Выберите файл ro_hmi.bin');return;}"
    "if(!confirm('Обновить прошивку панели HMI файлом '+f.name+'?'))return;"
    "$('pw').style.display='';$('up').disabled=true;const x=new XMLHttpRequest();"
    "x.open('POST','/api/v1/ota/upload',true);x.setRequestHeader('Content-Type','application/octet-stream');"
    "x.upload.onprogress=e=>{if(e.lengthComputable){const k=Math.round(e.loaded*100/e.total);"
    "$('p').value=k;$('m').textContent='Передача: '+k+'%';}};"
    "x.onload=()=>{$('up').disabled=false;let d={};try{d=JSON.parse(x.responseText);}catch(e){}"
    "if(x.status===200&&d.ok){$('p').value=100;$('m').textContent='Успешно ('+d.version+'). Перезагрузка экрана...';"
    "setTimeout(()=>location.reload(),6000);}else{$('m').textContent='Ошибка: '+(d.error||x.status);}};"
    "x.onerror=()=>{$('up').disabled=false;$('m').textContent='Сбой сети';};x.send(f);}"
    "async function pull(){const url=$('u').value.trim();if(!confirm('Скачать '+url+'?'))return;"
    "const r=await fetch('/api/v1/ota/pull',{method:'POST',headers:{'Content-Type':'application/json'},"
    "body:JSON.stringify({url})});const d=await r.json();alert(d.ok?'Загрузка запущена':(d.error||'Ошибка'));poll();}"
    "async function rollback(){if(!confirm('Откатить прошивку экрана на предыдущий слот?'))return;"
    "const r=await fetch('/api/v1/ota/rollback',{method:'POST'});const d=await r.json();"
    "alert(d.ok?'Перезагрузка...':(d.error||'Ошибка'));}"
    "poll();setInterval(poll,3000);</script></body></html>";

/* --- Вспомогательные функции --- */

static void set_err(char *buf, size_t len, const char *msg)
{
    if (buf && len > 0) snprintf(buf, len, "%s", msg ? msg : "OTA error");
}

static void emit_notify(void)
{
    if (!s_notify_cb) return;
    hmi_ota_status_t snap;
    ota_hmi_get_status(&snap);
    s_notify_cb(&snap);
}

const char *ota_hmi_state_str(hmi_ota_state_t st)
{
    switch (st) {
    case HMI_OTA_IDLE:      return "idle";
    case HMI_OTA_RECEIVING: return "receiving";
    case HMI_OTA_PULLING:   return "pulling";
    case HMI_OTA_VERIFYING: return "verifying";
    case HMI_OTA_REBOOTING: return "rebooting";
    case HMI_OTA_ERROR:     return "error";
    default:                return "unknown";
    }
}

const char *ota_hmi_get_default_plc_url(void)
{
    static char s_plc_url_buf[256];
    hmi_net_config_t cfg;
    hmi_config_get(&cfg);
    snprintf(s_plc_url_buf, sizeof(s_plc_url_buf), "%s", cfg.plc_ota_url);
    return s_plc_url_buf;
}

static esp_err_t validate_hmi_header(const uint8_t *hdr, size_t len,
                                     char *out_ver, size_t ver_len,
                                     char *err_buf, size_t err_len)
{
    if (!hdr || len < HMI_OTA_HEADER_MIN_BYTES) {
        set_err(err_buf, err_len, "Заголовок образа < 288 байт");
        return ESP_ERR_INVALID_SIZE;
    }
    if (hdr[0] != IMG_MAGIC_BYTE) {
        set_err(err_buf, err_len, "Неверный формат файла (нет сигнатуры ESP 0xE9)");
        return ESP_ERR_INVALID_ARG;
    }
    uint16_t chip_id = (uint16_t)hdr[IMG_CHIP_ID_OFFSET] |
                       ((uint16_t)hdr[IMG_CHIP_ID_OFFSET + 1U] << 8);
    if (chip_id != HMI_OTA_CHIP_ID_ESP32P4) {
        if (err_buf && err_len > 0) {
            snprintf(err_buf, err_len,
                     "Прошивка не для ESP32-P4 (chip_id=0x%04X, ожидался 0x0012)", chip_id);
        }
        return ESP_ERR_INVALID_ARG;
    }
    uint32_t app_magic = (uint32_t)hdr[APP_DESC_OFFSET] |
                         ((uint32_t)hdr[APP_DESC_OFFSET + 1U] << 8) |
                         ((uint32_t)hdr[APP_DESC_OFFSET + 2U] << 16) |
                         ((uint32_t)hdr[APP_DESC_OFFSET + 3U] << 24);
    if (app_magic != APP_DESC_MAGIC_WORD) {
        set_err(err_buf, err_len, "Повреждён дескриптор esp_app_desc_t");
        return ESP_ERR_INVALID_ARG;
    }

    char proj[33];
    memcpy(proj, &hdr[APP_DESC_PROJECT_OFFSET], 32);
    proj[32] = '\0';
    if (s_expected_project[0] != '\0' && strncmp(proj, s_expected_project, 32) != 0) {
        if (err_buf && err_len > 0) {
            snprintf(err_buf, err_len, "Чужой проект '%.20s' (ожидался '%.20s')", proj, s_expected_project);
        }
        return ESP_ERR_INVALID_ARG;
    }

    char ver[33];
    memcpy(ver, &hdr[APP_DESC_VERSION_OFFSET], 32);
    ver[32] = '\0';
    if (out_ver && ver_len > 0) {
        snprintf(out_ver, ver_len, "%.*s", (int)(ver_len - 1U), ver);
    }
    return ESP_OK;
}

/* --- Таймеры подтверждения загрузки и перезагрузки --- */

static void boot_verify_timer_cb(void *arg)
{
    (void)arg;
    ota_hmi_confirm_boot();
}

static void reboot_timer_cb(void *arg)
{
    (void)arg;
    ESP_LOGW(TAG, "Перезагрузка панели HMI для активации новой прошивки...");
    esp_restart();
}

esp_err_t ota_hmi_confirm_boot(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t st = ESP_OTA_IMG_UNDEFINED;
    if (running && esp_ota_get_state_partition(running, &st) == ESP_OK &&
        st == ESP_OTA_IMG_PENDING_VERIFY) {
        esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
        if (err == ESP_OK) {
            portENTER_CRITICAL(&s_mux);
            s_status.pending_verify = false;
            s_status.rollback_available = esp_ota_check_rollback_is_possible();
            portEXIT_CRITICAL(&s_mux);
            ESP_LOGI(TAG, "Новая прошивка HMI подтверждена (rollback отменён), слот: %s",
                     running->label);
            emit_notify();
            return ESP_OK;
        }
        return err;
    }
    portENTER_CRITICAL(&s_mux);
    s_status.pending_verify = false;
    portEXIT_CRITICAL(&s_mux);
    return ESP_OK;
}

static void init_basic_auth_cache(void)
{
    s_auth_hdr[0] = '\0';
    if (CONFIG_HMI_OTA_USERNAME[0] == '\0') {
        return;
    }
    char raw[96];
    int n = snprintf(raw, sizeof(raw), "%s:%s", CONFIG_HMI_OTA_USERNAME, CONFIG_HMI_OTA_PASSWORD);
    if (n <= 0 || (size_t)n >= sizeof(raw)) return;

    unsigned char b64[140];
    size_t out_len = 0;
    if (mbedtls_base64_encode(b64, sizeof(b64) - 1, &out_len,
                              (const unsigned char *)raw, (size_t)n) == 0) {
        b64[out_len] = '\0';
        snprintf(s_auth_hdr, sizeof(s_auth_hdr), "Basic %s", (const char *)b64);
    }
}

static bool check_http_auth(httpd_req_t *req)
{
    if (s_auth_hdr[0] == '\0') {
        return true;
    }
    char hdr[192] = {0};
    size_t expected_len = strlen(s_auth_hdr);
    if (httpd_req_get_hdr_value_str(req, "Authorization", hdr, sizeof(hdr)) == ESP_OK &&
        strlen(hdr) == expected_len &&
        mbedtls_ct_memcmp(hdr, s_auth_hdr, expected_len) == 0) {
        return true;
    }
    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"RO HMI OTA\"");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"ok\":false,\"error\":\"Unauthorized\"}", -1);
    return false;
}

esp_err_t ota_hmi_init(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
        if (!s_lock) return ESP_ERR_NO_MEM;
    }

    portENTER_CRITICAL(&s_mux);
    memset(&s_status, 0, sizeof(s_status));
    s_status.state = HMI_OTA_IDLE;
    portEXIT_CRITICAL(&s_mux);

    const esp_app_desc_t *desc = esp_app_get_description();
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);

    if (desc) {
        snprintf(s_expected_project, sizeof(s_expected_project), "%s", desc->project_name);
        snprintf(s_status.running_version, sizeof(s_status.running_version), "%s", desc->version);
        snprintf(s_status.build_date, sizeof(s_status.build_date), "%s %s", desc->date, desc->time);
    }
    if (running) {
        snprintf(s_status.running_partition, sizeof(s_status.running_partition), "%s", running->label);
    }
    if (next) {
        snprintf(s_status.next_partition, sizeof(s_status.next_partition), "%s", next->label);
    }
    s_status.rollback_available = esp_ota_check_rollback_is_possible();

    esp_ota_img_states_t img_state = ESP_OTA_IMG_UNDEFINED;
    if (running && esp_ota_get_state_partition(running, &img_state) == ESP_OK &&
        img_state == ESP_OTA_IMG_PENDING_VERIFY) {
        s_status.pending_verify = true;
        ESP_LOGW(TAG, "HMI загружен в режиме PENDING_VERIFY (%s, %s) — проверка 10 с...",
                 s_status.running_version, s_status.running_partition);
        const esp_timer_create_args_t v_args = {
            .callback = &boot_verify_timer_cb,
            .name = "hmi_ota_verify"
        };
        if (!s_verify_timer && esp_timer_create(&v_args, &s_verify_timer) == ESP_OK) {
            esp_timer_start_once(s_verify_timer, OTA_BOOT_VERIFY_DELAY_US);
        }
    }

    const esp_timer_create_args_t r_args = {
        .callback = &reboot_timer_cb,
        .name = "hmi_ota_reboot"
    };
    if (!s_reboot_timer) {
        esp_timer_create(&r_args, &s_reboot_timer);
    }

    init_basic_auth_cache();

    ESP_LOGI(TAG, "HMI OTA готов: версия=%s, активный=%s, резервный=%s, rollback=%s",
             s_status.running_version, s_status.running_partition, s_status.next_partition,
             s_status.rollback_available ? "да" : "нет");
    return ESP_OK;
}

void ota_hmi_register_notify_cb(hmi_ota_notify_cb_t cb)
{
    s_notify_cb = cb;
}

void ota_hmi_get_status(hmi_ota_status_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_mux);
    *out = s_status;
    portEXIT_CRITICAL(&s_mux);
}

/* --- Потоковая запись в неактивный слот Flash --- */

static esp_err_t stream_begin(hmi_ota_state_t st, uint32_t total_bytes, char *err_buf, size_t err_len)
{
    if (total_bytes > HMI_OTA_MAX_IMAGE_SIZE) {
        set_err(err_buf, err_len, "Размер файла > 3 МБ");
        return ESP_ERR_INVALID_SIZE;
    }
    if (s_stream_open ||
        s_status.state == HMI_OTA_RECEIVING ||
        s_status.state == HMI_OTA_PULLING ||
        s_status.state == HMI_OTA_VERIFYING ||
        s_status.state == HMI_OTA_REBOOTING) {
        set_err(err_buf, err_len, "Обновление HMI уже выполняется");
        return ESP_ERR_INVALID_STATE;
    }

    s_update_part = esp_ota_get_next_update_partition(NULL);
    if (!s_update_part) {
        set_err(err_buf, err_len, "Не найден резервный раздел OTA");
        return ESP_ERR_NOT_FOUND;
    }

    s_ota_handle = 0;
    s_hdr_len = 0;
    s_hdr_validated = false;
    s_stream_open = true;
    s_last_notified_pct = 0;

    portENTER_CRITICAL(&s_mux);
    s_status.state = st;
    s_status.progress_pct = 0;
    s_status.bytes_written = 0;
    s_status.total_bytes = total_bytes;
    s_status.target_version[0] = '\0';
    s_status.last_error[0] = '\0';
    snprintf(s_status.next_partition, sizeof(s_status.next_partition), "%s", s_update_part->label);
    portEXIT_CRITICAL(&s_mux);

    emit_notify();
    return ESP_OK;
}

static void stream_abort_locked(const char *reason)
{
    if (s_ota_handle != 0) {
        esp_ota_abort(s_ota_handle);
        s_ota_handle = 0;
    }
    s_update_part = NULL;
    s_stream_open = false;
    s_hdr_len = 0;
    s_hdr_validated = false;

    portENTER_CRITICAL(&s_mux);
    s_status.state = HMI_OTA_ERROR;
    snprintf(s_status.last_error, sizeof(s_status.last_error), "%s", reason ? reason : "OTA aborted");
    portEXIT_CRITICAL(&s_mux);

    emit_notify();
}

static void stream_abort(const char *reason)
{
    if (!s_lock || xSemaphoreTake(s_lock, pdMS_TO_TICKS(OTA_LOCK_TIMEOUT_MS)) != pdTRUE) return;
    if (s_stream_open) stream_abort_locked(reason);
    xSemaphoreGive(s_lock);
}

static esp_err_t raw_flash_write(const void *data, size_t len, char *err_buf, size_t err_len)
{
    if (s_ota_handle == 0) {
        esp_err_t err = esp_ota_begin(s_update_part, OTA_WITH_SEQUENTIAL_WRITES, &s_ota_handle);
        if (err != ESP_OK) {
            if (err_buf && err_len > 0) snprintf(err_buf, err_len, "esp_ota_begin: %s", esp_err_to_name(err));
            return err;
        }
    }
    esp_err_t err = esp_ota_write(s_ota_handle, data, len);
    if (err != ESP_OK && err_buf && err_len > 0) {
        snprintf(err_buf, err_len, "esp_ota_write: %s", esp_err_to_name(err));
    }
    return err;
}

static esp_err_t stream_write(const void *data, size_t len, char *err_buf, size_t err_len)
{
    if (len == 0) return ESP_OK;
    if (!s_lock || xSemaphoreTake(s_lock, pdMS_TO_TICKS(OTA_LOCK_TIMEOUT_MS)) != pdTRUE) {
        set_err(err_buf, err_len, "Таймаут блокировки OTA");
        return ESP_ERR_TIMEOUT;
    }
    if (!s_stream_open) {
        xSemaphoreGive(s_lock);
        set_err(err_buf, err_len, "Сессия OTA не открыта");
        return ESP_ERR_INVALID_STATE;
    }
    if (s_status.bytes_written + (uint32_t)len > HMI_OTA_MAX_IMAGE_SIZE) {
        stream_abort_locked("Превышен лимит раздела 3 МБ");
        xSemaphoreGive(s_lock);
        set_err(err_buf, err_len, "Превышен лимит раздела 3 МБ");
        return ESP_ERR_INVALID_SIZE;
    }

    const uint8_t *bytes = (const uint8_t *)data;
    size_t offset = 0;

    if (!s_hdr_validated) {
        size_t need = HMI_OTA_HEADER_MIN_BYTES - s_hdr_len;
        size_t take = (len < need) ? len : need;
        memcpy(s_hdr_buf + s_hdr_len, bytes, take);
        s_hdr_len += take;
        offset += take;

        if (s_hdr_len == HMI_OTA_HEADER_MIN_BYTES) {
            char ver[32] = {0};
            char lerr[96] = {0};
            esp_err_t verr = validate_hmi_header(s_hdr_buf, HMI_OTA_HEADER_MIN_BYTES,
                                                 ver, sizeof(ver), lerr, sizeof(lerr));
            if (verr != ESP_OK) {
                stream_abort_locked(lerr);
                xSemaphoreGive(s_lock);
                set_err(err_buf, err_len, lerr);
                return verr;
            }
            portENTER_CRITICAL(&s_mux);
            snprintf(s_status.target_version, sizeof(s_status.target_version), "%s", ver);
            portEXIT_CRITICAL(&s_mux);

            esp_err_t ferr = raw_flash_write(s_hdr_buf, HMI_OTA_HEADER_MIN_BYTES, lerr, sizeof(lerr));
            if (ferr != ESP_OK) {
                stream_abort_locked(lerr);
                xSemaphoreGive(s_lock);
                set_err(err_buf, err_len, lerr);
                return ferr;
            }
            s_hdr_validated = true;
        }
    }

    if (s_hdr_validated && offset < len) {
        char lerr[96] = {0};
        esp_err_t ferr = raw_flash_write(bytes + offset, len - offset, lerr, sizeof(lerr));
        if (ferr != ESP_OK) {
            stream_abort_locked(lerr);
            xSemaphoreGive(s_lock);
            set_err(err_buf, err_len, lerr);
            return ferr;
        }
    }

    bool notify = false;
    portENTER_CRITICAL(&s_mux);
    s_status.bytes_written += (uint32_t)len;
    if (s_status.total_bytes > 0) {
        uint32_t pct = (uint32_t)(((uint64_t)s_status.bytes_written * 100ULL) / s_status.total_bytes);
        if (pct > 99U) pct = 99U;
        s_status.progress_pct = (uint8_t)pct;
        if (s_status.progress_pct >= s_last_notified_pct + 10U) {
            s_last_notified_pct = s_status.progress_pct;
            notify = true;
        }
    }
    portEXIT_CRITICAL(&s_mux);

    xSemaphoreGive(s_lock);
    if (notify) emit_notify();
    return ESP_OK;
}

static esp_err_t stream_finish(char *err_buf, size_t err_len)
{
    if (!s_lock || xSemaphoreTake(s_lock, pdMS_TO_TICKS(OTA_LOCK_TIMEOUT_MS)) != pdTRUE) {
        set_err(err_buf, err_len, "Таймаут блокировки OTA");
        return ESP_ERR_TIMEOUT;
    }
    if (!s_stream_open || !s_hdr_validated) {
        stream_abort_locked("Неполный образ прошивки (< 288 байт)");
        xSemaphoreGive(s_lock);
        set_err(err_buf, err_len, "Неполный образ прошивки (< 288 байт)");
        return ESP_ERR_INVALID_SIZE;
    }

    portENTER_CRITICAL(&s_mux);
    s_status.state = HMI_OTA_VERIFYING;
    portEXIT_CRITICAL(&s_mux);

    esp_err_t err = esp_ota_end(s_ota_handle);
    s_ota_handle = 0;
    if (err != ESP_OK) {
        char msg[96];
        snprintf(msg, sizeof(msg), "Ошибка SHA-256 образа: %s", esp_err_to_name(err));
        stream_abort_locked(msg);
        xSemaphoreGive(s_lock);
        set_err(err_buf, err_len, msg);
        return err;
    }

    err = esp_ota_set_boot_partition(s_update_part);
    if (err != ESP_OK) {
        char msg[96];
        snprintf(msg, sizeof(msg), "esp_ota_set_boot_partition: %s", esp_err_to_name(err));
        stream_abort_locked(msg);
        xSemaphoreGive(s_lock);
        set_err(err_buf, err_len, msg);
        return err;
    }

    s_stream_open = false;
    portENTER_CRITICAL(&s_mux);
    s_status.progress_pct = 100;
    s_status.state = HMI_OTA_REBOOTING;
    s_status.last_error[0] = '\0';
    portEXIT_CRITICAL(&s_mux);

    xSemaphoreGive(s_lock);

    ESP_LOGI(TAG, "HMI OTA успешно записан (%lu байт, версия '%s'), рестарт через 1.5 с",
             (unsigned long)s_status.bytes_written, s_status.target_version);
    emit_notify();

    if (s_reboot_timer) {
        esp_timer_start_once(s_reboot_timer, OTA_REBOOT_DELAY_US);
    }
    return ESP_OK;
}

/* --- Фоновая задача скачивания прошивки по URL --- */

static void hmi_ota_pull_task(void *arg)
{
    (void)arg;
    char err_msg[96] = {0};

    ESP_LOGI(TAG, "Скачивание прошивки HMI с %s", s_pull_url);

    esp_http_client_config_t cfg = {
        .url               = s_pull_url,
        .timeout_ms        = 15000,
        .buffer_size       = OTA_CHUNK_SIZE,
        .keep_alive_enable = true,
    };

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        stream_abort("Ошибка инициализации HTTP-клиента");
        vTaskDelete(NULL);
        return;
    }

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        snprintf(err_msg, sizeof(err_msg), "Сервер OTA недоступен: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        stream_abort(err_msg);
        vTaskDelete(NULL);
        return;
    }

    int64_t clen = esp_http_client_fetch_headers(client);
    int code = esp_http_client_get_status_code(client);
    if (code != 200) {
        snprintf(err_msg, sizeof(err_msg), "Сервер OTA вернул HTTP %d", code);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        stream_abort(err_msg);
        vTaskDelete(NULL);
        return;
    }
    if (clen > 0) {
        if ((uint64_t)clen > HMI_OTA_MAX_IMAGE_SIZE) {
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            stream_abort("Размер файла на сервере > 3 МБ");
            vTaskDelete(NULL);
            return;
        }
        portENTER_CRITICAL(&s_mux);
        s_status.total_bytes = (uint32_t)clen;
        portEXIT_CRITICAL(&s_mux);
    }

    uint8_t *buf = malloc(OTA_CHUNK_SIZE);
    if (!buf) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        stream_abort("Недостаточно памяти для буфера OTA");
        vTaskDelete(NULL);
        return;
    }

    bool ok = true;
    while (1) {
        int r = esp_http_client_read(client, (char *)buf, OTA_CHUNK_SIZE);
        if (r < 0) {
            stream_abort("Обрыв сети при скачивании прошивки");
            ok = false;
            break;
        }
        if (r == 0) {
            if (esp_http_client_is_complete_data_received(client)) break;
            stream_abort("Неполная передача файла прошивки");
            ok = false;
            break;
        }
        if (stream_write(buf, (size_t)r, err_msg, sizeof(err_msg)) != ESP_OK) {
            ok = false;
            break;
        }
    }

    free(buf);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (ok) {
        stream_finish(err_msg, sizeof(err_msg));
    }
    vTaskDelete(NULL);
}

esp_err_t ota_hmi_start_pull(const char *url, char *err_buf, size_t err_len)
{
    hmi_net_config_t net_cfg;
    hmi_config_get(&net_cfg);
    const char *effective_url = (url && url[0] != '\0') ? url : net_cfg.hmi_ota_url;
    if (strncmp(effective_url, "http://", 7) != 0 && strncmp(effective_url, "https://", 8) != 0) {
        set_err(err_buf, err_len, "Некорректный URL прошивки");
        return ESP_ERR_INVALID_ARG;
    }
    if (strlen(effective_url) >= OTA_URL_MAX_LEN) {
        set_err(err_buf, err_len, "Слишком длинный URL");
        return ESP_ERR_INVALID_ARG;
    }

    if (!s_lock || xSemaphoreTake(s_lock, pdMS_TO_TICKS(OTA_LOCK_TIMEOUT_MS)) != pdTRUE) {
        set_err(err_buf, err_len, "Таймаут блокировки OTA");
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t r = stream_begin(HMI_OTA_PULLING, 0, err_buf, err_len);
    if (r != ESP_OK) {
        xSemaphoreGive(s_lock);
        return r;
    }

    snprintf(s_pull_url, sizeof(s_pull_url), "%s", effective_url);
    BaseType_t ok = xTaskCreate(hmi_ota_pull_task, "hmi_ota_pull", 8192, NULL, 3, NULL);
    xSemaphoreGive(s_lock);

    if (ok != pdPASS) {
        stream_abort("Не удалось запустить задачу hmi_ota_pull");
        set_err(err_buf, err_len, "Не удалось запустить задачу hmi_ota_pull");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t ota_hmi_rollback(char *err_buf, size_t err_len)
{
    if (!esp_ota_check_rollback_is_possible()) {
        set_err(err_buf, err_len, "Нет валидной прошивки во втором слоте");
        return ESP_ERR_NOT_FOUND;
    }
    portENTER_CRITICAL(&s_mux);
    s_status.state = HMI_OTA_REBOOTING;
    portEXIT_CRITICAL(&s_mux);
    emit_notify();

    ESP_LOGW(TAG, "Ручной откат прошивки HMI...");
    return esp_ota_mark_app_invalid_rollback_and_reboot();
}

/* --- HTTP обработчики встроенного веб-сервера экрана (порт 80) --- */

static esp_err_t send_json_resp(httpd_req_t *req, const char *status, cJSON *root)
{
    char *s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!s) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "JSON alloc");
        return ESP_FAIL;
    }
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, s, strlen(s));
    free(s);
    return ESP_OK;
}

static esp_err_t send_err_resp(httpd_req_t *req, const char *status, const char *msg)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "error", msg ? msg : "error");
    return send_json_resp(req, status, root);
}

static esp_err_t http_index_get(httpd_req_t *req)
{
    if (!check_http_auth(req)) return ESP_OK;
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, HMI_OTA_HTML, sizeof(HMI_OTA_HTML) - 1);
}

static esp_err_t http_status_get(httpd_req_t *req)
{
    if (!check_http_auth(req)) return ESP_OK;
    hmi_ota_status_t st;
    ota_hmi_get_status(&st);

    char ip_buf[24] = {0};
    eth_get_ip_str(ip_buf, sizeof(ip_buf));

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "device", "ro_hmi");
    cJSON_AddStringToObject(root, "ip", ip_buf);
    cJSON_AddStringToObject(root, "mdns", "ro-hmi.local");
    cJSON_AddStringToObject(root, "state", ota_hmi_state_str(st.state));
    cJSON_AddNumberToObject(root, "progress", st.progress_pct);
    cJSON_AddNumberToObject(root, "bytes_written", st.bytes_written);
    cJSON_AddNumberToObject(root, "total_bytes", st.total_bytes);
    cJSON_AddBoolToObject(root, "pending_verify", st.pending_verify);
    cJSON_AddBoolToObject(root, "rollback_available", st.rollback_available);
    cJSON_AddBoolToObject(root, "allowed", st.state == HMI_OTA_IDLE || st.state == HMI_OTA_ERROR);
    cJSON_AddStringToObject(root, "version", st.running_version);
    cJSON_AddStringToObject(root, "target_version", st.target_version);
    cJSON_AddStringToObject(root, "partition", st.running_partition);
    cJSON_AddStringToObject(root, "next_partition", st.next_partition);
    cJSON_AddStringToObject(root, "build_date", st.build_date);
    cJSON_AddStringToObject(root, "error", st.last_error);
    return send_json_resp(req, "200 OK", root);
}

static esp_err_t http_upload_post(httpd_req_t *req)
{
    if (!check_http_auth(req)) return ESP_OK;
    if (req->content_len == 0 || req->content_len > HMI_OTA_MAX_IMAGE_SIZE) {
        return send_err_resp(req, "400 Bad Request", "Некорректный размер файла (ожидается до 3 МБ)");
    }

    char err_msg[96] = {0};
    if (!s_lock || xSemaphoreTake(s_lock, pdMS_TO_TICKS(OTA_LOCK_TIMEOUT_MS)) != pdTRUE) {
        return send_err_resp(req, "503 Service Unavailable", "Менеджер OTA занят");
    }
    esp_err_t err = stream_begin(HMI_OTA_RECEIVING, (uint32_t)req->content_len, err_msg, sizeof(err_msg));
    xSemaphoreGive(s_lock);
    if (err != ESP_OK) {
        return send_err_resp(req, "409 Conflict", err_msg);
    }

    char *buf = malloc(OTA_CHUNK_SIZE);
    if (!buf) {
        stream_abort("Недостаточно памяти для HTTP-буфера");
        return send_err_resp(req, "500 Internal Server Error", "Out of memory");
    }

    size_t rem = req->content_len;
    int retries = 0;
    while (rem > 0) {
        size_t chunk = (rem < OTA_CHUNK_SIZE) ? rem : OTA_CHUNK_SIZE;
        int n = httpd_req_recv(req, buf, chunk);
        if (n <= 0) {
            if (n == HTTPD_SOCK_ERR_TIMEOUT && ++retries <= 5) continue;
            free(buf);
            stream_abort("Обрыв соединения при загрузке прошивки");
            return ESP_FAIL;
        }
        retries = 0;
        if (stream_write(buf, (size_t)n, err_msg, sizeof(err_msg)) != ESP_OK) {
            free(buf);
            httpd_resp_set_hdr(req, "Connection", "close");
            return send_err_resp(req, "400 Bad Request", err_msg);
        }
        rem -= (size_t)n;
    }
    free(buf);

    if (stream_finish(err_msg, sizeof(err_msg)) != ESP_OK) {
        return send_err_resp(req, "400 Bad Request", err_msg);
    }

    hmi_ota_status_t st;
    ota_hmi_get_status(&st);
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddStringToObject(resp, "version", st.target_version);
    cJSON_AddStringToObject(resp, "partition", st.next_partition);
    cJSON_AddNumberToObject(resp, "reboot_in_ms", 1500);
    return send_json_resp(req, "200 OK", resp);
}

static esp_err_t http_pull_post(httpd_req_t *req)
{
    if (!check_http_auth(req)) return ESP_OK;
    char body[384] = {0};
    if (req->content_len > 0 && req->content_len < sizeof(body)) {
        int n = httpd_req_recv(req, body, req->content_len);
        if (n > 0) body[n] = '\0';
    }

    const char *url = NULL;
    cJSON *root = (body[0] != '\0') ? cJSON_Parse(body) : NULL;
    if (root) {
        cJSON *ju = cJSON_GetObjectItem(root, "url");
        if (ju && cJSON_IsString(ju)) url = ju->valuestring;
    }

    char err_msg[96] = {0};
    if (url && url[0] != '\0') {
        hmi_config_save_ota_urls(url, NULL);
    }
    esp_err_t err = ota_hmi_start_pull(url, err_msg, sizeof(err_msg));
    if (root) cJSON_Delete(root);

    if (err != ESP_OK) {
        return send_err_resp(req, (err == ESP_ERR_INVALID_STATE) ? "409 Conflict" : "400 Bad Request", err_msg);
    }
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    return send_json_resp(req, "200 OK", resp);
}

static esp_err_t http_rollback_post(httpd_req_t *req)
{
    if (!check_http_auth(req)) return ESP_OK;
    char err_msg[96] = {0};
    esp_err_t err = ota_hmi_rollback(err_msg, sizeof(err_msg));
    if (err != ESP_OK) {
        return send_err_resp(req, "404 Not Found", err_msg);
    }
    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    return send_json_resp(req, "200 OK", resp);
}

static esp_err_t http_mqtt_cfg_get(httpd_req_t *req)
{
    if (!check_http_auth(req)) return ESP_OK;

    hmi_net_config_t cfg;
    hmi_config_get(&cfg);

    bool mqtt_ok = mqtt_client_is_connected();
    bool plc_online = false;
    char plc_ip[24] = {0};
    if (plant_data_lock(10)) {
        const plant_data_t *pd = plant_data_get();
        plc_online = pd->controller_online;
        snprintf(plc_ip, sizeof(plc_ip), "%s", pd->plc_ota.ip);
        plant_data_unlock();
    }

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "broker_uri", cfg.broker_uri);
    cJSON_AddStringToObject(root, "username", cfg.username);
    cJSON_AddStringToObject(root, "password", cfg.password[0] ? "***" : "");
    cJSON_AddStringToObject(root, "hmi_ota_url", cfg.hmi_ota_url);
    cJSON_AddStringToObject(root, "plc_ota_url", cfg.plc_ota_url);
    cJSON_AddBoolToObject(root, "mqtt_connected", mqtt_ok);
    cJSON_AddBoolToObject(root, "controller_online", plc_online);
    cJSON_AddStringToObject(root, "plc_ip", plc_ip);
    cJSON_AddStringToObject(root, "mdns", "ro-hmi.local");
    return send_json_resp(req, "200 OK", root);
}

static esp_err_t http_mqtt_cfg_post(httpd_req_t *req)
{
    if (!check_http_auth(req)) return ESP_OK;
    char body[640] = {0};
    if (req->content_len <= 0 || req->content_len >= (int)sizeof(body)) {
        return send_err_resp(req, "400 Bad Request", "Некорректный размер JSON");
    }
    int n = httpd_req_recv(req, body, req->content_len);
    if (n <= 0) {
        return send_err_resp(req, "400 Bad Request", "Ошибка чтения тела запроса");
    }
    body[n] = '\0';

    cJSON *root = cJSON_Parse(body);
    if (!root) {
        return send_err_resp(req, "400 Bad Request", "Некорректный JSON");
    }

    hmi_net_config_t cur;
    hmi_config_get(&cur);

    cJSON *j_uri  = cJSON_GetObjectItemCaseSensitive(root, "broker_uri");
    cJSON *j_user = cJSON_GetObjectItemCaseSensitive(root, "username");
    cJSON *j_pass = cJSON_GetObjectItemCaseSensitive(root, "password");
    cJSON *j_hurl = cJSON_GetObjectItemCaseSensitive(root, "hmi_ota_url");
    cJSON *j_purl = cJSON_GetObjectItemCaseSensitive(root, "plc_ota_url");

    const char *uri  = (j_uri  && cJSON_IsString(j_uri))  ? j_uri->valuestring  : cur.broker_uri;
    const char *user = (j_user && cJSON_IsString(j_user)) ? j_user->valuestring : NULL;
    const char *pass = (j_pass && cJSON_IsString(j_pass)) ? j_pass->valuestring : NULL;
    const char *hurl = (j_hurl && cJSON_IsString(j_hurl)) ? j_hurl->valuestring : NULL;
    const char *purl = (j_purl && cJSON_IsString(j_purl)) ? j_purl->valuestring : NULL;

    esp_err_t err = hmi_config_save_mqtt(uri, user, pass);
    if (err == ESP_OK && (hurl || purl)) {
        err = hmi_config_save_ota_urls(hurl, purl);
    }
    cJSON_Delete(root);

    if (err != ESP_OK) {
        return send_err_resp(req, "400 Bad Request", "Проверьте формат mqtt://... и http://...");
    }

    mqtt_client_reconnect();

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", true);
    return send_json_resp(req, "200 OK", resp);
}

esp_err_t ota_hmi_start_http_server(void)
{
#if CONFIG_HMI_OTA_HTTP_ENABLE
    if (s_httpd) return ESP_OK;

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 12;
    cfg.stack_size = 6144;
    cfg.lru_purge_enable = true;

    esp_err_t ret = httpd_start(&s_httpd, &cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Не удалось запустить HTTP OTA-сервер HMI: %s", esp_err_to_name(ret));
        return ret;
    }

    static const httpd_uri_t uris[] = {
        {"/",                    HTTP_GET,  http_index_get,     NULL},
        {"/api/v1/ota/status",   HTTP_GET,  http_status_get,    NULL},
        {"/api/v1/ota/upload",   HTTP_POST, http_upload_post,   NULL},
        {"/api/v1/ota/pull",     HTTP_POST, http_pull_post,     NULL},
        {"/api/v1/ota/rollback", HTTP_POST, http_rollback_post, NULL},
        {"/api/v1/config/mqtt",  HTTP_GET,  http_mqtt_cfg_get,  NULL},
        {"/api/v1/config/mqtt",  HTTP_POST, http_mqtt_cfg_post, NULL},
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(s_httpd, &uris[i]);
    }
    ESP_LOGI(TAG, "HTTP OTA-сервер панели HMI запущен на порту 80");
#endif
    return ESP_OK;
}

#endif /* !LVGL_LIVE_PREVIEW */
