# Журнал синхронизации HMI ↔ API контроллера

> Источник истины: `docs/api/asyncapi.yaml` и `docs/api/openapi.yaml` —
> копии из `BaukovGK/esp32s3_main_controller`, ветка `dev`. Полное расхождение
> между HMI и реальной прошивкой контроллера выясняется чтением реальных
> файлов прошивки (`components/mqtt_app/mqtt_subscribe.c` и `mqtt_publish.c`),
> а не по поверхностным пунктам в чек-листах.

---

## Базовая линия текущей интеграции на 2026-12-09

Рабочие версии, выбранные после сравнения всех веток:

- контроллер: `esp32s3_main_controller/dev`, commit `8f73af2b403882d6b61cf9433a8643e5b66efe1b`;
- HMI: `esp32p4_HMI_screen/feature/lvgl-ui`, commit `549f4527a83cbd31cb05d071b0c3ec2fc59eaaff` (31 коммит после `dev`).

Сетевая топология по `doc/ro_plant_system_spec_v2.md`: ESP32-S3 и ESP32-P4 подключены к неуправляемому Ethernet-коммутатору. Orange Pi 5 в той же сети запускает Mosquitto, InfluxDB/Telegraf и Home Assistant. Обе прошивки используют `mqtt://192.168.1.1:1883` до получения фактических сетевых параметров. Прямого соединения HMI с контроллером нет: весь обмен идёт через брокер.

### Карта сквозного потока данных до исправлений

| Контракт | Producer S3 | Parser/model P4 | UI P4 | Подтверждённый результат аудита |
|---|---|---|---|---|
| `status/state` | `mqtt_publish.c` → `plant_data_set_state` | `plant_data_t.state/auto_sub/wash_sub` | statusbar, mnemonic, washing | Совместимо; проверять все строки состояний и `null` подсостояний. |
| `status/io.di` | `hal_gpio_read_di()` → `plant_data_set_io` | `plant_data_t.di` | tanks, pumps, washing | **P0:** биты DI2…DI8 в `plant_data.h` не совпадают с S3; требуется единый семантический маппинг. |
| `status/io.do` | `hal_gpio_read_do_state()` → тот же setter | `plant_data_t.do_bits` | pumps, heater, washing | DO совместимы; на новой мнемосхеме насосы используют только DI и не показывают STARTING по DO без подтверждения. |
| `status/analog/{P1..P4,T}` | `analog_input_get_data()` | `pressure[4]`, `temperature` | KPI, sensors, parameters | Совместимо, включая `value:null`; пороги KPI частично захардкожены вместо уставок. |
| `status/flow/{Q1..Q4}` | `flowmeter_get_data()` | `flow[4]` | sensors, parameters | Совместимо, включая `flow/volume:null`. |
| `status/conductivity/{s1..s4}` | 4 канала `conductivity_get_data()` | `conductivity[4]` | mnemonic, sensor modal, parameters | **P1:** парсер принимает `s4`, но UI выводит только σ1…σ3. |
| `status/power/{lp,hp}` | 2 × `power_meter_get_data()` | `pumps[2]` | diagnostics | **P1:** данные разбираются, но V/A/W/kWh/°C не выводятся. |
| `status/telemetry` | `telemetry_get()` | `telemetry` | KPI, parameters, equipment modal | Транспорт совместим; equipment modal игнорирует live-значения и содержит демонстрационную наработку/ресурс. |
| `status/doser` | `doser_get_state/is_enabled()` | `doser` | mnemonic, washing | Совместимо. |
| `status/interlocks` | `interlocks_check()` | `interlocks` | statusbar, diagnostics | Транспорт совместим; E-STOP из DI в старом маппинге неверен. |
| `status/diagnostics` | массив `[{addr,errors,online}]` | `diagnostics` | 6 Modbus-строк | Количество исправлено в `feature/lvgl-ui`; parser теряет `addr`, поэтому порядок устройств остаётся неявным допущением. |
| `availability` | LWT/online `ro_plant/availability` | `controller_online` | statusbar | **P1:** флаг есть, но UI в основном использует только `mqtt_connected`; disconnect не сбрасывает controller availability. |
| `alarms` | события `{id,ts,cat,code,value,active}` | `alarm_ring` | statusbar, alarms, diagnostics | **P0/P1:** при позднем запуске HMI нет snapshot активных аварий; `code[24]` обрезает длинные коды, Diagnostics делит seconds ещё раз на 1e6. |
| `command/mode` | `handle_mode()` | UI callbacks | AUTO/STOP/MANUAL/WASH/reset | Строки совпадают; **P0:** `strncmp(payload, literal, len)` принимает пустые/усечённые payload. |
| `command/{pump,doser,heater}` | JSON handlers | MQTT publish API | manual controls | JSON совместим; применять только при MANUAL/наличии связи. |
| `command/silence` | `handle_silence()` | отсутствует publish API | кнопка «Заглушить алярмы» | **P0:** кнопка вызывает `reset_fault` вместо `ro_plant/command/silence`. |
| `settings/{pressure,doser,washing,timeouts}` | get-modify-set + NVS | publish API есть; parser status отсутствует | `scr_settings.c` | **P0:** новый UI read-only, Save/Cancel без обработчиков; `step_timeout_s` не проброшен; HMI и S3 имеют независимые NVS без авторитетного ack. |
| `status/config/*`, `command/sync` | отсутствуют | отсутствуют | требуются для startup/settings | Добавить retained config snapshot и синхронизацию поздно подключившегося HMI. |
| HA Discovery | `mqtt_publish_ha_discovery()` | не требуется | Home Assistant на Orange Pi | Не ломать существующие topics/entities; новые config topics не содержат credentials. |

Отдельно подтверждено: REST `/api/v1/status` уже возвращает четыре conductivity, а KWS уже участвует в state machine. Соответствующие предупреждения в старой документации устарели и не требуют исправления рабочего кода.

---

## Статус интеграции на 2026-05-10

**HMI компилируется и запускается.** В этой итерации MQTT/data слой адаптирован под актуальный API контроллера. UI-виджеты для новых данных (s4 conductivity, KWS power) — следующая итерация.

### ✅ Реализовано в HMI (P1)

| # | Что | Где | Заметка |
|---|---|---|---|
| 1 | **Conductivity 4-й канал `s4`** (концентрат) | `plant_data.h` массив 3→4; `mqtt_parser.c` ветка `s4` | Данные собираются и хранятся; UI пока показывает только s1..s3 |
| 2 | **KWS-306L** (`power/lp`, `power/hp`) | новая `power_meter_data_t`; `pumps[2]` в `plant_data_t`; setter+геттеры; парсер | UI экран «Энергопотребление» — следующая итерация |
| 3 | **Diagnostics `modbus`** — массив объектов `[{addr,errors,online},…]` (раньше HMI ожидал параллельные массивы) | `mqtt_parser.c` | Реальный bug — теперь HMI читает корректно |
| 4 | **Controller availability** (LWT топик `ro_plant/availability`) | `mqtt_app.c` подписка | Сейчас только логгируется; флаг `controller_online` в `plant_data_t` — следующая итерация |
| 5 | `MQTT_TOPIC_POWER_PREFIX` + `MQTT_TOPIC_AVAILABILITY` | `mqtt_topics.h` | |

### 🟡 Осталось (UI-уровень)

| # | Что | Приоритет |
|---|---|---|
| 1 | UI виджет σ4 на экране «Параметры»/«Мнемосхема» (циклы захардкожены `< 3`) | P1 |
| 2 | UI экран «Энергопотребление» (V/A/W/kWh/T × 2 насоса) | P1 |
| 3 | UI индикатор `controller_online` (по топику `ro_plant/availability`) | P2 |
| 4 | Новые alarm-коды (0x00C1..0x00D7) — отображаются автоматически если HMI не фильтрует по коду | P2 |

---

## Опровергнутые «расхождения» (бывший SYNC_NOTES P0)

Предыдущая версия этого файла содержала ошибочные пункты, которые **не подтвердились** при сверке с реальным кодом контроллера (`Controller/components/mqtt_app/mqtt_subscribe.c` и `mqtt_publish.c`):

| Пункт | Статус | Что на самом деле |
|---|---|---|
| ~~Регистр топиков `P1` vs `p0` etc.~~ | ✅ HMI уже корректен | Контроллер публикует `analog/P1..P4`, `flow/Q1..Q4`, `conductivity/s1..s4`, `analog/T` — HMI подписывается на эти же. |
| ~~Команды mode `AUTO/IDLE/MANUAL/WASHING`~~ | ✅ HMI уже корректен | Контроллер ожидает `start_auto / stop / start_washing / confirm_wash / set_manual / reset_fault`. См. `mqtt_subscribe.c:24-29`. asyncapi.yaml:245 описывает это правильно. |
| ~~Префикс `settings/` → `config/`~~ | ✅ HMI уже корректен | Контроллер слушает на `ro_plant/settings/#` (`mqtt_subscribe.c:196,224`). |
| ~~JSON структура: один объект на топик vs подтопики~~ | ✅ HMI уже корректен | Парсер HMI всегда работал через cJSON, разворачивая один JSON-объект из топика на поля структуры. |
| ~~Алармы: `name`/`category`/`raised_us`~~ | ✅ HMI уже корректен | Контроллер публикует `{id, ts, cat, code, value, active}` (`mqtt_publish.c:188-190`). asyncapi.yaml:572 — правильная схема. |

**Вывод:** SYNC_NOTES первой версии был сгенерирован на основе устаревших гипотез без сверки с реальной прошивкой. Не доверяй чек-листам, которые не подкреплены ссылками на конкретные строки в коде контроллера.

---

## Источник истины — машиночитаемые спеки

Все каналы, формат сообщений, QoS, retain — формализованы в `docs/api/`:
- **`asyncapi.yaml`** — 20 каналов / 23 message-схемы (MQTT)
- **`openapi.yaml`** — 18 endpoints (REST API контроллера)

Просмотр в браузере:
```bash
# AsyncAPI Studio (онлайн): https://studio.asyncapi.com/ → Import → asyncapi.yaml
# Swagger UI (онлайн):       https://editor.swagger.io/  → File → Import → openapi.yaml
```

Локальная валидация:
```bash
npx @asyncapi/cli validate docs/api/asyncapi.yaml
npx @apidevtools/swagger-cli validate docs/api/openapi.yaml
```

---

## История изменений

- **2026-05-10**: первая итерация интеграции.
  - Скопированы `asyncapi.yaml`, `openapi.yaml`, `README.md` и 3 doc-файла из контроллера.
  - В HMI: добавлен 4-й канал conductivity (`s4`), поддержка KWS-306L (`power_meter_data_t` + парсер + подписки), исправлен парсинг массива `diagnostics.modbus`, подписка на `ro_plant/availability`.
  - SYNC_NOTES переписан после сверки с реальным кодом контроллера: убраны ложные «расхождения» по командам mode / префиксу settings / структуре JSON / схеме алармов.

---

## Результат интеграции на 2026-12-09

Основа не изменилась: S3 `dev` @ `8f73af2b403882d6b61cf9433a8643e5b66efe1b`, P4 `feature/lvgl-ui` @ `549f4527a83cbd31cb05d071b0c3ec2fc59eaaff`.

### Закрыто

- DI1…DI8 приведены к `board_config.h`: NC-уровни, E-STOP, подтверждения насосов; насосы отображают OFF/STARTING/RUNNING/ERROR по DO+DI.
- `s4` выведен на мнемосхему, sensor modal и таблицу параметров; KWS LP/HP выведены в Diagnostics и pump modal.
- `controller_online`, MQTT connection и stale различаются; disconnect сбрасывает availability, команды кроме STOP/sync отклоняются и на UI, и на MQTT API.
- `silence` идёт в `ro_plant/command/silence`; `reset_fault` отдельный и доступен только в FAULT.
- Mode payload принимается только полным совпадением; пустые, префиксные и расширенные команды отклоняются.
- Добавлены retained `ro_plant/status/config/{pressure,doser,washing,timeouts}` и пустой `ro_plant/command/sync`: после SUBACK HMI получает полный status, настройки и активные аварии.
- Настройки редактируются во всех четырёх секциях, включая `step_timeout_s`. Применение подтверждается только status/config; offline NVS — кэш, не источник истины.
- Diagnostics хранит slave-адреса и сопоставляет по ним устройства; timestamp аварий — секунды uptime; alarm-коды локализованы RU/EN без усечения.
- Equipment modal использует только live-данные; неподдерживаемые наработка/даты/ресурс показываются как «—».
- Документация AsyncAPI/OpenAPI обновлена и валидирована; канонические копии S3 и P4 совпадают.

### Проверка

- S3: 13/13 host suites, IDF `basic.bin` build успешен.
- P4: IDF `ro_hmi.bin` build успешен; SDL `ro_hmi_sim.exe` build успешен.
- SDL сценарии: главная с `s4`, диагностика KWS/Modbus, filter/pump modal, промывка, настройки, numeric keypad, ack «Применено», RU/EN.
- AsyncAPI: valid, существующие governance warnings не являются ошибками; OpenAPI: valid.

### Не закрыто / требует стенда

- Wash elapsed/remaining: контроллер пока не публикует эти значения.
- Наработка и ресурс фильтра, насосов и мембран: API не предоставляет, поэтому «—».
- Реальный Orange Pi/Mosquitto/HA, Ethernet, RS-485, безопасные команды исполнительным механизмам и прошивка обеих плат. Host mocks и SDL не заменяют аппаратную приёмку.
