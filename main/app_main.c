#ifndef LVGL_LIVE_PREVIEW
/**
 * @file app_main.c
 * @brief Точка входа прошивки HMI-дисплея установки обратного осмоса (ESP32-P4).
 *
 * Последовательность инициализации:
 *   1. NVS Flash — энергонезависимое хранилище (нужно для драйверов и настроек)
 *   2. Инициализация общей шины I2C (для MCU дисплея и тач-контроллера)
 *   3. Инициализация дисплея MIPI DSI 1280x800 (контроллер JD9365, аппаратный сброс GPIO 27)
 *   4. Инициализация сенсорного контроллера GT911
 *   5. Хранилище данных установки (plant_data)
 *   6. Кольцевой буфер аварий (alarm_ring)
 *   7. Установка языка интерфейса (русский)
 *   8. Запуск UI-фреймворка (экраны, навигация, панель аварий)
 *   9. Ethernet — проводная сеть для связи с основным контроллером ESP32-S3
 *  10. Ожидание получения IP-адреса по Ethernet (таймаут 10 с)
 *  11. Запуск MQTT-клиента для обмена данными с основным контроллером
 */

#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_heap_caps.h"

// Общая шина I2C для периферии платы (MCU дисплея, тач-контроллер)
#include "board_i2c.h"
// Модуль инициализации дисплея (MIPI DSI + LVGL)
#include "display_init.h"
// Модуль инициализации сенсорной панели (I2C + LVGL)
#include "touch_init.h"
// Модуль инициализации Ethernet-соединения
#include "eth_init.h"
// Хранилище параметров установки обратного осмоса
#include "plant_data.h"
// Runtime-конфигурация MQTT и OTA в NVS (без перепрошивки)
#include "hmi_config.h"
// Фоновый воркер асинхронной записи уставок в NVS (Top-11 fix)
#include "nvs_worker.h"
// Кольцевой буфер для хранения истории аварий
#include "alarm_ring.h"
// Модуль интернационализации (i18n)
#include "lang.h"
// Главный модуль пользовательского интерфейса (LVGL-экраны)
#include "ui_main.h"
// MQTT-клиент для связи с основным контроллером
#include "mqtt_app.h"
// Сетевое обновление прошивки HMI (HTTP + MQTT Pull + автооткат)
#include "ota_hmi.h"

#define ETH_WAIT_TIMEOUT_MS  10000

static const char *TAG = "app_main"; // Тег для логирования через ESP_LOG

/**
 * Главная функция приложения (точка входа FreeRTOS).
 * Выполняет последовательную инициализацию всех подсистем HMI:
 * хранилище, сеть, данные, дисплей, тач, UI, MQTT.
 * После инициализации управление передаётся LVGL-циклу и MQTT-задаче.
 */
void app_main(void)
{
    /* 1. NVS Flash — энергонезависимое хранилище (необходимо для Ethernet-драйверов и настроек) */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        // Если NVS повреждён или обновлён — стираем и инициализируем заново
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    ESP_LOGI(TAG, "NVS flash initialized");

    /* 1a. Загрузка сетевой конфигурации HMI (MQTT URI, логин/пароль, URL OTA) из NVS */
    hmi_config_init();

    /* 2. Инициализация I2C шины ДО дисплея (как в Waveshare BSP).
     *    Компонент waveshare/esp_lcd_jd9365_10_1 внутри вызывает i2c_bus_create(),
     *    который через i2c_master_get_bus_handle() обнаружит уже существующую шину
     *    и переиспользует её вместо создания новой. */
    ESP_ERROR_CHECK(board_i2c_init());
    ESP_LOGI(TAG, "I2C bus initialized");

    /* 3. Инициализация дисплея 10.1" (MIPI DSI, контроллер JD9365, 1280x800)
     *    I2C MCU pre-init (0x45) выполняется внутри компонента — переиспользует нашу шину. */
    lv_display_t *disp = display_init();
    if (disp == NULL) {
        // Без дисплея HMI бесполезен: оператор не видит состояние установки.
        // Возврат из app_main оставил бы FreeRTOS со «зомби» idle-task без UI и MQTT —
        // оператор не понимал бы что произошло. Перезапуск даёт шанс на восстановление
        // (например, при кратковременном сбое питания LDO или DSI PHY).
        ESP_LOGE(TAG, "display_init failed - restarting in 3s");
        vTaskDelay(pdMS_TO_TICKS(3000));
        esp_restart();
    }
    ESP_LOGI(TAG, "Display initialized (1280x800)");

    /* 4. Инициализация сенсорного контроллера GT911 (ёмкостный, I2C) */
    lv_indev_t *indev = touch_init(disp);
    if (indev == NULL) {
        // Тач некритичен — продолжаем без него (для отладки)
        ESP_LOGW(TAG, "Touch initialization failed, continuing without touch");
    } else {
        ESP_LOGI(TAG, "Touch controller initialized");
    }

    /* 5. Инициализация хранилища данных установки (давления, расходы, состояния клапанов и т.д.) */
    plant_data_init();
    ESP_LOGI(TAG, "Plant data store initialized");

    /* 5a. Воркер асинхронной записи NVS (Top-11): UI больше не блокируется
     *     на flash-write (10..100 мс). Некритично — при ошибке plant_data
     *     сделает синхронный fallback. */
    ret = nvs_worker_init();
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "NVS worker started");
    } else {
        ESP_LOGW(TAG, "NVS worker init failed: %s — saves will run synchronously",
                 esp_err_to_name(ret));
    }

    /* 6. Инициализация кольцевого буфера аварий (хранение истории аварийных событий) */
    alarm_ring_init();
    ESP_LOGI(TAG, "Alarm ring initialized");

    /* 7. Модуль i18n: по умолчанию русский, NVS-override загружается внутри lang_init() */
    lang_init(LANG_RU);
    ESP_LOGI(TAG, "Language initialized");

    /* 8. Запуск UI-фреймворка (создание экранов, навигационной панели, панели аварий) */
    ui_init(disp);
    /* Первый принудительный рендер кадра ДО включения подсветки, чтобы не показать мусор VRAM */
    lv_refr_now(disp);
    if (backlight_set(100) != ESP_OK) {
        ESP_LOGW(TAG, "backlight_set(100) failed");
    }
    ESP_LOGI(TAG, "UI initialized and backlight enabled (100%%)");

    /* 8a. Инициализация OTA-менеджера (чтение версии/раздела, запуск 10с таймера анти-отката) */
    ret = ota_hmi_init();
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "HMI OTA manager initialized");
    } else {
        ESP_LOGW(TAG, "HMI OTA manager init failed: %s", esp_err_to_name(ret));
    }

    /* 9. Ethernet — некритичная ошибка: UI работает и без сети.
     *    Не блокируем старт приложения на 10 с ожиданием DHCP (eth_wait_for_ip):
     *    HTTP-сервер слушает INADDR_ANY:80, а MQTT-клиент автоматически подключится
     *    сразу после прихода IP_EVENT_ETH_GOT_IP. */
    ret = eth_init();
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "Ethernet initialized (non-blocking DHCP + mDNS ro-hmi.local)");
    } else {
        ESP_LOGW(TAG, "Ethernet init failed: %s, continuing without network", esp_err_to_name(ret));
    }

    /* 10. Запуск встроенного HTTP-сервера быстрой настройки и OTA (http://ro-hmi.local/) */
    ret = ota_hmi_start_http_server();
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "HMI HTTP OTA server start failed: %s", esp_err_to_name(ret));
    }

    /* 11. Запуск MQTT-клиента (параметры брокера берутся из NVS hmi_config) */
    ret = mqtt_client_start();
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "MQTT client started");
    } else {
        ESP_LOGE(TAG, "MQTT client start failed: %s", esp_err_to_name(ret));
    }

    /* 12. Регистрация ключевых задач в Task WDT.
     *     LVGL создаёт свою задачу внутри esp_lvgl_port_init() с именем "taskLVGL".
     *     MQTT-клиент создаёт задачу внутри esp_mqtt_client_start().
     *     Без регистрации бесконечный цикл в обработчике UI не вызовет рестарт. */
    {
        TaskHandle_t lvgl_task = xTaskGetHandle("taskLVGL");
        if (lvgl_task) {
            esp_err_t err = esp_task_wdt_add(lvgl_task);
            if (err == ESP_OK) {
                ESP_LOGI(TAG, "LVGL task added to WDT");
            } else {
                ESP_LOGW(TAG, "esp_task_wdt_add(taskLVGL) failed: %s", esp_err_to_name(err));
            }
        } else {
            ESP_LOGW(TAG, "LVGL task handle not found by name 'taskLVGL'");
        }
        /* TODO: Регистрация MQTT-задачи требует уточнения имени задачи внутри
         *       esp_mqtt_client_start() — может различаться по версиям ESP-IDF MQTT component.
         *       После уточнения добавить вызов esp_task_wdt_add() для MQTT handle. */
    }

    /* 13. Логирование baseline памяти после инициализации */
    ESP_LOGI(TAG, "Initialization complete: free heap = %lu, min heap = %lu, "
                  "free internal = %lu (min %lu), free PSRAM = %lu",
             (unsigned long)esp_get_free_heap_size(),
             (unsigned long)esp_get_minimum_free_heap_size(),
             (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned long)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             (unsigned long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}
#endif /* !LVGL_LIVE_PREVIEW */
