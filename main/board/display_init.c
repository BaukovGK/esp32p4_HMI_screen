#ifndef LVGL_LIVE_PREVIEW
/**
 * @file display_init.c
 * @brief Инициализация дисплея 10.1" (MIPI DSI, контроллер JD9365) и регистрация в LVGL.
 *
 * Модуль выполняет полную настройку дисплейной подсистемы:
 * - ШИМ-подсветка через LEDC (GPIO23, 20 кГц, 10-бит)
 * - Питание PHY MIPI DSI через внутренний LDO (канал 3, 2.5 В)
 * - Создание шины MIPI DSI (2 линии данных, 1.5 Гбит/с на линию)
 * - DBI-интерфейс для передачи команд инициализации панели
 * - DPI-интерфейс для передачи видеопотока (800x1280, RGB565, 60 Гц)
 * - Регистрация дисплея в LVGL с программным поворотом на 270 градусов (ландшафт 1280x800)
 *
 * На плате Waveshare ESP32-P4-NANO дисплей управляется аппаратным сбросом через GPIO 27.
 * MCU дисплея (I2C 0x45) инициализируется внутри компонента waveshare/esp_lcd_jd9365_10_1.
 *
 * Зависимости: board.h (аппаратные константы),
 *              waveshare/esp_lcd_jd9365_10_1 (драйвер панели),
 *              esp_lvgl_port (интеграция LVGL с ESP-IDF)
 */
#include "display_init.h"
#include "board.h"
#include "board_i2c.h"
#include "esp_lcd_jd9365_10_1.h"   // Waveshare-специфичный драйвер JD9365 для 10.1"
#include "esp_lcd_panel_ops.h"     // Общие операции с LCD-панелями (reset, init, on/off)
#include "esp_lcd_mipi_dsi.h"      // API шины MIPI DSI
#include "esp_ldo_regulator.h"     // Управление встроенными LDO-регуляторами ESP32-P4
#include "esp_lvgl_port.h"         // Интеграция LVGL с ESP-IDF (порт)
#include "esp_cache.h"             // Ручной writeback L2-кэша в кадровый буфер PSRAM (1 раз за кадр)
#include "esp_attr.h"              // IRAM_ATTR для быстрого цикла поворота 270°
#include "driver/ledc.h"           // ШИМ-контроллер LEDC для подсветки (резерв GPIO23)
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_check.h"

static const char *TAG = "display";

#define DSI_MCU_I2C_ADDR       0x45
#define DSI_MCU_I2C_FREQ_HZ    100000
#define DSI_MCU_REG_BRIGHTNESS 0x86  /* Waveshare 10.1-DSI-TOUCH-A: регистр яркости ШИМ 0x00..0xFF */
#define DSI_MCU_REG_POWER      0x95  /* Включение питания матрицы дисплея (0x11 -> 0x17) */
#define DSI_MCU_REG_RESET_BL   0x96  /* Сброс панели / управление подсветкой на ранних ревизиях */

/* Хэндлы дисплейной подсистемы вынесены в module-static, чтобы при ошибке
 * на любом шаге cleanup-метка могла корректно освободить уже захваченные ресурсы,
 * а display_deinit() мог выполнить тот же teardown по запросу. */
static esp_ldo_channel_handle_t s_ldo_mipi = NULL;
static esp_lcd_dsi_bus_handle_t s_dsi_bus = NULL;
static esp_lcd_panel_io_handle_t s_io = NULL;
static esp_lcd_panel_handle_t s_panel = NULL;
static i2c_master_dev_handle_t s_dsi_mcu_dev = NULL;
static bool s_lvgl_port_inited = false;
static uint16_t *s_dpi_fb = NULL;
static int32_t s_dirty_py_min = BOARD_LCD_V_RES;
static int32_t s_dirty_py_max = -1;

/**
 * Быстрый однопроходный flush LVGL (ландшафт 1280x800 -> портрет 800x1280, поворот 270°).
 *
 * Почему стандартный связка esp_lvgl_port sw_rotate + esp_lcd_panel_draw_bitmap давала ~1 с на кадр:
 *   Горизонтальная полоса ландшафта (1280×H) после поворота на 270° превращается в узкую
 *   вертикальную колонку портретного буфера (x = 799-y2..799-y1, y = 0..1279). Внутри
 *   dpi_panel_draw_bitmap() размер esp_cache_msync вычислялся по (y_end - y_start) * 800 * 2,
 *   т.е. синхронизировал ВСЕ 2.05 МБ кадрового буфера PSRAM на КАЖДОЙ полосе (54 × 2 МБ = 110 МБ!).
 *
 * Решение:
 *   1) Читаем пиксели напрямую из одиночного draw-буфера во внутренней 360 МГц SRAM (color_map)
 *      и пишем с поворотом 270° последовательными восходящими адресами в строки s_dpi_fb (L2-кэш PSRAM),
 *      минуя промежуточный буфер поворота и 1280 вызовов memcpy.
 *   2) Вызываем esp_cache_msync() ТОЛЬКО ОДИН РАЗ в конце кадра (lv_display_flush_is_last)
 *      и только для реально затронутого диапазона портретных строк [s_dirty_py_min..s_dirty_py_max].
 */
static void IRAM_ATTR fast_dsi_270_flush_cb(lv_display_t *drv, const lv_area_t *area, uint8_t *color_map)
{
    if (!s_dpi_fb || !area || !color_map) {
        lv_display_flush_ready(drv);
        return;
    }

    int32_t lx1 = area->x1;
    int32_t lx2 = area->x2;
    int32_t ly1 = area->y1;
    int32_t ly2 = area->y2;
    if (lx1 < 0) lx1 = 0;
    if (ly1 < 0) ly1 = 0;
    if (lx2 >= BOARD_DISP_H_RES) lx2 = BOARD_DISP_H_RES - 1;
    if (ly2 >= BOARD_DISP_V_RES) ly2 = BOARD_DISP_V_RES - 1;

    const int32_t ww = lx2 - lx1 + 1;
    const int32_t hh = ly2 - ly1 + 1;
    if (ww > 0 && hh > 0) {
        const int32_t area_w = lv_area_get_width(area);
        const int32_t src_stride_px =
            (int32_t)(lv_draw_buf_width_to_stride(area_w, LV_COLOR_FORMAT_RGB565) / sizeof(uint16_t));
        const int32_t dx0 = lx1 - area->x1;
        const int32_t dy_last = ly2 - area->y1;
        const uint16_t * restrict src_base =
            (const uint16_t *)color_map + dy_last * src_stride_px + dx0;
        const int32_t dst_px0 = (BOARD_LCD_H_RES - 1) - ly2;

        for (int32_t x = 0; x < ww; x++) {
            const uint16_t * restrict sp = src_base + x;
            uint16_t * restrict dp = &s_dpi_fb[(lx1 + x) * BOARD_LCD_H_RES + dst_px0];
            for (int32_t c = 0; c < hh; c++) {
                dp[c] = *sp;
                sp -= src_stride_px;
            }
        }

        if (lx1 < s_dirty_py_min) s_dirty_py_min = lx1;
        if (lx2 > s_dirty_py_max) s_dirty_py_max = lx2;
    }

    if (lv_display_flush_is_last(drv)) {
        if (s_dirty_py_min <= s_dirty_py_max) {
            uint8_t *sync_start = (uint8_t *)&s_dpi_fb[s_dirty_py_min * BOARD_LCD_H_RES];
            size_t sync_bytes = (size_t)(s_dirty_py_max - s_dirty_py_min + 1) *
                                BOARD_LCD_H_RES * sizeof(uint16_t);
            esp_cache_msync(sync_start, sync_bytes,
                            ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
        }
        s_dirty_py_min = BOARD_LCD_V_RES;
        s_dirty_py_max = -1;
    }

    lv_display_flush_ready(drv);
}

static esp_err_t dsi_mcu_write_reg(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = { reg, val };
    return i2c_master_transmit(dev, buf, sizeof(buf), 100);
}

/**
 * Проверка связи с вспомогательным MCU дисплея Waveshare 10.1-DSI-TOUCH-A (I2C 0x45).
 * Если 0x45 не отвечает (не подано 5 В на дисплей или установлен камерный шлейф CSI вместо DSI),
 * дальнейший вызов esp_lcd_panel_init() привёл бы к бесконечному ожиданию BTA ответа
 * в mipi_dsi_host_ll_gen_is_read_cmd_busy() и сбросу по Task WDT.
 */
static esp_err_t dsi_mcu_wait_ready(void)
{
    i2c_master_bus_handle_t bus = board_i2c_get_bus();
    if (!bus) {
        ESP_LOGE(TAG, "board_i2c bus is NULL");
        return ESP_ERR_INVALID_STATE;
    }

    for (int attempt = 1; attempt <= 5; attempt++) {
        if (i2c_master_probe(bus, DSI_MCU_I2C_ADDR, 60) == ESP_OK) {
            ESP_LOGI(TAG, "Waveshare DSI MCU (0x%02X) ready (attempt %d)",
                     DSI_MCU_I2C_ADDR, attempt);
            return ESP_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(60));
    }

    ESP_LOGE(TAG, "Waveshare DSI MCU (0x%02X) NOT responding on I2C (SDA=%d, SCL=%d)! "
                  "Check MIPI-DSI cable (must be DSI, not CSI) and 5V power at LCD.",
             DSI_MCU_I2C_ADDR, BOARD_TOUCH_I2C_SDA, BOARD_TOUCH_I2C_SCL);
    return ESP_ERR_NOT_FOUND;
}

static esp_err_t dsi_mcu_attach_backlight_dev(void)
{
    if (s_dsi_mcu_dev) {
        return ESP_OK;
    }
    i2c_master_bus_handle_t bus = board_i2c_get_bus();
    if (!bus) {
        return ESP_ERR_INVALID_STATE;
    }
    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = DSI_MCU_I2C_ADDR,
        .scl_speed_hz = DSI_MCU_I2C_FREQ_HZ,
    };
    return i2c_master_bus_add_device(bus, &dev_cfg, &s_dsi_mcu_dev);
}

/**
 * Инициализация ШИМ-подсветки дисплея через LEDC.
 */
static esp_err_t backlight_init(void)
{
    const ledc_timer_config_t timer_cfg = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = BOARD_LCD_LEDC_DUTY_BITS,
        .timer_num = LEDC_TIMER_1,
        .freq_hz = BOARD_LCD_LEDC_FREQ_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_RETURN_ON_ERROR(ledc_timer_config(&timer_cfg), TAG, "LEDC timer config failed");

    const ledc_channel_config_t ch_cfg = {
        .gpio_num = BOARD_LCD_BACKLIGHT_GPIO,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = BOARD_LCD_LEDC_CH,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = LEDC_TIMER_1,
        .duty = 0,
        .hpoint = 0,
    };
    ESP_RETURN_ON_ERROR(ledc_channel_config(&ch_cfg), TAG, "LEDC channel config failed");
    return ESP_OK;
}

/**
 * Установка яркости подсветки дисплея (0-100%).
 *
 * @param brightness_percent Яркость: 0 (выключено) до 100 (полная)
 * @return ESP_OK на успех, иначе ошибка LEDC
 */
esp_err_t backlight_set(int brightness_percent)
{
    if (brightness_percent < 0) brightness_percent = 0;
    if (brightness_percent > 100) brightness_percent = 100;

    /* 1. Резервный ШИМ LEDC на GPIO23 */
    uint32_t duty = (BOARD_LCD_LEDC_MAX_DUTY * brightness_percent) / 100;
    ledc_set_duty(LEDC_LOW_SPEED_MODE, BOARD_LCD_LEDC_CH, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, BOARD_LCD_LEDC_CH);

    /* 2. Основное управление подсветкой Waveshare 10.1-DSI-TOUCH-A по I2C (0x45, рег. 0x86 = 0x00..0xFF) */
    if (dsi_mcu_attach_backlight_dev() == ESP_OK && s_dsi_mcu_dev != NULL) {
        uint8_t pwm_u8 = (uint8_t)((brightness_percent * 255) / 100);
        esp_err_t err86 = dsi_mcu_write_reg(s_dsi_mcu_dev, DSI_MCU_REG_BRIGHTNESS, pwm_u8);
        if (brightness_percent > 0) {
            /* Гарантируем, что линия разрешения/сброса 0x96 также находится в высоком уровне 0xFF */
            dsi_mcu_write_reg(s_dsi_mcu_dev, DSI_MCU_REG_RESET_BL, 0xFF);
        }
        ESP_LOGI(TAG, "Backlight set to %d%% (I2C 0x45 reg 0x86=0x%02X -> %s)",
                 brightness_percent, pwm_u8, esp_err_to_name(err86));
        return err86;
    }
    return ESP_OK;
}

/**
 * Полная инициализация дисплея и регистрация в LVGL.
 *
 * Аппаратный сброс дисплея через GPIO 27 выполняется внутри esp_lcd_panel_reset().
 *
 * @return Указатель на LVGL-дисплей, или NULL при ошибке
 */
lv_display_t *display_init(void)
{
    ESP_LOGI(TAG, "Initializing display");
    esp_err_t err;

    /* 1. Инициализация ШИМ-подсветки (подсветка пока выключена).
     *    LEDC-операции редко падают, но проверяем — единый стиль обработки ошибок. */
    err = backlight_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "backlight_init failed: %s", esp_err_to_name(err));
        goto cleanup;
    }

    /* 1a. Проверка наличия и готовности контроллера питания/подсветки дисплея (I2C 0x45) */
    err = dsi_mcu_wait_ready();
    if (err != ESP_OK) {
        goto cleanup;
    }

    /* 2. Включение питания PHY MIPI DSI через встроенный LDO ESP32-P4 */
#if BOARD_MIPI_DSI_PHY_LDO_CHAN > 0
    esp_ldo_channel_config_t ldo_cfg = {
        .chan_id = BOARD_MIPI_DSI_PHY_LDO_CHAN,
        .voltage_mv = BOARD_MIPI_DSI_PHY_LDO_MV,
    };
    err = esp_ldo_acquire_channel(&ldo_cfg, &s_ldo_mipi);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ldo_acquire_channel failed: %s", esp_err_to_name(err));
        goto cleanup;
    }
    ESP_LOGI(TAG, "MIPI DSI PHY powered on");
#endif

    /* 3. Создание шины MIPI DSI (2 линии данных) */
    esp_lcd_dsi_bus_config_t bus_cfg = JD9365_PANEL_BUS_DSI_2CH_CONFIG();
    err = esp_lcd_new_dsi_bus(&bus_cfg, &s_dsi_bus);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_lcd_new_dsi_bus failed: %s", esp_err_to_name(err));
        goto cleanup;
    }
    ESP_LOGI(TAG, "MIPI DSI bus created");

    /* 4. Создание DBI panel I/O (командный интерфейс) */
    esp_lcd_dbi_io_config_t dbi_cfg = JD9365_PANEL_IO_DBI_CONFIG();
    err = esp_lcd_new_panel_io_dbi(s_dsi_bus, &dbi_cfg, &s_io);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_lcd_new_panel_io_dbi failed: %s", esp_err_to_name(err));
        goto cleanup;
    }

    /* 5. Настройка DPI-тайминга видеопотока (800x1280, RGB565).
     *    Частота DPI снижена с 80 МГц (~68.7 Гц, 160 МБ/с) до 60 МГц (~51.5 Гц, 120 МБ/с)
     *    по рекомендациям Waveshare для ESP32-P4-NANO + 10.1-DSI-TOUCH-A при XIP_FROM_PSRAM:
     *    исключает периодическое опустошение FIFO MIPI DSI (мерцание кадра).
     *    При avoid_tearing=false активен один кадровый буфер DPI (num_fbs=1). */
    esp_lcd_dpi_panel_config_t dpi_cfg = JD9365_800_1280_PANEL_60HZ_DPI_CONFIG(LCD_COLOR_PIXEL_FORMAT_RGB565);
    dpi_cfg.dpi_clock_freq_mhz = 60;
    dpi_cfg.num_fbs = 1;

    /* 6. Создание панели JD9365 (Waveshare 10.1")
     *    I2C MCU pre-init (0x45) выполняется автоматически внутри esp_lcd_new_panel_jd9365() */
    jd9365_vendor_config_t vendor_cfg = {
        .flags = {
            .use_mipi_interface = 1,
        },
        .mipi_config = {
            .dsi_bus = s_dsi_bus,
            .dpi_config = &dpi_cfg,
            .lane_num = BOARD_LCD_MIPI_DSI_LANES,
        },
    };

    esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = BOARD_LCD_RST_GPIO,
        .rgb_ele_order = BOARD_LCD_COLOR_SPACE,
        .bits_per_pixel = BOARD_LCD_BPP,
        .vendor_config = &vendor_cfg,
    };

    err = esp_lcd_new_panel_jd9365(s_io, &panel_cfg, &s_panel);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_lcd_new_panel_jd9365 failed: %s", esp_err_to_name(err));
        goto cleanup;
    }
    ESP_LOGI(TAG, "jd9365 panel created (0x45 power-up done), running panel reset & DSI init...");
    err = esp_lcd_panel_reset(s_panel);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_lcd_panel_reset failed: %s", esp_err_to_name(err));
        goto cleanup;
    }
    err = esp_lcd_panel_init(s_panel);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_lcd_panel_init failed: %s", esp_err_to_name(err));
        goto cleanup;
    }
    err = esp_lcd_panel_disp_on_off(s_panel, true);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_lcd_panel_disp_on_off failed: %s", esp_err_to_name(err));
        goto cleanup;
    }
    ESP_LOGI(TAG, "LCD panel initialized");

    /* 7. Инициализация LVGL-порта (макс. сон 16 мс для отзывчивого polling тача GT9271) */
    lvgl_port_cfg_t lvgl_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    lvgl_cfg.task_max_sleep_ms = 16;
    lvgl_cfg.timer_period_ms = 2;
    err = lvgl_port_init(&lvgl_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "lvgl_port_init failed: %s", esp_err_to_name(err));
        goto cleanup;
    }
    s_lvgl_port_inited = true;

    /* 7a. Получаем прямой указатель на кадровый буфер MIPI DSI DPI в PSRAM */
    s_dpi_fb = NULL;
    err = esp_lcd_dpi_panel_get_frame_buffer(s_panel, 1, (void **)&s_dpi_fb);
    if (err != ESP_OK || s_dpi_fb == NULL) {
        ESP_LOGE(TAG, "esp_lcd_dpi_panel_get_frame_buffer failed: %s", esp_err_to_name(err));
        goto cleanup;
    }
    s_dirty_py_min = BOARD_LCD_V_RES;
    s_dirty_py_max = -1;

    /* 8. Регистрация дисплея в LVGL: одиночный draw-буфер 128 КБ во внутренней SRAM */
    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = s_io,
        .panel_handle = s_panel,
        .control_handle = NULL,
        .buffer_size = BOARD_LCD_DRAW_BUFF_SIZE,
        .double_buffer = false,
        .hres = BOARD_LCD_H_RES,
        .vres = BOARD_LCD_V_RES,
        .monochrome = false,
        .rotation = {
            .swap_xy = false,
            .mirror_x = false,
            .mirror_y = false,
        },
#if LVGL_VERSION_MAJOR >= 9
        .color_format = LV_COLOR_FORMAT_RGB565,
#endif
        /* buff_spiram=false + buff_dma=true + double_buffer=false + sw_rotate=false:
         * Выделяется ровно один 128 КБ буфер в быстрой внутренней SRAM (0 трафика PSRAM при рендере),
         * а поворот 270° выполняется напрямую в s_dpi_fb через fast_dsi_270_flush_cb. */
        .flags = {
            .buff_dma = true,
            .buff_spiram = false,
            .sw_rotate = false,
#if LVGL_VERSION_MAJOR >= 9
            .swap_bytes = (BOARD_LCD_BIGENDIAN ? true : false),
#endif
        },
    };

    const lvgl_port_display_dsi_cfg_t dsi_disp_cfg = {
        .flags = {
            .avoid_tearing = false,
        },
    };

    lv_display_t *disp = lvgl_port_add_disp_dsi(&disp_cfg, &dsi_disp_cfg);
    if (!disp) {
        ESP_LOGE(TAG, "Failed to add display to LVGL");
        goto cleanup;
    }

    /* 9. Переключаем LVGL в ландшафтный режим 1280x800 (270°) и подключаем прямой IRAM flush_cb.
     *    Предварительно удаляем первый event_cb esp_lvgl_port (LV_EVENT_RESOLUTION_CHANGED),
     *    чтобы lv_display_set_rotation() не вызывал неподдерживаемый esp_lcd_panel_swap_xy() на DPI. */
    lvgl_port_lock(0);
    {
        void *drv_data = lv_display_get_driver_data(disp);
        uint32_t ev_cnt = lv_display_get_event_count(disp);
        for (uint32_t i = 0; i < ev_cnt; i++) {
            lv_event_dsc_t *dsc = lv_display_get_event_dsc(disp, i);
            if (dsc && lv_event_dsc_get_user_data(dsc) == drv_data) {
                lv_display_delete_event(disp, i);
                break;
            }
        }
        lv_display_set_rotation(disp, LV_DISPLAY_ROTATION_270);
        lv_display_set_flush_cb(disp, fast_dsi_270_flush_cb);
    }
    lvgl_port_unlock();
    ESP_LOGI(TAG, "Display ready (landscape 1280x800, direct IRAM 270 flush, 128KB SRAM buf)");

    /* 10. Подсветка стартует выключенной (=0). Включать (например через
     *     backlight_set(100) или плавный fade) НУЖНО ПОСЛЕ первого
     *     lv_refr_now(disp) в app_main, иначе пользователь видит мусор RAM
     *     панели между init и первым flush LVGL. Вызови backlight_set() из
     *     app_main.c сразу после ui_init(). */
    err = backlight_set(0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "backlight_set(0) failed: %s", esp_err_to_name(err));
    }

    return disp;

cleanup:
    /* Освобождаем ресурсы в порядке, обратном захвату.
     * Backlight (LEDC) намеренно не останавливаем — он на отдельном GPIO,
     * не привязан к DSI и его «зависшее» состояние безопасно. */
    if (s_dsi_mcu_dev) {
        i2c_master_bus_rm_device(s_dsi_mcu_dev);
        s_dsi_mcu_dev = NULL;
    }
    if (s_lvgl_port_inited) {
        lvgl_port_deinit();
        s_lvgl_port_inited = false;
    }
    if (s_panel) {
        esp_lcd_panel_del(s_panel);
        s_panel = NULL;
    }
    if (s_io) {
        esp_lcd_panel_io_del(s_io);
        s_io = NULL;
    }
    if (s_dsi_bus) {
        esp_lcd_del_dsi_bus(s_dsi_bus);
        s_dsi_bus = NULL;
    }
    if (s_ldo_mipi) {
        esp_ldo_release_channel(s_ldo_mipi);
        s_ldo_mipi = NULL;
    }
    return NULL;
}

/**
 * Деинициализация дисплейной подсистемы.
 *
 * Освобождает все ресурсы, захваченные display_init() (LDO канал, DSI шину,
 * panel I/O, panel handle, LVGL port). Backlight остаётся в текущем состоянии —
 * LEDC канал не освобождается намеренно (отдельный GPIO, не связан с DSI).
 *
 * Безопасно вызывать повторно или после неудачного display_init().
 */
void display_deinit(void)
{
    if (s_dsi_mcu_dev) {
        i2c_master_bus_rm_device(s_dsi_mcu_dev);
        s_dsi_mcu_dev = NULL;
    }
    if (s_lvgl_port_inited) {
        lvgl_port_deinit();
        s_lvgl_port_inited = false;
    }
    if (s_panel) {
        esp_lcd_panel_del(s_panel);
        s_panel = NULL;
    }
    if (s_io) {
        esp_lcd_panel_io_del(s_io);
        s_io = NULL;
    }
    if (s_dsi_bus) {
        esp_lcd_del_dsi_bus(s_dsi_bus);
        s_dsi_bus = NULL;
    }
    if (s_ldo_mipi) {
        esp_ldo_release_channel(s_ldo_mipi);
        s_ldo_mipi = NULL;
    }
}
#endif /* !LVGL_LIVE_PREVIEW */
