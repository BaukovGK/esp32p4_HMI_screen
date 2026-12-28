/**
 * @file eth_init.c
 * @brief Инициализация Ethernet-интерфейса на встроенном EMAC контроллере ESP32-P4.
 *
 * Настраивает внутренний MAC, PHY-чип IP101, сетевой стек (netif),
 * регистрирует обработчики событий Ethernet/IP и запускает драйвер.
 * Используется для связи HMI-дисплея с основным контроллером RO-установки
 * через локальную сеть (MQTT-брокер на 192.168.1.1).
 */
#ifndef LVGL_LIVE_PREVIEW
#include "eth_init.h"
#include "esp_eth.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "esp_check.h"
#include "driver/gpio.h"
#include "freertos/event_groups.h"
#include "esp_timer.h"
#include "mdns.h"
#include "sdkconfig.h"
#include <stdio.h>
#include <string.h>

static const char *TAG = "eth";
static char s_ip_str[20] = "--";

/** Бит события FreeRTOS: IP-адрес получен по DHCP */
#define ETH_GOT_IP_BIT BIT0

/** Группа событий для синхронизации ожидания получения IP-адреса */
static EventGroupHandle_t s_eth_event_group = NULL;

/** Static storage for Ethernet driver handles (freed by eth_deinit) */
static esp_eth_handle_t s_eth_handle = NULL;
static esp_eth_mac_t *s_mac = NULL;
static esp_eth_phy_t *s_phy = NULL;
static esp_netif_t *s_eth_netif = NULL;

#if CONFIG_ETH_DHCP_FALLBACK_ENABLE
ESP_EVENT_DEFINE_BASE(RO_HMI_NET_EVENT);
enum {
    RO_HMI_NET_EVENT_DHCP_FALLBACK_TIMEOUT = 1,
};

static esp_timer_handle_t s_dhcp_fallback_timer = NULL;
static bool               s_eth_link_up         = false;
static bool               s_eth_got_dhcp_ip     = false;
static bool               s_eth_using_static_ip = false;
static uint32_t           s_eth_link_gen        = 0;
static volatile uint32_t  s_timer_armed_gen     = 0;

static void dhcp_fallback_timer_cb(void *arg)
{
    (void)arg;
    uint32_t gen = s_timer_armed_gen;
    (void)esp_event_post(RO_HMI_NET_EVENT, RO_HMI_NET_EVENT_DHCP_FALLBACK_TIMEOUT,
                         &gen, sizeof(gen), 0);
}

static void ro_hmi_net_event_handler(void *arg, esp_event_base_t event_base,
                                     int32_t event_id, void *event_data)
{
    (void)arg;
    (void)event_base;
    if (event_id != RO_HMI_NET_EVENT_DHCP_FALLBACK_TIMEOUT || !event_data) {
        return;
    }

    uint32_t ev_gen = *(const uint32_t *)event_data;
    if (!s_eth_link_up || s_eth_got_dhcp_ip || s_eth_using_static_ip ||
        ev_gen != s_eth_link_gen || !s_eth_netif) {
        return;
    }

    esp_err_t err = esp_netif_dhcpc_stop(s_eth_netif);
    if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        ESP_LOGE(TAG, "esp_netif_dhcpc_stop failed: %s", esp_err_to_name(err));
        return;
    }

    esp_netif_ip_info_t ip_info = {0};
    if (esp_netif_str_to_ip4(CONFIG_ETH_FALLBACK_STATIC_IP, &ip_info.ip) != ESP_OK ||
        esp_netif_str_to_ip4(CONFIG_ETH_FALLBACK_NETMASK, &ip_info.netmask) != ESP_OK ||
        esp_netif_str_to_ip4(CONFIG_ETH_FALLBACK_GATEWAY, &ip_info.gw) != ESP_OK) {
        ESP_LOGE(TAG, "Invalid fallback static IP configuration");
        return;
    }

    s_eth_using_static_ip = true;
    err = esp_netif_set_ip_info(s_eth_netif, &ip_info);
    if (err != ESP_OK) {
        s_eth_using_static_ip = false;
        ESP_LOGE(TAG, "esp_netif_set_ip_info failed: %s", esp_err_to_name(err));
        return;
    }

    esp_netif_dns_info_t dns_info = {0};
    dns_info.ip.type = ESP_IPADDR_TYPE_V4;
    dns_info.ip.u_addr.ip4 = ip_info.gw;
    (void)esp_netif_set_dns_info(s_eth_netif, ESP_NETIF_DNS_MAIN, &dns_info);

    ESP_LOGW(TAG, "DHCP timeout (%d ms) -> assigned fallback static IP %s/%s (gw %s)",
             CONFIG_ETH_DHCP_FALLBACK_TIMEOUT_MS,
             CONFIG_ETH_FALLBACK_STATIC_IP,
             CONFIG_ETH_FALLBACK_NETMASK,
             CONFIG_ETH_FALLBACK_GATEWAY);
}
#endif /* CONFIG_ETH_DHCP_FALLBACK_ENABLE */

/**
 * Обработчик событий Ethernet и IP.
 *
 * Обрабатывает следующие события:
 * - ETHERNET_EVENT_CONNECTED    -- физическое соединение установлено
 * - ETHERNET_EVENT_DISCONNECTED -- кабель отключен
 * - ETHERNET_EVENT_START        -- драйвер Ethernet запущен
 * - ETHERNET_EVENT_STOP         -- драйвер Ethernet остановлен
 * - IP_EVENT_ETH_GOT_IP         -- IP-адрес получен (DHCP/статика),
 *                                  устанавливает бит ETH_GOT_IP_BIT
 */
static void eth_event_handler(void *arg, esp_event_base_t event_base,
                              int32_t event_id, void *event_data)
{
    (void)arg;
    if (event_base == ETH_EVENT) {
        switch (event_id) {
        case ETHERNET_EVENT_CONNECTED:
            ESP_LOGI(TAG, "Ethernet link up");
#if CONFIG_ETH_DHCP_FALLBACK_ENABLE
            s_eth_link_up = true;
            s_eth_got_dhcp_ip = false;
            s_eth_using_static_ip = false;
            s_eth_link_gen++;
            if (s_eth_netif) {
                esp_netif_dhcp_status_t st = ESP_NETIF_DHCP_INIT;
                if (esp_netif_dhcpc_get_status(s_eth_netif, &st) == ESP_OK &&
                    st == ESP_NETIF_DHCP_STOPPED) {
                    (void)esp_netif_dhcpc_start(s_eth_netif);
                }
            }
            if (s_dhcp_fallback_timer) {
                (void)esp_timer_stop(s_dhcp_fallback_timer);
                s_timer_armed_gen = s_eth_link_gen;
                (void)esp_timer_start_once(s_dhcp_fallback_timer,
                                           (uint64_t)CONFIG_ETH_DHCP_FALLBACK_TIMEOUT_MS * 1000ULL);
                ESP_LOGI(TAG, "Waiting for DHCP (%d ms), fallback static IP: %s",
                         CONFIG_ETH_DHCP_FALLBACK_TIMEOUT_MS, CONFIG_ETH_FALLBACK_STATIC_IP);
            }
#endif
            break;
        case ETHERNET_EVENT_DISCONNECTED:
            ESP_LOGW(TAG, "Ethernet link down");
#if CONFIG_ETH_DHCP_FALLBACK_ENABLE
            s_eth_link_up = false;
            s_eth_got_dhcp_ip = false;
            s_eth_link_gen++;
            if (s_dhcp_fallback_timer) {
                (void)esp_timer_stop(s_dhcp_fallback_timer);
            }
            if (s_eth_using_static_ip && s_eth_netif) {
                s_eth_using_static_ip = false;
                /* Reset ip_info and restore DHCP client to INIT while link is down */
                (void)esp_netif_dhcpc_start(s_eth_netif);
            }
#endif
            snprintf(s_ip_str, sizeof(s_ip_str), "--");
            if (s_eth_event_group) {
                xEventGroupClearBits(s_eth_event_group, ETH_GOT_IP_BIT);
            }
            break;
        case ETHERNET_EVENT_START:
            ESP_LOGI(TAG, "Ethernet started");
            break;
        case ETHERNET_EVENT_STOP:
            ESP_LOGI(TAG, "Ethernet stopped");
            break;
        default:
            break;
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_ETH_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        const char *ip_src = "DHCP";
#if CONFIG_ETH_DHCP_FALLBACK_ENABLE
        if (s_eth_using_static_ip) {
            ip_src = "STATIC-FALLBACK";
        } else {
            s_eth_got_dhcp_ip = true;
            if (s_dhcp_fallback_timer) {
                (void)esp_timer_stop(s_dhcp_fallback_timer);
            }
        }
#endif
        snprintf(s_ip_str, sizeof(s_ip_str), IPSTR, IP2STR(&event->ip_info.ip));
        ESP_LOGI(TAG, "Got IP [%s]: %s (http://ro-hmi.local/)", ip_src, s_ip_str);
        if (s_eth_event_group) {
            xEventGroupSetBits(s_eth_event_group, ETH_GOT_IP_BIT);
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_ETH_LOST_IP) {
        ESP_LOGW(TAG, "Lost IP address");
        snprintf(s_ip_str, sizeof(s_ip_str), "--");
        if (s_eth_event_group) {
            xEventGroupClearBits(s_eth_event_group, ETH_GOT_IP_BIT);
        }
    }
}

/**
 * Инициализация Ethernet-интерфейса.
 *
 * Последовательность инициализации:
 * 1. Создание группы событий FreeRTOS для синхронизации
 * 2. Инициализация сетевого стека (esp_netif) и цикла событий
 * 3. Создание сетевого интерфейса Ethernet по умолчанию
 * 4. Конфигурация внутреннего EMAC (GPIO для SMI: MDC, MDIO)
 * 5. Конфигурация PHY-чипа IP101 (адрес, GPIO сброса)
 * 6. Установка и подключение Ethernet-драйвера к netif
 * 7. Регистрация обработчиков событий ETH и IP
 * 8. Запуск Ethernet-драйвера
 *
 * @return ESP_OK при успешной инициализации, код ошибки при неудаче
 */

esp_err_t eth_init(void)
{
    esp_err_t err = ESP_OK;

    s_eth_event_group = xEventGroupCreate();
    configASSERT(s_eth_event_group);

    // Инициализация TCP/IP стека
    err = esp_netif_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "netif init failed: %s", esp_err_to_name(err));
        goto cleanup;
    }

    // Создание цикла обработки событий по умолчанию
    // ESP_ERR_INVALID_STATE означает, что кто-то другой (BT, NVS, Wi-Fi) уже создал loop
    esp_err_t loop_err = esp_event_loop_create_default();
    if (loop_err != ESP_OK && loop_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_event_loop_create_default failed: %s", esp_err_to_name(loop_err));
        err = loop_err;
        goto cleanup;
    }
    if (loop_err == ESP_ERR_INVALID_STATE) {
        ESP_LOGI(TAG, "default event loop already exists, reusing");
    }

    /* Создание сетевого интерфейса Ethernet по умолчанию */
    esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_ETH();
    s_eth_netif = esp_netif_new(&netif_cfg);
    if (!s_eth_netif) {
        ESP_LOGE(TAG, "Failed to create netif");
        err = ESP_FAIL;
        goto cleanup;
    }
    esp_netif_set_hostname(s_eth_netif, "ro-hmi");

    /* Конфигурация внутреннего EMAC контроллера ESP32-P4 */
    eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
    eth_esp32_emac_config_t emac_cfg = ETH_ESP32_EMAC_DEFAULT_CONFIG();
    emac_cfg.smi_gpio.mdc_num = CONFIG_ETH_MDC_GPIO;   // GPIO тактирования SMI (MDC)
    emac_cfg.smi_gpio.mdio_num = CONFIG_ETH_MDIO_GPIO; // GPIO данных SMI (MDIO)
    s_mac = esp_eth_mac_new_esp32(&emac_cfg, &mac_cfg);
    if (!s_mac) {
        ESP_LOGE(TAG, "Failed to create MAC");
        err = ESP_FAIL;
        goto cleanup;
    }

    /* Конфигурация PHY-чипа IP101 */
    eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
    phy_cfg.phy_addr = -1;                             // Autodetect адреса PHY (0 или 1 в зависимости от страпов на плате)
    phy_cfg.reset_gpio_num = CONFIG_ETH_PHY_RST_GPIO;  // GPIO аппаратного сброса PHY
    s_phy = esp_eth_phy_new_ip101(&phy_cfg);
    if (!s_phy) {
        ESP_LOGE(TAG, "Failed to create PHY");
        err = ESP_FAIL;
        goto cleanup;
    }

    /* Установка Ethernet-драйвера */
    esp_eth_config_t eth_cfg = ETH_DEFAULT_CONFIG(s_mac, s_phy);
    err = esp_eth_driver_install(&eth_cfg, &s_eth_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "driver install failed: %s", esp_err_to_name(err));
        goto cleanup;
    }

    /* Привязка Ethernet-драйвера к сетевому интерфейсу */
    err = esp_netif_attach(s_eth_netif, esp_eth_new_netif_glue(s_eth_handle));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "netif attach failed: %s", esp_err_to_name(err));
        goto cleanup;
    }

    /* Регистрация обработчиков событий Ethernet и IP */
#if CONFIG_ETH_DHCP_FALLBACK_ENABLE
    if (!s_dhcp_fallback_timer) {
        const esp_timer_create_args_t tmr_args = {
            .callback = &dhcp_fallback_timer_cb,
            .arg = NULL,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "hmi_dhcp_fb",
        };
        err = esp_timer_create(&tmr_args, &s_dhcp_fallback_timer);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "DHCP fallback timer create failed: %s", esp_err_to_name(err));
            goto cleanup;
        }
    }
    err = esp_event_handler_register(RO_HMI_NET_EVENT, RO_HMI_NET_EVENT_DHCP_FALLBACK_TIMEOUT,
                                     ro_hmi_net_event_handler, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "RO_HMI_NET_EVENT handler registration failed: %s", esp_err_to_name(err));
        goto cleanup;
    }
#endif

    err = esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID,
                                     eth_event_handler, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ETH event handler registration failed: %s", esp_err_to_name(err));
        goto cleanup;
    }

    err = esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP,
                                     eth_event_handler, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "IP event handler registration failed: %s", esp_err_to_name(err));
        goto cleanup;
    }

    err = esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_LOST_IP,
                                     eth_event_handler, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "IP lost event handler registration failed: %s", esp_err_to_name(err));
        goto cleanup;
    }

    /* Запуск Ethernet-драйвера */
    err = esp_eth_start(s_eth_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "eth start failed: %s", esp_err_to_name(err));
        goto cleanup;
    }

    /* Логирование MAC-адреса для отладки (DHCP-резервации, настройка коммутаторов) */
    uint8_t mac[6];
    if (esp_eth_ioctl(s_eth_handle, ETH_CMD_G_MAC_ADDR, mac) == ESP_OK) {
        ESP_LOGI(TAG, "Ethernet MAC: %02x:%02x:%02x:%02x:%02x:%02x",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    }

    /* mDNS: автообнаружение панели оператора по адресу http://ro-hmi.local/ */
    if (mdns_init() == ESP_OK) {
        mdns_hostname_set("ro-hmi");
        mdns_instance_name_set("RO Plant HMI 10.1 ESP32-P4");
        mdns_service_add("RO-HMI-Web", "_http", "_tcp", 80, NULL, 0);
        ESP_LOGI(TAG, "mDNS active: http://ro-hmi.local/");
    }

    ESP_LOGI(TAG, "Ethernet initialized, waiting for link...");
    return ESP_OK;

cleanup:
#if CONFIG_ETH_DHCP_FALLBACK_ENABLE
    if (s_dhcp_fallback_timer) {
        (void)esp_timer_stop(s_dhcp_fallback_timer);
        (void)esp_timer_delete(s_dhcp_fallback_timer);
        s_dhcp_fallback_timer = NULL;
    }
    (void)esp_event_handler_unregister(RO_HMI_NET_EVENT, RO_HMI_NET_EVENT_DHCP_FALLBACK_TIMEOUT,
                                       ro_hmi_net_event_handler);
#endif
    if (s_eth_handle) {
        esp_eth_driver_uninstall(s_eth_handle);
        s_eth_handle = NULL;
    }
    if (s_mac) {
        s_mac->del(s_mac);
        s_mac = NULL;
    }
    if (s_phy) {
        s_phy->del(s_phy);
        s_phy = NULL;
    }
    if (s_eth_netif) {
        esp_netif_destroy(s_eth_netif);
        s_eth_netif = NULL;
    }
    return err;
}

/**
 * Деинициализация Ethernet и освобождение ресурсов.
 *
 * Останавливает Ethernet-драйвер и освобождает выделенные ресурсы.
 * Безопасна при вызове несколько раз (проверяет null-pointers).
 *
 * @return ESP_OK при успехе, код ошибки при неудаче
 */
esp_err_t eth_deinit(void)
{
#if CONFIG_ETH_DHCP_FALLBACK_ENABLE
    if (s_dhcp_fallback_timer) {
        (void)esp_timer_stop(s_dhcp_fallback_timer);
        (void)esp_timer_delete(s_dhcp_fallback_timer);
        s_dhcp_fallback_timer = NULL;
    }
    (void)esp_event_handler_unregister(RO_HMI_NET_EVENT, RO_HMI_NET_EVENT_DHCP_FALLBACK_TIMEOUT,
                                       ro_hmi_net_event_handler);
    s_eth_link_up = false;
    s_eth_got_dhcp_ip = false;
    s_eth_using_static_ip = false;
#endif
    if (s_eth_handle) {
        esp_eth_driver_uninstall(s_eth_handle);
        s_eth_handle = NULL;
    }
    if (s_mac) {
        s_mac->del(s_mac);
        s_mac = NULL;
    }
    if (s_phy) {
        s_phy->del(s_phy);
        s_phy = NULL;
    }
    if (s_eth_netif) {
        esp_netif_destroy(s_eth_netif);
        s_eth_netif = NULL;
    }
    return ESP_OK;
}

/**
 * Блокирующее ожидание получения IP-адреса по Ethernet.
 *
 * Использует FreeRTOS EventGroup для ожидания бита ETH_GOT_IP_BIT,
 * который устанавливается обработчиком события IP_EVENT_ETH_GOT_IP.
 * Бит не сбрасывается после чтения (pdFALSE), чтобы повторные вызовы
 * возвращали результат немедленно.
 *
 * @param timeout_ticks Максимальное время ожидания в тиках FreeRTOS
 * @return ESP_OK если IP-адрес получен, ESP_ERR_TIMEOUT при превышении таймаута
 */
esp_err_t eth_wait_for_ip(TickType_t timeout_ticks)
{
    if (!s_eth_event_group) {
        ESP_LOGE(TAG, "Event group not initialized");
        return ESP_ERR_INVALID_STATE;
    }
    /* Single bit: xWaitForAllBits vs xWaitForAnyBits semantically identical;
       pdFALSE (any) is more idiomatic for single-bit waits */
    EventBits_t bits = xEventGroupWaitBits(s_eth_event_group, ETH_GOT_IP_BIT,
                                           pdFALSE, pdFALSE, timeout_ticks);
    if (bits & ETH_GOT_IP_BIT) {
        return ESP_OK;
    }
    ESP_LOGW(TAG, "Timeout waiting for IP address");
    return ESP_ERR_TIMEOUT;
}

void eth_get_ip_str(char *buf, size_t len)
{
    if (!buf || len == 0) return;
    snprintf(buf, len, "%s", s_ip_str);
}
#endif /* !LVGL_LIVE_PREVIEW */
