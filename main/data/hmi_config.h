/**
 * @file hmi_config.h
 * @brief Энергонезависимая runtime-конфигурация сетевых параметров панели HMI (NVS: "hmi_cfg").
 *
 * Позволяет изменять адрес MQTT-брокера, логин/пароль и URL серверов OTA
 * через встроенный веб-интерфейс экрана (http://ro-hmi.local/), скрипт автопривязки
 * provision_devices.sh или напрямую с сенсорного экрана («Настройки -> Сеть»)
 * без перекомпиляции прошивки в ESP-IDF и без подключения по USB.
 */
#pragma once

#include "mqtt_app.h" /* esp_err_t в т.ч. для LVGL_LIVE_PREVIEW */
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char broker_uri[128];   /* Например: mqtt://192.168.88.10:1883 или mqtt://ro-server.local:1883 */
    char username[64];      /* Логин MQTT (по умолчанию ro_hmi) */
    char password[64];      /* Пароль MQTT */
    char hmi_ota_url[256];  /* URL образа ro_hmi.bin на Orange Pi 5 (:8088) */
    char plc_ota_url[256];  /* URL образа basic.bin для команды ПЛК */
} hmi_net_config_t;

/** Инициализация модуля и загрузка сохранённых параметров из NVS (fallback на Kconfig) */
esp_err_t hmi_config_init(void);

/** Потокобезопасное копирование текущей конфигурации */
void hmi_config_get(hmi_net_config_t *out);

/**
 * Сохранить параметры MQTT в NVS.
 * Если password == NULL или равен "***", текущий пароль не перезаписывается.
 * Если username == NULL, текущий логин не перезаписывается.
 */
esp_err_t hmi_config_save_mqtt(const char *broker_uri,
                               const char *username,
                               const char *password);

/** Сохранить URL серверов OTA (HMI и/или ПЛК) в NVS */
esp_err_t hmi_config_save_ota_urls(const char *hmi_ota_url,
                                   const char *plc_ota_url);

#ifdef __cplusplus
}
#endif
