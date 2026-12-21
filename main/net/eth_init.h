/**
 * @file eth_init.h
 * @brief Заголовочный файл модуля инициализации Ethernet.
 *
 * Предоставляет API для инициализации проводного Ethernet-соединения
 * на ESP32-P4 (встроенный EMAC + PHY IP101) и ожидания получения IP-адреса.
 * Используется для подключения HMI-дисплея к локальной сети
 * перед запуском MQTT-клиента.
 */
#pragma once

#ifndef LVGL_LIVE_PREVIEW
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#else
#include "mqtt_app.h"
#endif
#include <stddef.h>

/**
 * Инициализация Ethernet (встроенный EMAC) и подключение к сети.
 *
 * Настраивает внутренний MAC, PHY IP101, создает сетевой интерфейс,
 * регистрирует обработчики событий и запускает Ethernet-драйвер.
 * При ошибке на любом этапе автоматически очищает созданные ресурсы.
 *
 * @return ESP_OK при успехе, код ошибки при неудаче
 */
esp_err_t eth_init(void);

/**
 * Деинициализация Ethernet и освобождение ресурсов.
 *
 * Останавливает Ethernet-драйвер и освобождает выделенные ресурсы:
 * eth_handle, MAC, PHY, сетевой интерфейс.
 * Может быть вызвана после eth_init() для graceful shutdown.
 *
 * @return ESP_OK при успехе, код ошибки при неудаче
 */
esp_err_t eth_deinit(void);

/**
 * Блокирующее ожидание получения IP-адреса по Ethernet.
 *
 * Ожидает, пока DHCP-сервер или статическая конфигурация
 * не назначит IP-адрес Ethernet-интерфейсу.
 *
 * @param timeout_ticks Максимальное время ожидания в тиках FreeRTOS
 * @return ESP_OK если IP получен, ESP_ERR_TIMEOUT при превышении таймаута
 */
#ifndef LVGL_LIVE_PREVIEW
esp_err_t eth_wait_for_ip(TickType_t timeout_ticks);
#endif

/** Получить строковое представление текущего IPv4-адреса Ethernet (или "—" при отсутствии линка) */
void eth_get_ip_str(char *buf, size_t len);
