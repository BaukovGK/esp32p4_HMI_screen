# Экран "Настройки" (scr_settings)

## Файлы
- `main/ui/screens/scr_settings.h` — API экрана.
- `main/ui/screens/scr_settings.c` — редактирование и применение уставок.

## Назначение
Экран позволяет редактировать все секции настроек ESP32-S3: `pressure`, `doser`, `washing`, `timeouts`. Применение подтверждается не отправкой команды, а retained-снимком `ro_plant/status/config/<section>` от контроллера.

## Компоновка (1280×692)

Слева — шесть категорий: Давление, Дозатор, Промывка, Таймауты, Сеть, О системе. Справа — заголовок и badge состояния, прокручиваемые поля, Save/Cancel и numeric keypad.

Поля:

- Давление: `p1_max`, `p3_max`, `p4_max`, `filter_dp_warn`.
- Дозатор: `run_time_min`, `cycle_time_min`.
- Промывка: `target_temp_C`, `max_temp_C`, `t_overshoot_C`, `hysteresis_C`, `heat_timeout_min`, `supply_time_min`, `drain_time_min`.
- Таймауты: `pump_confirm_ms`, `pump_ramp_ms`, `step_timeout_s`.
- Сеть: фактический `CONFIG_MQTT_BROKER_URI`, client ID на основе MAC, DHCP, RS-485 на S3.
- О системе: версии HMI/LVGL; отсутствующие сведения отображаются как «—».

## Состояние применения

Для каждой секции используется автомат `idle → pending → confirmed | error`:

1. Save сначала проверяет связь и все значения.
2. `plant_data_settings_begin()` устанавливает `settings_pending` до publish, чтобы не было гонки с быстрым ack.
3. Вызывается соответствующий `mqtt_publish_settings_*()`. При ошибке устанавливается `settings_error`.
4. Только `ro_plant/status/config/<section>` подтверждает применение и вызывает `plant_data_settings_confirm()` + сохранение в NVS.
- Timeout ожидания: 10 с, затем `settings_error`.
- Cancel восстанавливает последний авторитетный снимок.
- Поле, которое редактируется, не перезаписывается внешними обновлениями. После Save форма обновляется фактически принятыми значениями, включая clamp/default контроллера.

## Диапазоны

Диапазоны совпадают с `config_manager.c`:

- P1 1–10, P3 10–60, P4 2–20 bar; filter ΔP 0.5–3.0 bar.
- Doser run 1–60, cycle 10–1440 мин, обязательно run < cycle.
- Washing target 20–40, max 25–50, overshoot 30–60, hysteresis 0.5–10 °C; heat/supply 5–120, drain 1–60 мин.
- Pump confirm 1000–10000, ramp 5000–30000 мс; AUTO step 10–600 с.

## Код

- `FIELD_DEFS[]` — названия, подсказки и диапазоны 16 полей.
- `validate_category()` — чтение и проверка всех полей категории.
- `evt_save()` — валидация, pending и публикация.
- `evt_cancel()` — восстановление авторитетных значений.
- `refresh_fields()` — обновление полей, кроме редактируемых.
- `scr_settings_update()` — ack timeout и badge `Ожидание подтверждения…` / `Применено` / `Ошибка применения`.

Локальная отправка команды применением не считается. NVS HMI — offline-кэш до получения авторитетного config snapshot.
