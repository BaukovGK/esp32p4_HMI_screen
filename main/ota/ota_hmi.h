/**
 * @file ota_hmi.h
 * @brief Сервис сетевого обновления прошивки (OTA) для сенсорной панели HMI (ESP32-P4).
 *
 * Поддерживает:
 *  - Автоматическое подтверждение загрузки через 10 с стабильной работы UI (отмена rollback загрузчика)
 *  - Проверку заголовка образа до стирания flash (magic 0xE9, chip_id ESP32-P4 0x0012, project_name "ro_hmi")
 *  - Встроенный HTTP-сервер на порту 80 (веб-страница загрузки .bin + /api/v1/ota/{status,upload,pull,rollback})
 *  - Фоновое скачивание прошивки по URL (HTTP/HTTPS Pull с Orange Pi 5 или по команде MQTT ro_hmi/command/ota)
 */
#pragma once

#ifndef LVGL_LIVE_PREVIEW
#include "esp_err.h"
#else
#include "mqtt_app.h" /* esp_err_t stub в режиме превью */
#endif

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HMI_OTA_MAX_IMAGE_SIZE   (3U * 1024U * 1024U)
#define HMI_OTA_HEADER_MIN_BYTES 288U
#define HMI_OTA_CHIP_ID_ESP32P4  0x0012U

typedef enum {
    HMI_OTA_IDLE = 0,
    HMI_OTA_RECEIVING,
    HMI_OTA_PULLING,
    HMI_OTA_VERIFYING,
    HMI_OTA_REBOOTING,
    HMI_OTA_ERROR
} hmi_ota_state_t;

typedef struct {
    hmi_ota_state_t state;
    uint8_t         progress_pct;
    uint32_t        bytes_written;
    uint32_t        total_bytes;
    bool            pending_verify;
    bool            rollback_available;
    char            running_version[36];
    char            target_version[36];
    char            running_partition[20];
    char            next_partition[20];
    char            build_date[40];
    char            last_error[128];
} hmi_ota_status_t;

typedef void (*hmi_ota_notify_cb_t)(const hmi_ota_status_t *status);

/** Инициализация менеджера OTA и запуск 10-секундного таймера подтверждения новой прошивки */
esp_err_t ota_hmi_init(void);

/** Запуск встроенного HTTP-сервера OTA на порту 80 (если включён CONFIG_HMI_OTA_HTTP_ENABLE) */
esp_err_t ota_hmi_start_http_server(void);

/** Зарегистрировать callback уведомления (для публикации ro_hmi/status/ota) */
void ota_hmi_register_notify_cb(hmi_ota_notify_cb_t cb);

/** Получить атомарный снимок статуса OTA панели HMI */
void ota_hmi_get_status(hmi_ota_status_t *out);

/** Строковое название состояния OTA */
const char *ota_hmi_state_str(hmi_ota_state_t st);

/** URL прошивки ПЛК по умолчанию из конфигурации (для запуска с экрана Отладки) */
const char *ota_hmi_get_default_plc_url(void);

/**
 * Запустить фоновое скачивание и установку прошивки HMI по URL.
 * Если url == NULL или пуст, используется CONFIG_HMI_OTA_DEFAULT_URL.
 */
esp_err_t ota_hmi_start_pull(const char *url, char *err_buf, size_t err_len);

/** Выполнить откат на предыдущий валидный раздел HMI и перезагрузить панель */
esp_err_t ota_hmi_rollback(char *err_buf, size_t err_len);

/** Явно подтвердить текущую прошивку HMI (снять PENDING_VERIFY) */
esp_err_t ota_hmi_confirm_boot(void);

#ifdef __cplusplus
}
#endif
