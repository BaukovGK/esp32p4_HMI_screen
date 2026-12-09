# Экран "Диагностика" (scr_diagnostics)

## Файлы
- `main/ui/screens/scr_diagnostics.h` — API экрана.
- `main/ui/screens/scr_diagnostics.c` — реализация.

## Назначение
Показывает журнал активных событий, состояние контроллера ESP32-S3, MQTT-брокера, Modbus-устройств и счётчиков электроэнергии KWS-306L.

## Компоновка (1280×692)

- Слева: прокручиваемый журнал активных событий с uptime, категорией и локализованным описанием аварии.
- Справа сверху: прошивка HMI, controller availability, uptime, heap free/min, MQTT broker.
- Справа по центру: шесть Modbus-устройств (slave 1, 2, 10, 11, 20, 21), online/errors.
- Справа снизу: KWS LP/HP — V, A, W, kWh, °C. При offline или `null` выводится «—».

## Источники данных

| Поле `plant_data_t` | Отображение |
|---|---|
| `diagnostics.uptime_s` | Uptime в `dd:hh:mm:ss` |
| `diagnostics.heap_free`, `heap_min` | Свободная и минимальная heap |
| `mqtt_connected` | Статус подключения к брокеру |
| `controller_online` | Доступность контроллера по `ro_plant/availability` |
| `diagnostics.modbus_count` | Число записей в снимке |
| `diagnostics.modbus_addr[]` | Slave-адреса; сопоставление устройств выполняется по адресу, а не по индексу |
| `diagnostics.modbus_online[]` | Online/offline с предупреждением по errors |
| `diagnostics.modbus_errors[]` | Счётчик ошибок |
| `pumps[0]` | KWS LP: напряжение, ток, мощность, энергия, температура |
| `pumps[1]` | KWS HP: те же параметры |
| `alarm_ring` | Активные события, timestamp в секундах uptime |

## Поведение

- `lang_alarm_text()` показывает RU/EN-описание фактического MQTT-кода аварии; неизвестный код остаётся без изменений.
- Устройство, отсутствующее в diagnostics snapshot, получает нейтральный индикатор и «—», а не ложный offline по умолчанию.
- MQTT и controller availability — разные состояния: брокер может быть доступен, когда контроллер offline.
- Числовые `null`/NaN не заменяются нулём.
