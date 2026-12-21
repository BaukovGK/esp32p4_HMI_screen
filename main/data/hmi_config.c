/**
 * @file hmi_config.c
 * @brief Хранение настроек MQTT и OTA панели HMI в NVS (раздел "hmi_cfg").
 */
#ifndef LVGL_LIVE_PREVIEW

#include "hmi_config.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"

#include <stdio.h>
#include <string.h>

static const char *TAG = "hmi_cfg";
#define HMI_CFG_NVS_NS "hmi_cfg"

static SemaphoreHandle_t s_cfg_mutex = NULL;
static hmi_net_config_t  s_cfg;
static bool              s_inited = false;

static void load_kconfig_defaults(hmi_net_config_t *dst)
{
    memset(dst, 0, sizeof(*dst));
    snprintf(dst->broker_uri,  sizeof(dst->broker_uri),  "%s", CONFIG_MQTT_BROKER_URI);
    snprintf(dst->username,    sizeof(dst->username),    "%s", CONFIG_MQTT_USERNAME);
    snprintf(dst->password,    sizeof(dst->password),    "%s", CONFIG_MQTT_PASSWORD);
    snprintf(dst->hmi_ota_url, sizeof(dst->hmi_ota_url), "%s", CONFIG_HMI_OTA_DEFAULT_URL);
    snprintf(dst->plc_ota_url, sizeof(dst->plc_ota_url), "%s", CONFIG_PLC_OTA_DEFAULT_URL);
}

static void nvs_read_str_opt(nvs_handle_t h, const char *key, char *dst, size_t max_len)
{
    size_t required = 0;
    if (nvs_get_str(h, key, NULL, &required) == ESP_OK && required > 0 && required <= max_len) {
        nvs_get_str(h, key, dst, &required);
    }
}

esp_err_t hmi_config_init(void)
{
    if (!s_cfg_mutex) {
        s_cfg_mutex = xSemaphoreCreateMutex();
        if (!s_cfg_mutex) return ESP_ERR_NO_MEM;
    }

    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    load_kconfig_defaults(&s_cfg);

    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(HMI_CFG_NVS_NS, NVS_READONLY, &h);
    if (err == ESP_OK) {
        nvs_read_str_opt(h, "broker_uri",  s_cfg.broker_uri,  sizeof(s_cfg.broker_uri));
        nvs_read_str_opt(h, "mqtt_user",   s_cfg.username,    sizeof(s_cfg.username));
        nvs_read_str_opt(h, "mqtt_pass",   s_cfg.password,    sizeof(s_cfg.password));
        nvs_read_str_opt(h, "hmi_ota_url", s_cfg.hmi_ota_url, sizeof(s_cfg.hmi_ota_url));
        nvs_read_str_opt(h, "plc_ota_url", s_cfg.plc_ota_url, sizeof(s_cfg.plc_ota_url));
        nvs_close(h);
        ESP_LOGI(TAG, "Загружен NVS-конфиг HMI: broker=%s user=%s",
                 s_cfg.broker_uri, s_cfg.username[0] ? s_cfg.username : "<anon>");
    } else {
        ESP_LOGI(TAG, "NVS '%s' пуст — используются дефолты Kconfig (broker=%s)",
                 HMI_CFG_NVS_NS, s_cfg.broker_uri);
    }
    s_inited = true;
    xSemaphoreGive(s_cfg_mutex);
    return ESP_OK;
}

void hmi_config_get(hmi_net_config_t *out)
{
    if (!out) return;
    if (!s_inited) {
        load_kconfig_defaults(out);
        return;
    }
    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    *out = s_cfg;
    xSemaphoreGive(s_cfg_mutex);
}

esp_err_t hmi_config_save_mqtt(const char *broker_uri,
                               const char *username,
                               const char *password)
{
    if (!broker_uri ||
        (strncmp(broker_uri, "mqtt://", 7) != 0 && strncmp(broker_uri, "mqtts://", 8) != 0) ||
        strlen(broker_uri) >= sizeof(s_cfg.broker_uri)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (username && strlen(username) >= sizeof(s_cfg.username)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (password && strlen(password) >= sizeof(s_cfg.password)) {
        return ESP_ERR_INVALID_ARG;
    }

    if (!s_inited) {
        esp_err_t ir = hmi_config_init();
        if (ir != ESP_OK) return ir;
    }

    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(HMI_CFG_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;

    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    snprintf(s_cfg.broker_uri, sizeof(s_cfg.broker_uri), "%s", broker_uri);
    if (username != NULL) {
        snprintf(s_cfg.username, sizeof(s_cfg.username), "%s", username);
    }
    if (password != NULL && strcmp(password, "***") != 0) {
        snprintf(s_cfg.password, sizeof(s_cfg.password), "%s", password);
    }

    err = nvs_set_str(h, "broker_uri", s_cfg.broker_uri);
    if (err == ESP_OK) err = nvs_set_str(h, "mqtt_user", s_cfg.username);
    if (err == ESP_OK) err = nvs_set_str(h, "mqtt_pass", s_cfg.password);
    if (err == ESP_OK) err = nvs_commit(h);
    xSemaphoreGive(s_cfg_mutex);

    nvs_close(h);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Сохранены настройки MQTT в NVS: broker=%s user=%s",
                 s_cfg.broker_uri, s_cfg.username);
    }
    return err;
}

esp_err_t hmi_config_save_ota_urls(const char *hmi_ota_url,
                                   const char *plc_ota_url)
{
    if (hmi_ota_url && hmi_ota_url[0] != '\0') {
        if ((strncmp(hmi_ota_url, "http://", 7) != 0 && strncmp(hmi_ota_url, "https://", 8) != 0) ||
            strlen(hmi_ota_url) >= sizeof(s_cfg.hmi_ota_url)) {
            return ESP_ERR_INVALID_ARG;
        }
    }
    if (plc_ota_url && plc_ota_url[0] != '\0') {
        if ((strncmp(plc_ota_url, "http://", 7) != 0 && strncmp(plc_ota_url, "https://", 8) != 0) ||
            strlen(plc_ota_url) >= sizeof(s_cfg.plc_ota_url)) {
            return ESP_ERR_INVALID_ARG;
        }
    }

    if (!s_inited) {
        esp_err_t ir = hmi_config_init();
        if (ir != ESP_OK) return ir;
    }

    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(HMI_CFG_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;

    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    if (hmi_ota_url && hmi_ota_url[0] != '\0') {
        snprintf(s_cfg.hmi_ota_url, sizeof(s_cfg.hmi_ota_url), "%s", hmi_ota_url);
        err = nvs_set_str(h, "hmi_ota_url", s_cfg.hmi_ota_url);
    }
    if (err == ESP_OK && plc_ota_url && plc_ota_url[0] != '\0') {
        snprintf(s_cfg.plc_ota_url, sizeof(s_cfg.plc_ota_url), "%s", plc_ota_url);
        err = nvs_set_str(h, "plc_ota_url", s_cfg.plc_ota_url);
    }
    if (err == ESP_OK) err = nvs_commit(h);
    xSemaphoreGive(s_cfg_mutex);

    nvs_close(h);
    return err;
}

#endif /* !LVGL_LIVE_PREVIEW */
