# ESP-NOW кнопки → USB HID клавиатура

Проект из двух прошивок на **ESP-IDF 5.5**:

| Прошивка | Плата | Роль |
|---|---|---|
| `button_node/` | ESP32-C3 SuperMini (TENSTAR ROBOT), Li-Po 3.7 В 250 мАч | спит в deep sleep, просыпается по кнопке, отправляет ESP-NOW пакет, засыпает |
| `receiver/`  | ESP32-S3 SuperMini, подключён к ПК по нативному USB | принимает ESP-NOW, эмулирует USB HID клавиатуру (TinyUSB) |

Зависимости Receiver: `espressif/esp_tinyusb` версии **2.4.0** (закреплена в
`receiver/main/idf_component.yml`, при сборке подтягивает `espressif/tinyusb`).

Дополнительно:

- `shared/button_packet.h` — общий формат пакета (CRC16, packed struct), включается в обе прошивки.
- `button_task.md` — исходное ТЗ.

```
esp_butt/
├── button_node/          # ESP32-C3: кнопка + батарея
│   ├── main/
│   │   ├── main.c          # сценарий "проснулся -> отправил -> уснул"
│   │   ├── button.c/.h     # GPIO0, антидребезг
│   │   ├── power.c/.h      # deep sleep, ADC батареи, seq, watchdog
│   │   ├── espnow_tx.c/.h  # Wi-Fi STA + ESP-NOW TX
│   │   └── Kconfig.projbuild
│   ├── partitions.csv, sdkconfig.defaults, CMakeLists.txt
├── receiver/             # ESP32-S3: ESP-NOW -> USB HID
│   ├── main/
│   │   ├── main.c          # оркестрация + UART-команды (RESET/LIST/STATUS)
│   │   ├── espnow_rx.c/.h  # Wi-Fi STA + ESP-NOW RX
│   │   ├── registry.c/.h   # MAC -> клавиша, очередь q,w,e,...
│   │   ├── nvs_store.c/.h  # таблица устройств в NVS
│   │   ├── hid_keyboard.c/.h # TinyUSB HID клавиатура
│   │   ├── idf_component.yml # espressif/esp_tinyusb 2.4.0
│   │   └── Kconfig.projbuild
│   ├── partitions.csv, sdkconfig.defaults, CMakeLists.txt
├── shared/button_packet.h
├── README.md
├── button_task.md        # исходное ТЗ
└── .gitignore
```

---

## 1. Схема подключения

### Button Node (ESP32-C3 SuperMini)

```
        ┌──────────────────────┐
        │  ESP32-C3 SuperMini  │
        │                      │
  BAT+ ─┤ 5V (или 3V3)        │
  BAT- ─┤ GND                  │
        │                      │
        │            GPIO0 ────┼──── кнопка ──── GND
        │                      │
        │             GPIO1 ───┼──────┬──── ADC (батарея через делитель)
        └──────────────────────┘      │
                                      │
   BAT+ ──[ R1 100k ]──┬──[ R2 100k ]──GND
                       │
                    GPIO1 (ADC1_CH1)
                       │
                    [ C 100nF ] ── GND
```

- **Кнопка**: между `GPIO0` и `GND`. Внутренняя подтяжка к 3.3 В включается прошивкой
  (`GPIO_PULLUP_ONLY`), нажатие = низкий уровень. Внешний резистор 10 кОм к 3V3 не обязателен,
  но повышает помехоустойчивость (особенно на длинных проводах).
- **Батарея**: делитель `R1 = R2 = 100 кОм` (коэффициент 2.0, ток делителя ≈ 21 мкА при 4.2 В).
  Конденсатор 100 нФ от `GPIO1` на `GND` снижает шум ADC. Коэффициент задаётся в menuconfig:
  `Button Node (ESP32-C3) → Battery divider ratio x100` (по умолчанию `200` = 2.00).
- **Питание платы**: у C3 SuperMini на входе стоит LDO (3.3 В). Батарею 3.7 В подавать на пин
  `5V` (LDO работает с малым dropout), а не на `3V3`: полностью заряженный Li-Po даёт 4.2 В,
  что выше предела ESP32-C3 (3.6 В).
- ESP32-C3 умеет просыпаться из deep sleep по уровню только на **GPIO0..GPIO5**, а ADC1
  доступен на **GPIO0..GPIO4** — прошивка проверяет это статическими assert-ами
  (`power.c`), а диапазоны в menuconfig ограничены.

### Receiver (ESP32-S3 SuperMini)

- Питание и данные — по **нативному USB** (GPIO19 = D-, GPIO20 = D+). Именно этот порт ПК
  видит как HID-клавиатуру.
- Логи и UART-команды (`RESET`) идут через **UART0**: `GPIO43` = TX, `GPIO44` = RX, 115200 8N1.
  Если на плате нет USB-UART моста, подключите USB-UART адаптер к этим пинам
  (USB-Serial-JTAG консоль отключена намеренно: она делит USB-периферию с TinyUSB).
- Антенна Wi-Fi должна быть на том же канале, что и кнопки (по умолчанию канал 6).

---

## 2. Сборка и прошивка

Окружение: **ESP-IDF v5.5.6**, `C:\Espressif\frameworks\esp-idf-v5.5.6`.
В PowerShell активируем окружение (python venv добавляется в PATH до `export.ps1`,
иначе Windows подхватывает заглушку `python.exe` из Microsoft Store):

```powershell
$env:IDF_TOOLS_PATH='C:\Espressif'
$env:PATH='C:\Espressif\python_env\idf5.5_py3.11_env\Scripts;C:\Espressif\tools\idf-python\3.11.2;' + $env:PATH
. 'C:\Espressif\frameworks\esp-idf-v5.5.6\export.ps1'
```

### Button Node (ESP32-C3)

```powershell
cd C:\project\esp_butt\button_node
idf.py -p COM5 flash monitor     # прошивка + монитор UART0 (115200)
```

В production-профиле (`sdkconfig.defaults`) выключено всё, что удлиняет путь
«нажатие → пакет» (подробности и цифры — §8):

| Настройка | Значение | Зачем |
|---|---|---|
| `CONFIG_BUTTON_NODE_ENABLE_LOGS` | `n` | логи приложения не печатаются |
| `CONFIG_BOOT_ROM_LOG_ALWAYS_OFF` | `y` | ROM-загрузчик молчит на каждой загрузке |
| `CONFIG_BOOTLOADER_LOG_LEVEL_NONE` | `y` | вторая ступень загрузчика молчит |
| `CONFIG_BOOTLOADER_SKIP_VALIDATE_IN_DEEP_SLEEP` | `y` | нет проверки SHA-256 образа при выходе из deep sleep |
| `CONFIG_ESP_CONSOLE_SECONDARY_NONE` | `y` | лог не дублируется в USB-Serial/JTAG |

Поэтому на рабочей прошивке `monitor` **ничего не покажет**, и строки
`waiting for download` тоже не будет (её печатает ROM-загрузчик). Для отладки
собирайте диагностический профиль: `sdkconfig.uartlog` (логи + ожидание
USB-хоста), `sdkconfig.timing` (логи без ожидания хоста — для замеров) или
`sdkconfig.uart_only` (кнопка без радио).

> Каталоги, собранные с `-D SDKCONFIG="<build>/sdkconfig"`, читают настройки из
> `<build>/sdkconfig` и overlay-файл игнорируют. Меняя `sdkconfig.*`, удалите
> `<build>/sdkconfig` (или весь каталог) и соберите заново.

#### Тестовый режим без кнопки: спам фальшивыми нажатиями

Если кнопки/батареи под рукой нет, а проверить весь тракт «C3 → эфир → S3 → лог/клавиша»
нужно, есть диагностическая сборка: узел **не засыпает** и каждые
`BUTTON_NODE_TEST_SPAM_PERIOD_MS` (по умолчанию 500 мс) отправляет обычный пакет
`BUTTON_EVENT_PRESS` с растущим `seq` — то есть ведёт себя как серия нажатий:

```powershell
cd C:\project\esp_butt\button_node
idf.py -B build_spam -D SDKCONFIG="build_spam/sdkconfig" `
       -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.spam" build
```

Образ `build_spam\button_node.bin` ≈ 790 КиБ, MAC приёмника и канал берутся из
`sdkconfig.defaults` (менять их не нужно). Прошивка (после `BOOT` + передёргивание USB):

```powershell
cd build_spam
python -m esptool --chip esp32c3 -p COM9 --no-stub `
       --before default_reset --after no_reset write_flash @flash_args
```

После прошивки `--after no_reset` оставляет чип в ROM-загрузчике — **передёрните USB**,
чтобы запустилась прошивка. Ожидаемая картина:

| Порт | Строки |
|---|---|
| C3 (`USB-Serial/JTAG`, вторичная консоль) | `TEST SPAM: fake PRESS every 500 ms, device=8c:fd:49:54:e2:f4` , затем `SPAM #n seq=n -> TX OK` каждые 500 мс |
| S3 (COM13, `USB-Serial/JTAG`) | `espnow_rx: PRESS from 8c:fd:49:54:e2:f4 seq=n battery=… mV rssi=… dBm` + `receiver: press: node … -> key 'q' (HID disabled, log only)` |

Watchdog бодрствования в этом режиме не взводится, deep sleep не вызывается: прошивать
только в тестовую плату и не оставлять надолго на батарее. Вернуть обычное поведение —
собрать без overlay (`idf.py -B build build`) и прошить как обычно.

#### Проверка кнопки и вывода в UART/USB без радио

Чтобы отделить проблемы кнопки/питания/логов от эфира, есть режим **UART-only**: Wi-Fi и
ESP-NOW не поднимаются, пакет никуда не отправляется, а каждое подтверждённое нажатие
печатается в UART0 **и** в USB-Serial/JTAG (вторичную консоль включает сам overlay
`sdkconfig.uart_only`: в production-профиле она выключена):

```powershell
cd C:\project\esp_butt\button_node
idf.py -B build_uart_only -D SDKCONFIG="build_uart_only/sdkconfig" `
       -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.uart_only" build
```

`sdkconfig.uart_only` включает `CONFIG_BUTTON_NODE_UART_ONLY=y` +
`CONFIG_BUTTON_NODE_UART_ONLY_KEEP_AWAKE=y`: узел **не засыпает**, порт не пропадает,
watchdog не взводится. Прошивка (`build_uart_only\button_node.bin` ≈ 198 КиБ):

```powershell
cd build_uart_only
python -m esptool --chip esp32c3 -p COM9 --no-stub `
       --before default_reset --after no_reset write_flash @flash_args
```

Затем **физический сброс** (кнопка RST/EN или передёрнуть USB): софт-ресет через
USB-Serial/JTAG на C3 всегда уводит в ROM-загрузчик, приложение из него не стартует.
Ожидаемый лог (COM9, 115200):

| Строка | Смысл |
|---|---|
| `UART-only keep-awake: press the button, each press is logged (device=8c:fd:49:54:e2:f4)` | режим запущен |
| `GPIO0 level now: 0 (0 = pressed, 1 = released)` | стартовый уровень пина кнопки |
| `button: stable press confirmed (25 ms debounce)` | антидребезг подтвердил нажатие |
| `UART_PRESS seq=n battery=… mV device=… press #k` | нажатие №k, счётчик `seq` из RTC-памяти |
| `release detected, ready for next press` | кнопка отпущена |
| `alive: GPIO0 level=1 (0 = pressed), presses=k` | heartbeat каждые 2 с |

Проверено на этой плате: 10 нажатий подряд → 10 строк `UART_PRESS` с `seq=1..10`, потерь
нет, `battery≈1.1 В` (батарея не подключена, питание от USB — это норма для стенда).
Вернуть обычное поведение — собрать без overlay (`idf.py -B build build`) и прошить.

Если нужно проверить именно **пробуждение из deep sleep** с логом в USB, этот режим
не подходит: в deep sleep USB-периферия выключается, и Windows не успевает открыть порт
за штатные ~200 мс бодрствования. Для такого теста в overlay задаются
`CONFIG_BUTTON_NODE_USB_LOG_WAIT_MS` (ждать подключения хоста перед отправкой) и
`CONFIG_BUTTON_NODE_USB_LOG_HOLD_MS` (держать бодрствование после отправки, heartbeat
каждые 500 мс) — пример `sdkconfig.uartlog`, watchdog при этом увеличивается
(`CONFIG_BUTTON_NODE_AWAKE_WATCHDOG_MS`, диапазон до 30000 мс).

### Receiver (ESP32-S3)

```powershell
cd C:\project\esp_butt\receiver
idf.py build      # при первой сборке скачает espressif/esp_tinyusb 2.4.0 (нужен интернет)
idf.py -p COM7 flash
```

`idf.py monitor` для Receiver работает только через UART0 (GPIO43/44): HID-порт
(нативный USB) занят клавиатурой, поэтому в `sdkconfig.defaults` включена консоль
`CONFIG_ESP_CONSOLE_UART_DEFAULT=y`, а USB-Serial-JTAG отключён и как основная, и как
вторичная консоль (`CONFIG_ESP_CONSOLE_SECONDARY_NONE=y`) — он делит линии GPIO19/20
с USB OTG.

Если USB-UART адаптера нет, есть диагностическая сборка **без HID**: логи идут прямо
по USB платы, см. `receiver/sdkconfig.serial` и раздел 12 («Вариант без HID»):

```powershell
idf.py -B build_serial -D SDKCONFIG="build_serial/sdkconfig" `
       -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.serial" build
```

Размеры образов после сборки (для контроля разметки 4 МБ):

| Образ | Размер | Раздел |
|---|---|---|
| `button_node.bin` | ≈ 804 КиБ | `factory` 0x10000, 1.9 МиБ (свободно ~59%) |
| `receiver.bin` | ≈ 768 КиБ | `factory` 0x10000, 1.9 МиБ (свободно ~61%) |

---

## 3. Первый запуск: MAC приёмника

1. Прошейте и запустите **Receiver**. В логе будет строка:

   ```
   I (312) espnow_rx: ESP-NOW ready, channel 6, receiver STA MAC 84:f7:03:aa:bb:cc
   ```

   Ту же информацию в любой момент выдаёт команда `STATUS` (см. §7).
2. Пропишите этот MAC в прошивку кнопки:
   `cd button_node; idf.py menuconfig` →
   **Button Node (ESP32-C3)** → **Receiver MAC address** → `84:f7:03:aa:bb:cc`,
   либо сразу в `button_node/sdkconfig.defaults` (`CONFIG_BUTTON_NODE_RECEIVER_MAC="..."`).
3. Пересоберите и прошейте кнопку.

Пока MAC равен `FF:FF:FF:FF:FF:FF`, узел **не отправляет** пакеты: в логе будет
`CONFIG_BUTTON_NODE_RECEIVER_MAC=... is invalid` — broadcast запрещён по ТЗ.

Каналы должны совпадать: `BUTTON_NODE_WIFI_CHANNEL` (кнопка) = `RECEIVER_WIFI_CHANNEL`
(приёмник), по умолчанию 6 у обоих.

---

## 4. Формат пакета (`shared/button_packet.h`)

Пакет — `packed`-структура, little-endian, 15 байт:

| Смещение | Размер | Поле | Описание |
|---|---|---|---|
| 0 | 1 | `magic` | `0xB7` — защита от постороннего трафика |
| 1 | 1 | `version` | версия протокола, сейчас `1` |
| 2 | 6 | `device_id` | MAC ESP32-C3 (STA), читается `esp_read_mac()` |
| 8 | 1 | `event` | `0` = PRESS, `1` = RELEASE, `2` = LONG_PRESS |
| 9 | 2 | `seq` | счётчик пакетов (в RTC-памяти, переживает deep sleep) |
| 11 | 2 | `battery_mv` | напряжение батареи, мВ |
| 13 | 2 | `crc` | CRC16-CCITT-FALSE (poly `0x1021`, init `0xFFFF`) по байтам 0..12 |

Проверки на приёмнике: размер = 15, `magic`, `version`, CRC. Битые пакеты
отбрасываются и логируются (не чаще, чем каждый 10-й). Сейчас обрабатывается только
`PRESS`; `RELEASE`/`LONG_PRESS` зарезервированы и логируются на уровне `DEBUG`.

---

## 5. Логика Button Node

```
deep sleep ──(кнопка: GPIO0 -> GND, пробуждение по LOW)──► boot
   │                                                         │
   │  1. power_arm_watchdog(500 мс)                          │
   │  2. настройка GPIO + wakeup(LOW)                        │
   │  3. антидребезг 25 мс + 5 выборок в задаче btn_probe    │
   │     └─ идёт ПАРАЛЛЕЛЬНО с шагами 4-5 (подъём Wi-Fi)     │
   │  4. ADC батареи (8 отсчётов + калибровка)               │
   │  5. seq++ (RTC-память)                                  │
   │  6. Wi-Fi STA + ESP-NOW, peer = MAC Receiver            │
   │     └─ ждём WIFI_EVENT_STA_START + прогрев радио 40 мс   │
   │     └─ кнопка отпущена -> гасим радио, сразу deep sleep  │
   │  7. esp_now_send, ждём callback (100 мс)                │
   │     └─ нет ACK -> повтор (всего до 3 попыток, пауза 20 мс)│
   │  8. espnow_tx_deinit()                                  │
   │  9. кнопка ещё нажата?                                  │
   │     ├─ нет  -> ждём до HOLD_WAIT_MS, wakeup(LOW)        │
   │     │           (+ страховочный таймер)                 │
   │     └─ да   -> сон только по таймеру (HOLD_POLL_MS):    │
   │                каждая загрузка проверяет пин, пакет не   │
   │                шлёт; после отпускания -> wakeup(LOW)     │
   └──────────────── deep sleep ─────────────────────────────┘
```

Важные детали:

- **Пробуждение по отпусканию не используется.** Раньше узел при удержании засыпал с
  пробуждением по ВЫСОКОМУ уровню. На ESP32-C3 это ломается: в `esp_deep_sleep_start()`
  IDF для режима HIGH сам отключает pull-up и включает pull-down на пине
  (`gpio_deep_sleep_wakeup_prepare()` в `sleep_modes.c`), а кнопка «пин → GND» держит пин
  в LOW — высокого уровня не будет, и узел засыпал навсегда (§10, причина 3). Теперь
  удержание обрабатывается ожиданием отпускания (`BUTTON_NODE_HOLD_WAIT_MS`, 2 с) и, если
  кнопку так и держат, — таймерным опросом (`BUTTON_NODE_HOLD_POLL_MS`, 100 мс), при
  котором пакет не отправляется. Сон всегда взводится по LOW (нажатие).
- **Watchdog 500 мс** (`power_arm_watchdog`) — `esp_timer`, который принудительно вызывает
  `esp_deep_sleep_start()`, если что-то пошло не так (нет ACK, завис Wi-Fi и т.п.). На время
  ожидания отпускания он перевзводится на `HOLD_WAIT_MS + 1000`.
- **Страховочный таймер сна** (`BUTTON_NODE_SLEEP_GUARD_MS` = 5 мин): узел всегда
  просыпается по таймеру, даже если пробуждение по GPIO не сработает. Такое пробуждение
  пакет не шлёт (флаг в RTC-памяти), оно только перевзводит сон — «застрять» в сне
  навсегда нельзя.
- **PHY-калибровка кэшируется в NVS** (`CONFIG_ESP_PHY_CALIBRATION_AND_DATA_STORAGE`),
  поэтому Wi-Fi после deep sleep поднимается заметно быстрее.
- **Повторы вместо одной попытки.** После deep sleep радио «холодное», и первый кадр
  теряется регулярно (см. §10, «Со сном нажатия не доходят»). Поэтому
  `espnow_tx_send()` шлёт пакет до `CONFIG_BUTTON_NODE_SEND_ATTEMPTS` раз (3) с паузой
  `CONFIG_BUTTON_NODE_SEND_ATTEMPT_GAP_MS` (20 мс) и останавливается на первом ACK.
  Receiver гасит повторы по `(MAC, seq)` в окне 200 мс, лишних символов не будет.
- **Прогрев радио.** `espnow_tx_init()` ждёт `WIFI_EVENT_STA_START`, затем ставит канал,
  добавляет peer и выдерживает `CONFIG_BUTTON_NODE_TX_SETTLE_MS` (40 мс) до отправки.
- **Антидребезг идёт параллельно с радио.** Проверка кнопки (25 мс + 5×2 мс) выполняется
  отдельной задачей `btn_probe` (приоритет 5), а `espnow_tx_init()` запускается сразу
  после неё; результат забирается уже после подъёма Wi-Fi (`button_probe_pressed()`).
  Поэтому ожидание дребезга не добавляется к задержке «нажатие → символ». Если задачу
  не удалось создать (нет памяти), проверка выполняется в текущей задаче — прежнее
  поведение. Проверка «нажатие подтверждено» всё равно выполняется до `esp_now_send()`:
  отпущенная кнопка пакет не отправляет (кроме случая `ACCEPT_SHORT_PRESS`, см. ниже).
- **Короткое нажатие не теряется.** До проверки кнопки проходит ~150–250 мс после
  пробуждения (зависит от профиля сборки, см. §8), поэтому нажатие 0.1–0.2 с уже
  отпущено. С `CONFIG_BUTTON_NODE_ACCEPT_SHORT_PRESS=y` (по умолчанию) пробуждение по
  низкому уровню GPIO считается нажатием и пакет отправляется; служебные пробуждения
  (таймерный опрос удержания, страховочный таймер) пакет не шлют.
- Логи отключаются в menuconfig (`Button Node (ESP32-C3) → Enable UART logs` = `n`);
  UART0 у C3 — `GPIO21` TX / `GPIO20` RX, 115200.
- Все параметры (GPIO, делитель, таймауты, канал) вынесены в menuconfig
  (`Button Node (ESP32-C3)`), значения по умолчанию — в `button_node/main/Kconfig.projbuild`.

---

## 6. Логика Receiver

1. Приём ESP-NOW (`espnow_rx.c`): проверка размера, `magic`, `version`, CRC16.
2. **Реестр** (`registry.c` + `nvs_store.c`, namespace `btn_reg`, ключ `table`):
   до 32 записей `device_id → assigned_key`; хранится одним blob-ом с заголовком
   (`magic "BTN1"`, версия, количество), поэтому обновление атомарно.
3. **Назначение клавиш** — первая свободная из очереди:

   ```
   q w e r t y u i o p
   a s d f g h j k l
   z x c v b n m
   1 2 3 4 5 6 7 8 9 0
   ```

   Новая кнопка получает `q`, следующая `w` и т.д. Назначение сразу пишется в NVS и
   переживает перезагрузку. Когда заняты все 32 места — новые устройства игнорируются
   с предупреждением в логе.
4. **Дедупликация**: пакет с тем же `seq` от того же `device_id`, пришедший в течение
   `RECEIVER_DEDUP_WINDOW_MS` (по умолчанию 200 мс), считается повтором и не даёт
   повторного нажатия. Это нужно, потому что узел повторяет отправку при потере ACK.
5. **HID** (`hid_keyboard.c`): нажатие ставится в очередь, задача `hid_kbd` отправляет
   report `[key,0,0,0,0,0]`, ждёт `RECEIVER_HID_PRESS_MS` (15 мс) и отправляет report
   `[0,...]`. Интервал опроса endpoint — 8 мс. Если ПК не подключён, клавиша
   отбрасывается с предупреждением, приём продолжает работать.
6. В логе для каждого нажатия видно: MAC, `seq`, `battery_mv`, RSSI и задержку
   «пакет → HID».



---

## 7. UART-команды Receiver и сброс реестра

Команды принимаются по **UART0** (GPIO43 TX / GPIO44 RX, 115200 8N1, завершение — `Enter`),
регистр не важен:

| Команда | Действие |
|---|---|
| `RESET` | очищает реестр `device_id → key` в NVS (и в RAM) и перезагружает плату |
| `LIST`  | печатает таблицу: № , MAC, назначенный символ и HID usage ID |
| `STATUS`| MAC приёмника, канал Wi-Fi, состояние USB (mounted/not mounted), число устройств, uptime, free heap |
| `HELP`  | краткая подсказка |

Сброс реестра (порядок действий):

1. Подключитесь к UART0 приёмника: `idf.py -p COM7 monitor`
   (или любой терминал, 115200 8N1).
2. Введите `RESET` и нажмите Enter.
3. В логе появится `RESET: clearing registry and rebooting`; после перезагрузки
   `registry is empty`, а первая нажатая кнопка снова получит `q`.

Эквивалент без консоли: стереть NVS целиком —
`idf.py -p COM7 erase-flash` (сотрёт и Wi-Fi калибровку, это нормально).

---

## 8. Задержка и энергопотребление

**Задержка** (нажатие → символ на ПК). Замеры на этой плате (диагностическая прошивка
с логами) дали ≈510 мс, причём почти половина — не радио, а печать лога и проверка
образа при старте. Поэтому production-профиль выключает всё, что не нужно для нажатия:

| Этап | Было (измерено) | Стало | Чем убрано |
|---|---|---|---|
| сброс → первая строка `app_main` (ROM-лог + загрузчик + проверка SHA-256 образа) | 268 мс | ~150–180 мс | `BOOT_ROM_LOG_ALWAYS_OFF=y`, `BOOTLOADER_LOG_LEVEL_NONE=y`, `BOOTLOADER_SKIP_VALIDATE_IN_DEEP_SLEEP=y` |
| антидребезг 25 мс + 5 выборок | 44 мс | 0 мс в критическом пути | проверка в задаче `btn_probe` идёт параллельно с подъёмом Wi-Fi |
| ADC батареи + `seq++` | 2 мс | 2 мс | — |
| Wi-Fi STA + ESP-NOW + прогрев 40 мс + отправка | 186 мс | 186 мс | не менялось |
| приёмник: пакет → HID report | 2–3 мс | 2–3 мс | — |
| HID report → символ в поле ввода ПК | 8–15 мс | 8–15 мс | опрос endpoint 8 мс |
| **итого нажатие → символ** | **≈ 510 мс** | **≈ 350–390 мс** | |

Дополнительно `CONFIG_BUTTON_NODE_ENABLE_LOGS=n` убирает из горячего пути печать строк
(каждая строка на USB-Serial/JTAG — это ожидание FIFO), поэтому на production-прошивке
`idf.py monitor` молчит: это нормально, а не зависание (§2, §10).

Если первый кадр потерялся, добавляется ещё ~50 мс на повтор (обычно одна попытка
проходит сразу); watchdog 500 мс рассчитан с запасом.

### Как измерить самому

Профиль `sdkconfig.timing` = production + включённые логи, но без ожидания USB-хоста
перед отправкой (оно бы исказило метки) и с удержанием 2 с после отправки (иначе окно
бодрствования ~250 мс и хост не успевает открыть порт):

```powershell
cd C:\project\esp_butt\button_node
idf.py -B build_timing -D SDKCONFIG="build_timing/sdkconfig" `
       -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.timing" build
idf.py -B build_timing -p COM9 flash
..\tools\capture-wake.ps1 -Port COM9 -Seconds 60 -LogFile wake_timing.log
```

Что читать в логе:

- `power: wakeup #N ... cause=GPIO` — число в скобках, мс от сброса: это «сброс →
  `app_main`» (в замере было 268 мс, в production-профиле меньше);
- `button_node: TX seq=... battery=...` — момент формирования пакета;
- `button_node: TX OK after 1 attempt(s), total awake N ms` — время от `app_main` до
  конца отправки (в замере 186 мс приходилось на Wi-Fi/ESP-NOW + прогрев);
- на приёмнике `key 0x14 sent: packet->HID 2.4 ms` — от приёма пакета до HID;
- полную задержку удобно оценить, сопоставив `HH:mm:ss.fff` строки из `capture-wake.ps1`
  с моментом появления символа в поле ввода (или видео с таймером в кадре).

Дальнейшее уменьшение (по убыванию эффекта): `CONFIG_BUTTON_NODE_TX_SETTLE_MS` 40 → 25
(риск потерять первый кадр), `HID_POLL_INTERVAL_MS` в `hid_keyboard.c` 8 → 4 мс,
`CONFIG_BUTTON_NODE_DEBOUNCE_MS` 25 → 20.

**Энергопотребление Button Node**

- В deep sleep ток определяется платой: голый ESP32-C3 — единицы мкА; на SuperMini
  добавляются LDO и USB-UART мост (реально десятки–сотни мкА). Для «единиц мкА»
  нужна отдельная плата без LDO/моста и питание 3.0–3.6 В напрямую на `3V3`.
- Делитель батареи 100к/100к добавляет ≈ 21 мкА постоянно; для батарейного устройства
  можно увеличить номиналы до 1 МОм (ток ≈ 2 мкА), оставив конденсатор 100 нФ —
  ADC всё равно требует низкоомного источника, поэтому 100к/100к + 100 нФ — компромисс.
- Время бодрствования ограничено watchdog-ом 500 мс; типично 230–350 мс, что при
  250 мА·ч батарее даёт тысячи нажатий.
- Страховочный таймер сна (`CONFIG_BUTTON_NODE_SLEEP_GUARD_MS` = 5 мин) добавляет одно
  короткое пробуждение (~150 мс, радио не поднимается) раз в 5 минут — в среднем
  ~0.01 мА; при желании отключается (`0`).
- Внутренняя подтяжка пина кнопки во сне (`CONFIG_ESP_SLEEP_GPIO_ENABLE_INTERNAL_RESISTORS=y`,
  ~45 кОм) даёт ≈70 мкА. Если поставить внешний резистор 10 кОм к 3V3, можно выключить
  эту опцию — пин во сне останется подтянутым внешним резистором, а ток упадёт.
- Ожидание отпускания (`CONFIG_BUTTON_NODE_HOLD_WAIT_MS` = 2 с) — единственный случай,
  когда узел остаётся бодрым дольше watchdog-а: при обычном нажатии палец убирают за
  100–300 мс, так что ожидание почти всегда заканчивается сразу. Если кнопку держат
  дольше, узел уходит в сон с таймерным опросом (~10 мс работы на каждые 100 мс).

Замеры тока удобно делать USB-тестером с функцией «mA·h/мкА» или токовыми клещами
в разрыв батареи: в deep sleep ток стабилен, при нажатии видно импульс ~80–120 мА
длительностью ~0.3 с.

---

## 9. Ограничения текущей версии

- **Один приёмник на кнопку**: MAC приёмника прописан в прошивке узла (по ТЗ).
  Сменить приёмник = перепрошить узел.
- **Нет шифрования ESP-NOW** (LMK) и нет списка пиров на приёмнике: любой
  ESP32 в радиусе с корректным CRC и `magic` может «нажать» клавишу. Для домашнего
  применения приемлемо; для усиления — добавить общий LMK (ESP-NOW v2 поддерживает
  шифрование) и список разрешённых MAC.
- **Дедупликация по одному слоту**: хранится последняя пара `(mac, seq)`, поэтому
  повторы «переживаются» только в пределах 200 мс и только для последнего устройства.
  Для сценариев с одновременным нажатием нескольких кнопок стоит держать таблицу
  последних `seq` на каждое устройство.
- **Событие `RELEASE` не используется**: удержание кнопки не даёт автоповторов, но и
  «долгое нажатие» (LONG_PRESS) пока не формируется.
- **Wakeup только GPIO0..GPIO5** (аппаратное ограничение C3), ADC — только ADC1
  (GPIO0..GPIO4); в menuconfig диапазоны ограничены.
- **HID без модификаторов и раскладки**: отправляются usage ID латинских букв/цифр;
  какой символ появится в поле ввода, зависит от активной раскладки ПК.
- **Один HID-интерфейс, boot-протокол**, 8-байтный report; NKRO/мультимедиа-клавиши
  не поддерживаются.
- Receiver не создаёт Wi-Fi сеть и не подключается к роутеру: STA-интерфейс нужен
  только как «носитель» ESP-NOW, канал фиксирован настройкой.

Идеи развития: LMK-шифрование и whitelist MAC, таблица `seq` на устройство,
LONG_PRESS по таймеру удержания, второй HID-интерфейс с мультимедиа-клавишами,
передача уровня батареи в `STATUS`/`LIST`.

---

## 10. Диагностика

| Симптом | Причина / решение |
|---|---|
| `CONFIG_BUTTON_NODE_RECEIVER_MAC="FF:..." is invalid` | в прошивку кнопки не прописан MAC приёмника (§3) |
| `esp_now_send status: FAIL (no ACK from receiver)` | приёмник выключен/далеко, разные каналы, MAC принадлежит другой плате |
| `esp_now_send callback timeout` | нет ACK и callback не пришёл; кнопка уйдёт в сон по watchdog-у |
| На ПК не появляется клавиатура | проверьте, что кабель в нативном USB-порту S3 (GPIO19/20), `STATUS` должен показать `USB keyboard : mounted` |
| `USB host is not connected, key 0x.. dropped` | ПК не подключён к HID-порту в момент нажатия |
| Клавиша появилась, но не та | другое устройство заняло `q`/`w`… раньше: `LIST`, затем `RESET` и нажмите кнопки в нужном порядке |
| Двойное срабатывание | увеличьте `RECEIVER_DEDUP_WINDOW_MS` (200 → 300) |
| Кнопка «просыпается», но не шлёт | посмотрите лог: `no stable press, back to deep sleep` = дребезг/отпущена; увеличьте `BUTTON_NODE_DEBOUNCE_MS` |
| Порт C3 есть, но нажатия «ничего не делают» | чип остался в ROM-загрузчике после `esptool --after no_reset/hard_reset`: заливайте с `--after watchdog_reset` или передёрните USB (см. ниже) |
| `monitor` на C3 молчит, нет даже `waiting for download` | production-профиль: ROM-лог, загрузчик и логи приложения выключены (`BOOT_ROM_LOG_ALWAYS_OFF`, `BOOTLOADER_LOG_LEVEL_NONE`, `BUTTON_NODE_ENABLE_LOGS=n`). Для логов собирайте `sdkconfig.uartlog`/`sdkconfig.timing` (§2, §8) |
| В логе `btn_probe task not created, checking the button in place` | не хватило памяти на задачу проверки кнопки; проверка выполнена в основной задаче (медленнее на ~35 мс). Проверьте свободную heap и размер стека задачи |
| Без сна всё работает, со сном часть нажатий теряется | три причины: потерянный первый кадр после deep sleep, слишком короткое нажатие, удержание кнопки (см. ниже) |
| После одного **длинного** нажатия кнопка «умирает» до передёргивания питания | узел засыпал с пробуждением по HIGH, а IDF во сне включает pull-down — см. причину 3 ниже (`BUTTON_NODE_HOLD_WAIT_MS`) |
| Кнопка держится долго, узел в логе пишет `hold-poll: ...` | норма: таймерный опрос удержания, пакет не отправляется; после отпускания восстанавливается обычное пробуждение по LOW |
| Кнопка шлёт пакеты постоянно | провод кнопки наводками тянет GPIO0 вниз: подтяжка 10 кОм к 3V3 + конденсатор 100 нФ на GPIO0 |
| Нет логов на приёмнике | консоль только на UART0 (GPIO43/44, 115200); USB-Serial-JTAG отключён |
| `registry blob is invalid` после смены версии | запись от старой прошивки: выполните `RESET` или `erase-flash` |
| Батарея намерена неверно | подберите `BUTTON_NODE_BATTERY_DIVIDER_X100` под реальные резисторы и проверьте мультиметром |

Полезные команды:

```powershell
idf.py size                 # карта памяти прошивки
idf.py -p COM7 monitor      # логи Receiver (UART0)
idf.py -p COM5 monitor      # логи Button Node (UART0)
idf.py -p COM7 erase-flash  # полный сброс NVS (реестр, калибровка)
esptool.py -p COM7 read_mac # MAC платы (если лог недоступен)
```

### «Со сном нажатия не доходят»: три настоящие причины

Симптом: в режиме без deep sleep (`CONFIG_BUTTON_NODE_NO_SLEEP`) каждое нажатие
доходит, а в штатном режиме часть нажатий пропадает.

**Причина 1: первый кадр после deep sleep теряется.** Узел поднимает
Wi-Fi/ESP-NOW с нуля и отправляет пакет через ~60–200 мс после `esp_wifi_start()`.
В таком состоянии первый кадр регулярно теряется (PHY/канал ещё не «прогрелись»),
а прежняя версия делала ровно одну попытку и через ~200 мс уходила в сон — второго
шанса не было. Без сна радио уже поднято, поэтому там эта потеря незаметна.

Измерение на этой плате: тестовый режим `CONFIG_BUTTON_NODE_TEST_COLD_TX`
(каждые 2 с: поднять радио с нуля → пакет → погасить), 19 стартов подряд,
приёмник включён.

| Что делала прошивка | Результат |
|---|---|
| 1 попытка, без прогрева (прежнее поведение) | 4 из 19 нажатий потеряно (21 %), и все потери — в первых стартах после включения |
| 3 попытки + 40 мс прогрев (текущая версия) | 19 из 19 доставлено (`ok=19 fail=0`), 15 из них — с первой попытки |

В логе это видно построчно: `ACK only on attempt 2/3 (first frames were lost)` —
первая попытка потерялась, спасла вторая, которой раньше не было.

**Причина 2: короткое нажатие заканчивается раньше, чем прошивка проснулась.**
От пробуждения по GPIO до строки `wakeup #N` в логе проходит ~250–270 мс
(ROM-загрузчик + инициализация). Нажатие 0.1–0.2 с к этому моменту уже отпущено,
`button_wait_stable_press()` возвращает `false`, и узел уходит в сон с сообщением
`no stable press` — пакет не отправляется. Поэтому раньше надёжно работали только
«уверенные» нажатия ~0.3 с и длиннее.

Решение — `CONFIG_BUTTON_NODE_ACCEPT_SHORT_PRESS` (по умолчанию **включено**):
если узел проснулся по НИЗКОМУ уровню GPIO, но кнопка уже отпущена, нажатие всё
равно отправляется (в логе `short press: button released during boot, sending
anyway`). Служебные пробуждения (таймерный опрос удержания, страховочный таймер)
пакет не отправляют — их цель хранится в RTC-памяти (`power_wake_target_t`).

**Причина 3: после длинного нажатия узел засыпал «на отпускании» и больше не
просыпался.** Симптом: короткие нажатия доходят все, но стоит один раз задержать
кнопку — и дальше ни одно нажатие не работает (в логе после этого нет ни одной
новой строки `wakeup #N`).

Причина в ESP-IDF, а не в кнопке. Прежняя версия при удержании засыпала с
пробуждением по ВЫСОКОМУ уровню («проснуться на отпускании»). В
`esp_deep_sleep_start()` IDF для этого режима переконфигурирует пин
(`components/esp_hw_support/sleep_modes.c`, `gpio_deep_sleep_wakeup_prepare()`):

```c
#if CONFIG_ESP_SLEEP_GPIO_ENABLE_INTERNAL_RESISTORS
        if (s_config.gpio_trigger_mode & BIT(gpio_idx)) {   /* режим HIGH */
            gpio_pullup_dis(gpio_idx);
            gpio_pulldown_en(gpio_idx);      /* включается подтяжка ВНИЗ */
        } else {
            gpio_pullup_en(gpio_idx);
            gpio_pulldown_dis(gpio_idx);
        }
#endif
```

То есть во сне у пина принудительно включается pull-down (~45 кОм). Наша кнопка
замыкает пин на GND, а «отпущено» — это HIGH, который держится только подтяжкой
вверх. IDF её отключает и сажает пин вниз, поэтому отпускание кнопки высокого
уровня не даёт: событие, на которое узел «поставил будильник», не наступает
никогда. Узел спит, пока не передёрнуть питание/USB — снаружи это выглядит как
«кнопка умерла после одного удержания».

Решение (Kconfig, по умолчанию уже включено):

| Параметр | Значение | Что делает |
|---|---|---|
| `BUTTON_NODE_HOLD_WAIT_MS` | 2000 | ждём отпускания в текущей загрузке; обычно палец убирают раньше, и узел засыпает с обычным пробуждением по LOW |
| `BUTTON_NODE_HOLD_POLL_MS` | 100 | если кнопку держат дольше — сон **только по таймеру**: каждая загрузка проверяет пин, пакет не отправляет и снова засыпает; после отпускания взводится пробуждение по LOW |
| `BUTTON_NODE_SLEEP_GUARD_MS` | 300000 | страховочное пробуждение по таймеру вместе с обычным сном: даже при отказе GPIO-пробуждения узел проснётся и перевзведёт сон (пакет не шлёт, ~0.01 мА) |

Проверка: одно удержание ~2 с, затем 5 коротких нажатий — в логе узла
`button is still held: ...` (или `timer-only sleep`), затем `hold-poll: button
released, wakeup armed for next press` и по одному `TX OK` на каждое короткое
нажатие, без лишних пакетов на отпускание. В логе приёмника — ровно 6 строк
`PRESS from ...`.

Проверить причину 1 на своём железе без кнопки:

```powershell
# C3: «холодное» радио каждые 2 с (текущая логика: 3 попытки + прогрев)
idf.py -B build_coldtx -D SDKCONFIG="build_coldtx/sdkconfig" `
       -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.coldtx" build flash

# C3: то же, но с прежней логикой (1 попытка, без прогрева) — для сравнения
idf.py -B build_coldtx1 -D SDKCONFIG="build_coldtx1/sdkconfig" `
       -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.coldtx1" build flash
```

Ищите в логе узла строки `COLD_TX #N ... -> TX OK / ESP_FAIL`, в логе приёмника —
`PRESS from ...`. После теста верните рабочую прошивку: `idf.py build flash`.

**Ловушка прошивки и монитора (проверено на этой плате).**

- После `esptool ... --after no_reset` / `--after hard_reset` ESP32-C3 часто
  остаётся в ROM-загрузчике: COM-порт есть, `esptool --before no_reset chip_id`
  отвечает мгновенно, но приложение не работает и нажатия «ничего не делают».
  Надёжно запускает приложение `--after watchdog_reset` (или переподключение USB).
- **Открытие COM-порта C3 сбрасывает чип** (`rst:0x15 (USB_UART_CHIP_RESET)`), причём
  сброс приходит именно в момент нажатия — а так как после сброса кнопка уже
  отпущена, нажатие «теряется». Поэтому не считайте нажатия, одновременно
  открывая порт узла: проверяйте результат по появлению символов на ПК, а лог
  снимайте отдельными прогонами.

---

## 11. Быстрый чек-лист запуска

1. `receiver`: `idf.py build flash`, дождаться `ESP-NOW ready ... MAC xx:xx:...` и
   `USB keyboard installed`.
2. Вставить HID-порт в ПК, убедиться, что в диспетчере устройств появилась клавиатура
   (`STATUS` → `mounted`).
3. `button_node`: прописать MAC, `idf.py build flash`.
4. Нажать кнопку → в логе приёмника `PRESS from ... seq=1`, на ПК появляется `q`.
5. Вторая кнопка (другой C3) → `w`, третья → `e` и т.д. Назначения сохраняются в NVS.
6. Для переназначения: `RESET` по UART, затем нажимать кнопки в нужном порядке.


---

## 12. Особенности конкретной платы ESP32-S3 (дефект SRAM)

Плата ESP32-S3 SuperMini (ESP32-S3FH4R2, MAC `90:da:72:4a:17:4c`) при проверке показала
две проблемы, вызванные одним дефектом чипа:

1. `idf.py flash` падает с `MD5 of file does not match data in flash` — flasher-stub получает
   единичные битовые ошибки при записи (ROM-загрузчик `--no-stub` пишет корректно).
2. Прошитый образ не стартует:
   `assert failed: s_prepare_reserved_regions memory_layout_utils.c:86 (reserved[i].start <= reserved[i].end)`.

Проверка памяти через OpenOCD/JTAG показала «залипший» бит SRAM: если записать `0xFF`
в диапазон `0x3FCC0000..0x3FCEF000`, читается `0x3FCEAFBE = 0xDF` (не удерживается бит `0x20`).
Именно в этой области лежит стартовый стек (`0x3FCE9700..0x3FCEEE34`), в котором
инициализация heap формирует таблицу reserved-регионов — поэтому паника происходит
до `app_main`.

**Вывод: модуль неисправен (дефект SRAM), корректное решение — заменить плату.**
До замены стоит исключить питание: другой USB-порт/кабель, желательно с внешним питанием.

### Обход для проверки прошивки на этой плате

В проекте появилась опция `CONFIG_RECEIVER_RESERVE_FAULTY_SRAM_PAGE`
(`menuconfig` → *Button Receiver (ESP32-S3)* → *Reserve SRAM page with a defective cell*).
Она через `SOC_RESERVE_MEMORY_REGION()` (заголовок `heap_memory_layout.h`) вычитает
страницу `0x3FCEA000..0x3FCEB000` из доступной памяти, поэтому дефектная ячейка
не попадает ни в кучу, ни в стеки задач, ни в буферы Wi-Fi/LWIP/TinyUSB.

Для этой платы нужны две настройки сразу:

- `CONFIG_COMPILER_OPTIMIZATION_ASSERTIONS_DISABLE=y` — инициализация heap
  «переживает» испорченную запись (таблица reserved-регионов строится на ROM-стеке,
  который физически проходит через дефектную страницу);
- `CONFIG_RECEIVER_RESERVE_FAULTY_SRAM_PAGE=y` — исключает саму страницу из кучи.

Готовый набор значений — файл `receiver/sdkconfig.diag`, сборка в отдельной папке:

```powershell
cd receiver
idf.py -B build_diag -D SDKCONFIG="build_diag/sdkconfig" `
       -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.diag" build

# прошивать только ROM-загрузчиком (--no-stub), иначе MD5 mismatch:
python -m esptool --chip esp32s3 -p COM13 --no-stub --before default_reset `
    write_flash --flash_mode dio --flash_freq 80m --flash_size 4MB `
    0x0 build_diag\bootloader\bootloader.bin `
    0x8000 build_diag\partition_table\partition-table.bin `
    0x10000 build_diag\receiver.bin
```

Проверить, что резервирование реально попало в образ: таблица reserved-регионов лежит
в `.flash.rodata` между символами `soc_reserved_memory_region_start` и
`soc_reserved_memory_region_end` из `build_diag/receiver.map`; в конце таблицы должна
быть пара `0x3FCEA000 0x3FCEB000`:

```powershell
xtensa-esp32s3-elf-objdump -s -j .flash.rodata build_diag\receiver.elf |
    Select-String "00a0ce3f 00b0ce3f"
```

Проверено на этой плате: в системе появляется `HID\VID_303A&PID_4004`
(«ESP Button Receiver» / «ESP32-S3 HID Keyboard»), COM-порт USB-Serial-JTAG при этом исчезает.

MAC приёмника для настройки Button Node: **`90:DA:72:4A:17:4C`** (базовый MAC чипа = STA MAC),
канал Wi-Fi — 6 (значение по умолчанию в обоих проектах).

Резервирование страницы вместе с выключенными `assert` — **обход дефекта, а не исправление**:
чип остаётся неисправным, для «боевого» устройства его нужно заменить.

### Результат проверки связки на этой плате

| Проверка | Результат |
|---|---|
| Загрузка Receiver с `RECEIVER_RESERVE_FAULTY_SRAM_PAGE=y` | OK, паники нет, `HID\VID_303A&PID_4004` в системе |
| Стабильность Receiver | 30+ минут без перезагрузки USB (`DEVPKEY_Device_LastArrivalDate` не менялся) |
| ESP-NOW: нажатие кнопки Button Node (MAC `90:DA:72:4A:17:4C`, канал 6) | символ `q` появляется на ПК (в русской раскладке — `й`) |
| Ресурсы: куча, стеки задач, буферы Wi-Fi/TinyUSB | страница `0x3FCEA000..0x3FCEB000` вне кучи |

Нажатия срабатывают не всегда, если кнопка не впаяна, а имитируется замыканием
`GPIO0`→`GND` проводом/пинцетом: узел требует, чтобы пин оставался низким всё время
пробуждения и антидребезга (~40 мс после старта, реально удерживать ~0.3–0.5 с),
иначе контакт отбрасывается как дребезг. Кроме того, если удерживать замыкание дольше
`BUTTON_NODE_RELEASE_POLL_MS` (30 мс), узел засыпает в режиме «просыпаться по отпусканию»,
и следующее срабатывание произойдёт только после размыкания. С настоящей тактовой
кнопкой поведение стабильное.

### Возврат платы в режим загрузки и доступ к логам

После запуска прошивки TinyUSB занимает USB (GPIO19/20), поэтому USB-Serial-JTAG
недоступен: COM-порт и JTAG пропадают. Для перепрошивки — зажать **BOOT (GPIO0)**,
затем подключить USB (или нажать RESET): появится порт `USB JTAG/serial debug unit`.

**Важно:** сброс через USB-Serial-JTAG защёлкивает режим загрузки. И `--after hard_reset`
у esptool, и `reset run` в OpenOCD дают
`rst:0x15 (USB_UART_CHIP_RESET), boot:0x20 (DOWNLOAD(USB/UART0))`, после чего чип остаётся
в ROM (`waiting for download`, PC в районе `0x4004xxxx`), сколько его ни ресеть — сбросы
ядра его из этого состояния не выводят. Кнопка BOOT при этом не при чём
(`GPIO_IN = 0x3C000009`, GPIO0 = 1). Чтобы плата реально запустила приложение, нужно
**снять и снова подать питание** (вынуть/вставить USB-кабель). Поэтому после прошивки
всегда проверяйте: появилось `HID\VID_303A&PID_4004` — приложение стартовало,
остался `USB JTAG/serial debug unit` (PID 1001) — плата всё ещё в режиме загрузки.

Логи и UART-команды (`LIST`, `STATUS`, `RESET`, `HELP`) в сборке с HID доступны только
через UART0: GPIO43 = TX, GPIO44 = RX, 115200 8N1 — нужен USB-UART адаптер.
Вывести логи во встроенный USB (`CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG`,
в Arduino IDE — «USB CDC On Boot: Enabled») не получится: на ESP32-S3 USB-OTG (TinyUSB,
GPIO19/20) и USB-Serial-JTAG используют одни и те же выводы, и после инициализации
TinyUSB порт пропадает. Поэтому в рабочей (HID) сборке USB-Serial/JTAG и отключён; если
логи нужны по USB без адаптера — собирайте вариант без HID (следующий подраздел).

### Вариант без HID: логи прямо по USB (без адаптера)

Если USB-UART адаптера нет, можно собрать диагностическую прошивку **без HID**: тогда
USB-OTG не занимается, а консоль ESP-IDF переключается на встроенный USB-Serial/JTAG —
логи и команды идут по тому же кабелю, которым плата питается. Символы на ПК при этом
не печатаются, нажатия только пишутся в лог (проверка ESP-NOW и реестра).

Настройки собраны в `receiver/sdkconfig.serial` (применяется поверх `sdkconfig.defaults`):

| Настройка | Значение | Что даёт |
|---|---|---|
| `CONFIG_RECEIVER_ENABLE_HID` | `n` | TinyUSB не устанавливается, `hid_keyboard.c` не компилируется |
| `CONFIG_ESP_CONSOLE_UART_DEFAULT` | `n` | UART0 перестаёт быть основной консолью |
| `CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG` | `y` | логи в встроенный USB (GPIO19/20) |
| `CONFIG_ESP_CONSOLE_SECONDARY_NONE` | `y` | вторичной консоли нет |
| `CONFIG_COMPILER_OPTIMIZATION_ASSERTIONS_DISABLE` | `y` | обход дефекта SRAM этой платы |
| `CONFIG_RECEIVER_RESERVE_FAULTY_SRAM_PAGE` | `y` | то же (см. выше) |

```powershell
cd receiver
idf.py -B build_serial -D SDKCONFIG="build_serial/sdkconfig" `
       -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.serial" build

# прошивать по-прежнему только ROM-загрузчиком:
python -m esptool --chip esp32s3 -p COM13 --no-stub --before default_reset `
    write_flash --flash_mode dio --flash_freq 80m --flash_size 4MB `
    0x0 build_serial\bootloader\bootloader.bin `
    0x8000 build_serial\partition_table\partition-table.bin `
    0x10000 build_serial\receiver.bin
```

После прошивки **снять и снова подать питание** (сброс через USB-Serial-JTAG защёлкивает
режим загрузки, см. предыдущий подраздел). В диспетчере устройств появится
`USB JTAG/serial debug unit` (VID 303A, PID 1001) — это и есть COM-порт с логами:

```powershell
cd C:\project\esp_butt
.\tools\serial-log.ps1 -Port COM13        # без IDF-окружения, скорость для CDC не важна
# или
cd receiver; idf.py -p COM13 monitor --no-reset    # выход Ctrl+]
```

Ожидаемый лог (HID выключен):

```
==== ESP Button Receiver (ESP32-S3) ====
ESP-NOW ready, channel 6, receiver STA MAC 90:DA:72:4A:17:4C
--- status ---
USB HID      : disabled (diagnostic build, console-only)
Console commands (UART0 or USB-Serial/JTAG, 115200 8N1):
ready (no HID): press a button, the press is only logged
press: node 90:DA:72:4A:17:4C -> key 'q' (HID disabled, log only)
```

Особенности режима:

- консоль работает только пока подключён хост: если порт не открыт, вывод в
  USB-Serial/JTAG отбрасывается (драйвер IDF пишет с коротким таймаутом и не блокирует
  задачи), поэтому строки старта видно лишь при подключённом мониторе — подключайте
  его до подачи питания;
- команды `LIST` / `STATUS` / `RESET` / `HELP` работают так же, как на UART0;
- вернуться к рабочему режиму — собрать обычный `build` / `build_diag`, не подключая
  `sdkconfig.serial` (опция `CONFIG_RECEIVER_ENABLE_HID` по умолчанию `y`).

### Быстрый просмотр логов UART0 через USB-UART адаптер

Нужен адаптер **с уровнями 3.3 В** (CP2102 / CH340 / FT232). Плата при этом питается
по своему USB (порт HID), `3V3` адаптера не подключается:

| Адаптер | ESP32-S3 SuperMini |
|---|---|
| GND | GND |
| RXD | TX = **GPIO43** |
| TXD (только для команд `LIST`/`STATUS`/`RESET`) | RX = **GPIO44** |
| 3V3 | не подключать (питание уже по USB) |

Имя порта: диспетчер устройств → «Порты (COM и LPT)», у адаптера будет
`Silicon Labs CP210x ... (COM9)` или `USB-SERIAL CH340 (COM9)`. Список портов в PowerShell:
`[System.IO.Ports.SerialPort]::GetPortNames()`.

```powershell
cd C:\project\esp_butt
.\tools\serial-log.ps1 -Port COM9                     # логи с метками времени
.\tools\serial-log.ps1 -Port COM9 -Send STATUS        # + отправить команду после открытия
.\tools\serial-log.ps1 -Port COM9 -LogFile uart.log   # писать в файл
```

Скрипт не дёргает DTR/RTS, поэтому плату не перезагружает — чтобы увидеть строки старта,
передёрните USB-кабель. Через ESP-IDF то же самое: `idf.py -p COM9 monitor` (выход Ctrl+]),
но для скрипта IDF-окружение не нужно.

Что должно быть в логе при старте и нажатии:

```
==== ESP Button Receiver (ESP32-S3) ====
ESP-NOW ready, channel 6, receiver STA MAC 90:DA:72:4A:17:4C
USB HID keyboard installed
PRESS from 90:DA:72:4A:17:4C seq=7 battery=... mV rssi=-42 dBm
key 0x14 sent: packet->HID 41.8 ms          # 0x14 = HID_KEY_Q
```

Если лог пустой: проверить GND, поменять местами TX/RX, убедиться, что джампер адаптера
стоит на 3.3 В, и что плата не осталась в режиме загрузки (`waiting for download` —
нужно снять и снова подать питание).

Без адаптера можно смотреть логи **кнопки**: у C3 в `sdkconfig` включена вторичная консоль
`CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG=y`, поэтому `idf.py -p COMx monitor` на её
USB-порту показывает `stable press confirmed`, `TX seq=...`, `TX OK` или
`no stable press, back to deep sleep`.

