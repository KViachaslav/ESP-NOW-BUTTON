/**
 * @file main.c
 * @brief Button Node (ESP32-C3): пробуждение по кнопке -> ESP-NOW пакет -> deep sleep.
 *
 * Сценарий одного нажатия:
 *   1. Кнопка на GPIO0 замыкает пин на GND -> глубокий сон прерывается.
 *   2. Антидребезг 25 мс + контроль стабильного уровня (если отпущена - сразу спать).
 *   3. Чтение батареи (ADC1), инкремент seq в RTC-памяти.
 *   4. Отправка ESP-NOW пакета на фиксированный MAC Receiver (до 3 попыток).
 *   5. Light sleep на CONFIG_BUTTON_NODE_LIGHT_SLEEP_MS (по умолчанию 10 минут):
 *      следующие нажатия в этом окне просыпают узел БЕЗ перезагрузки и
 *      отправляются без ROM-загрузчика/старта приложения. Каждое нажатие
 *      перезапускает окно.
 *   6. По истечении окна - deep sleep; watchdog 500 мс страхует от "зависания"
 *      в бодрствовании (на время light sleep он снимается).
 *
 * Сон всегда взводится по НИЗКОМУ уровню кнопки (нажатие). Пробуждение по
 * ВЫСОКОМУ уровню (отпускание) не используется: ESP-IDF в этом режиме сам
 * включает на пине pull-down, и кнопка "пин -> GND" не даёт высокого уровня.
 * Удержание обрабатывается ожиданием отпускания и таймерным опросом
 * (см. prepare_wakeup_before_sleep).
 */

#include <string.h>

#include "button.h"
#include "button_packet.h"
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED
#include "driver/usb_serial_jtag.h"
#endif
#include "esp_check.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "espnow_tx.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "power.h"

static const char *TAG = "button_node";

/**
 * @brief Момент старта приложения, мкс с последнего сброса.
 *
 * Используется в отчёте «total awake» в логе нажатия; выставляется в app_main.
 */
static int64_t s_boot_us;

/**
 * @brief Дождаться отпускания кнопки и взвести пробуждение по нажатию.
 *
 * Раньше при удержании узел засыпал с пробуждением по ВЫСОКОМУ уровню
 * («проснуться на отпускании»). На ESP32-C3 так делать нельзя: в
 * esp_deep_sleep_start() IDF для режима HIGH отключает pull-up и включает
 * pull-down на пине (gpio_deep_sleep_wakeup_prepare() в sleep_modes.c), а
 * кнопка «пин -> GND» удерживает пин в LOW - отпускание высокого уровня не
 * даёт. Узел засыпал навсегда: после первого длинного нажатия кнопка
 * «умирала». Теперь:
 *   1. пока кнопку держат - ждём отпускания в текущей загрузке
 *      (CONFIG_BUTTON_NODE_HOLD_WAIT_MS);
 *   2. не отпустили - сон только по таймеру (CONFIG_BUTTON_NODE_HOLD_POLL_MS):
 *      очередная загрузка проверит пин, пакет не отправит и снова заснёт;
 *   3. после отпускания всегда взводится обычное пробуждение по нажатию.
 */
static void prepare_wakeup_before_sleep(void)
{
    /* Сначала безопасный режим: если сработает watchdog бодрствования, узел
     * уснёт с таймерным пробуждением, а не по GPIO удержанной кнопки (иначе
     * получился бы цикл перезагрузок и повторные пакеты). */
    power_prepare_hold_poll_wakeup(CONFIG_BUTTON_NODE_HOLD_POLL_MS);
    power_arm_watchdog(CONFIG_BUTTON_NODE_HOLD_WAIT_MS + 1000);

    if (button_is_pressed()) {
        ESP_LOGW(TAG, "button is still held: waiting up to %d ms for release",
                 (int)CONFIG_BUTTON_NODE_HOLD_WAIT_MS);

        const int64_t start_us = esp_timer_get_time();
        while (button_is_pressed() &&
               (esp_timer_get_time() - start_us) / 1000 < CONFIG_BUTTON_NODE_HOLD_WAIT_MS) {
            vTaskDelay(pdMS_TO_TICKS(CONFIG_BUTTON_NODE_RELEASE_POLL_MS));
        }
    }

    if (button_is_pressed()) {
        ESP_LOGW(TAG,
                 "button is still held: timer-only sleep, poll every %d ms "
                 "(same press, no repeat packet)",
                 (int)CONFIG_BUTTON_NODE_HOLD_POLL_MS);
        power_prepare_hold_poll_wakeup(CONFIG_BUTTON_NODE_HOLD_POLL_MS);
    } else {
        ESP_LOGI(TAG, "button released: wakeup armed for next press");
        power_prepare_press_wakeup();
    }
}

#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED
/**
 * @brief Подождать, пока хост откроет USB-Serial/JTAG порт (диагностика).
 *
 * В deep sleep USB-периферия ESP32-C3 выключена, поэтому при штатном
 * пробуждении (~200 мс) Windows не успевает увидеть порт и логи теряются.
 * В диагностическом режиме узел ждёт подключения хоста, но не дольше
 * CONFIG_BUTTON_NODE_USB_LOG_WAIT_MS (0 - не ждать вовсе).
 */
static void wait_usb_host(void)
{
#if CONFIG_BUTTON_NODE_USB_LOG_WAIT_MS > 0
    const int64_t start_us = esp_timer_get_time();

    while (!usb_serial_jtag_is_connected()) {
        const int64_t waited_ms = (esp_timer_get_time() - start_us) / 1000;
        if (waited_ms >= CONFIG_BUTTON_NODE_USB_LOG_WAIT_MS) {
            ESP_LOGW(TAG, "no USB host in %d ms, continue without USB log", (int)waited_ms);
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    ESP_LOGI(TAG, "USB host connected after %lld ms",
             (long long)((esp_timer_get_time() - start_us) / 1000));
#endif
}

/**
 * @brief Продлить бодрствование после отправки, чтобы хост вычитал USB-лог.
 *
 * Печатает heartbeat каждые 500 мс (CONFIG_BUTTON_NODE_USB_LOG_HOLD_MS, 0 - выкл).
 */
static void hold_awake_for_usb(void)
{
#if CONFIG_BUTTON_NODE_USB_LOG_HOLD_MS > 0
    for (uint32_t waited = 0; waited < CONFIG_BUTTON_NODE_USB_LOG_HOLD_MS; waited += 500) {
        ESP_LOGI(TAG, "USB log hold: %u/%u ms, host %s", (unsigned)waited,
                 (unsigned)CONFIG_BUTTON_NODE_USB_LOG_HOLD_MS,
                 usb_serial_jtag_is_connected() ? "connected" : "absent");
        vTaskDelay(pdMS_TO_TICKS(500));
    }
#endif
}
#else
static void wait_usb_host(void) {}
static void hold_awake_for_usb(void) {}
#endif

/* ------------------------------------------------------------------------- */
/* Проверка нажатия параллельно с подъёмом Wi-Fi (production)                */
/* ------------------------------------------------------------------------- */

#if !CONFIG_BUTTON_NODE_UART_ONLY && !CONFIG_BUTTON_NODE_NO_SLEEP
/** Результат фоновой проверки кнопки: 0 - идёт, 1 - нажата, 2 - не нажата. */
static volatile int s_button_probe;

/**
 * @brief Задача проверки кнопки: антидребезг и контроль стабильного уровня.
 */
static void button_probe_task(void *arg)
{
    (void)arg;
    s_button_probe = button_wait_stable_press(CONFIG_BUTTON_NODE_DEBOUNCE_MS) ? 1 : 2;
    vTaskDelete(NULL);
}

/**
 * @brief Запустить проверку кнопки в отдельной задаче.
 *
 * Антидребезг занимает CONFIG_BUTTON_NODE_DEBOUNCE_MS + 5 x 2 мс, а подъём
 * Wi-Fi/ESP-NOW - около 150 мс. Пока проверка идёт в фоне, узел уже поднимает
 * радио, поэтому эти ~35 мс больше не добавляются к задержке «нажатие -> символ».
 */
static void button_probe_start(void)
{
    s_button_probe = 0;
    if (xTaskCreate(button_probe_task, "btn_probe", 3072, NULL, 5, NULL) != pdPASS) {
        /* Не хватило памяти на задачу - проверяем кнопку в текущей задаче. */
        ESP_LOGW(TAG, "btn_probe task not created, checking the button in place");
        s_button_probe = button_wait_stable_press(CONFIG_BUTTON_NODE_DEBOUNCE_MS) ? 1 : 2;
    }
}

/**
 * @brief Дождаться результата фоновой проверки (обычно он уже готов).
 */
static bool button_probe_pressed(void)
{
    const int64_t start_us = esp_timer_get_time();
    const int64_t limit_ms = CONFIG_BUTTON_NODE_DEBOUNCE_MS + 100;

    while (s_button_probe == 0 && (esp_timer_get_time() - start_us) / 1000 < limit_ms) {
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    return s_button_probe == 1;
}

#if CONFIG_BUTTON_NODE_LIGHT_SLEEP_MS > 0
/**
 * @brief Дождаться отпускания кнопки, но не дольше @p timeout_ms.
 *
 * @return true - кнопку так и держат; false - отпущена (или не была нажата).
 */
static bool wait_button_release(uint32_t timeout_ms)
{
    if (!button_is_pressed()) {
        return false;
    }

    const int64_t start_us = esp_timer_get_time();
    while (button_is_pressed()) {
        if ((esp_timer_get_time() - start_us) / 1000 >= (int64_t)timeout_ms) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(CONFIG_BUTTON_NODE_RELEASE_POLL_MS));
    }
    return false;
}

/**
 * @brief Отправить нажатие, обнаруженное уже в light sleep.
 *
 * Перед сном радио гасится (требование ESP-IDF), поэтому каждая отправка в
 * сессии заново поднимает Wi-Fi/ESP-NOW (~150 мс). Зато ROM-загрузчик и старт
 * приложения не выполняются: именно это и экономит основное время.
 */
static void light_sleep_press(void)
{
    /* Проверка кнопки (антидребезг 25 мс + 5 выборок) идёт в фоне параллельно с
     * подъёмом радио - как и при первом нажатии после deep sleep: это ~40 мс
     * разницы в задержке «нажатие -> символ». */
    button_probe_start();

    esp_err_t err = espnow_tx_init();
    const bool press = button_probe_pressed();

    if (err != ESP_OK) {
        /* Не смогли поднять радио - пакет не уйдёт; узел продолжит сессию,
         * а watchdog бодрствования (взведён вызывающим кодом) не даст
         * застрять, если что-то зависнет. */
        ESP_LOGE(TAG, "ESP-NOW init in light sleep failed: %s", esp_err_to_name(err));
        return;
    }

    if (!press) {
        /* Проснулись по помехе: пакет не отправляем, на следующей итерации
         * радио будет погашено перед свет-сном. */
        ESP_LOGI(TAG, "light-sleep wake without stable press (noise), no packet");
        return;
    }

    const uint16_t battery_mv = power_battery_mv();
    const uint16_t seq = power_next_seq();

    button_packet_t packet = {0};
    ESP_ERROR_CHECK(esp_read_mac(packet.device_id, ESP_MAC_WIFI_STA));
    packet.event = (uint8_t)BUTTON_EVENT_PRESS;
    packet.seq = seq;
    packet.battery_mv = battery_mv;
    button_packet_seal(&packet);

    err = espnow_tx_send(&packet, CONFIG_BUTTON_NODE_SEND_TIMEOUT_MS);

    ESP_LOGI(TAG,
             "light-sleep press seq=%u battery=%u mV -> TX %s after %d attempt(s), "
             "press_age=%u ms",
             (unsigned)packet.seq, (unsigned)packet.battery_mv,
             err == ESP_OK ? "OK" : "FAILED", espnow_tx_last_attempts(),
             (unsigned)espnow_tx_press_age_ms());

    /* Диагностика: дать хосту вычитать лог из USB (0 - сразу к сну). */
    hold_awake_for_usb();
}

/**
 * @brief Остаться в light sleep на CONFIG_BUTTON_NODE_LIGHT_SLEEP_MS после нажатия.
 *
 * Смысл: следующие нажатия в этом окне обрабатываются БЕЗ перезагрузки —
 * ROM-загрузчик и старт приложения (~150–250 мс) не выполняются, состояние
 * (seq в RTC-памяти, калибровка ADC, esp_timer) сохраняется, а время нажатия
 * (press_age_ms) отсчитывается от реального пробуждения, а не от старта
 * прошивки. Каждое нажатие перезапускает окно (тайм-аут по последнему);
 * по истечении окна узел уходит в deep sleep как раньше.
 *
 * Сон взводится на НИЗКИЙ уровень GPIO кнопки, поэтому в момент засыпания
 * кнопку нельзя держать — ждём отпускания (как prepare_wakeup_before_sleep).
 *
 * Функция не возвращается.
 */
static void light_sleep_session(void) __attribute__((noreturn));

static void light_sleep_session(void)
{
    const int64_t window_us = (int64_t)CONFIG_BUTTON_NODE_LIGHT_SLEEP_MS * 1000;
    int64_t deadline_us = esp_timer_get_time() + window_us;

    /* Watchdog бодрствования здесь не нужен: сессия длится минуты, а esp_timer
     * «догоняет» время, пока ядро спало, поэтому таймер выстрелил бы сразу
     * после пробуждения. Взводим его только на время отправки пакета. */
    power_disarm_watchdog();

#if CONFIG_BUTTON_NODE_LIGHT_SLEEP_MS >= 1000
    ESP_LOGI(TAG, "light sleep session: %d s (next press wakes without reboot)",
             (int)(CONFIG_BUTTON_NODE_LIGHT_SLEEP_MS / 1000));
#else
    ESP_LOGI(TAG, "light sleep session: %d ms (next press wakes without reboot)",
             (int)CONFIG_BUTTON_NODE_LIGHT_SLEEP_MS);
#endif

    /* true - кнопку держат (после отправки или после служебного пробуждения):
     * будить по низкому уровню нельзя, спим по таймеру порциями. */
    bool held = false;

    for (;;) {
        /* Перед light sleep радио нужно погасить (esp_wifi_stop), поэтому
         * каждая отправка в сессии поднимает Wi-Fi/ESP-NOW заново. */
        espnow_tx_deinit();
        power_disarm_watchdog();

        if (!held) {
            /* Отпускание ждём не дольше HOLD_WAIT_MS, как при засыпании
             * после первого нажатия. */
            held = wait_button_release(CONFIG_BUTTON_NODE_HOLD_WAIT_MS);
        } else if (!button_is_pressed()) {
            held = false;
            ESP_LOGI(TAG, "button released, wakeup armed for press again");
        }

        const int64_t now_us = esp_timer_get_time();
        if (now_us >= deadline_us) {
            break;
        }

        const int64_t remaining_ms = (deadline_us - now_us) / 1000;
        uint32_t sleep_ms = (remaining_ms > 0) ? (uint32_t)remaining_ms : 1u;

        if (held) {
            /* Кнопку держат: пакет уже отправлен, новых не шлём; просыпаемся
             * по таймеру и проверяем отпускание. */
            if (sleep_ms > (uint32_t)CONFIG_BUTTON_NODE_HOLD_POLL_MS) {
                sleep_ms = (uint32_t)CONFIG_BUTTON_NODE_HOLD_POLL_MS;
            }
            ESP_LOGD(TAG, "light sleep %u ms (button held, no packet)", (unsigned)sleep_ms);
            if (power_light_sleep_ms(sleep_ms, false) != ESP_OK) {
                ESP_LOGW(TAG, "light sleep failed, falling back to deep sleep");
                break;
            }
            continue;
        }

        ESP_LOGD(TAG, "light sleep up to %u ms (wake on press)", (unsigned)sleep_ms);
        if (power_light_sleep_ms(sleep_ms, true) != ESP_OK) {
            ESP_LOGW(TAG, "light sleep failed, falling back to deep sleep");
            break;
        }

        if (!button_is_pressed()) {
            continue; /* по таймеру: либо сессия кончилась, либо порция опроса */
        }

        /* Низкий уровень на GPIO после light sleep — это нажатие. Момент
         * пробуждения и есть момент нажатия (задержка GPIO-пробуждения ~1 мс),
         * поэтому press_age_ms получается точным — приёмнику это и нужно. */
        const int64_t press_us = esp_timer_get_time();

        espnow_tx_set_press_reference(press_us);
        power_arm_watchdog(CONFIG_BUTTON_NODE_AWAKE_WATCHDOG_MS);
        light_sleep_press();

        /* Окно отсчитывается от последнего нажатия. */
        deadline_us = esp_timer_get_time() + window_us;
    }

#if CONFIG_BUTTON_NODE_LIGHT_SLEEP_MS >= 1000
    ESP_LOGI(TAG, "light sleep session over (%d s), deep sleep",
             (int)(CONFIG_BUTTON_NODE_LIGHT_SLEEP_MS / 1000));
#else
    ESP_LOGI(TAG, "light sleep session over (%d ms), deep sleep",
             (int)CONFIG_BUTTON_NODE_LIGHT_SLEEP_MS);
#endif
    espnow_tx_deinit();
    prepare_wakeup_before_sleep();
    power_deep_sleep();
}
#endif /* CONFIG_BUTTON_NODE_LIGHT_SLEEP_MS > 0 */

/**
 * @brief Нажатие -> ESP-NOW пакет -> deep sleep. Функция не возвращается.
 *
 * Порядок работ выбран по критерию «нажатие -> символ»: проверка кнопки и
 * чтение батареи идут параллельно с подъёмом радио, поэтому пакет уходит
 * примерно на 35 мс раньше, чем при последовательном варианте.
 *
 * @param armed_for_press прошлый сон был взведён на нажатие (см. ACCEPT_SHORT_PRESS)
 * @param by_gpio         причина текущего пробуждения - GPIO (низкий уровень)
 */
static void press_and_sleep(bool armed_for_press, bool by_gpio)
{
    /* 1. Кнопка проверяется в фоне, батарея и seq читаются здесь же. */
    button_probe_start();
    const uint16_t battery_mv = power_battery_mv();
    const uint16_t seq = power_next_seq();

    /* 2. Радио поднимается, пока идёт антидребезг. */
    esp_err_t err = espnow_tx_init();
    bool press = button_probe_pressed();

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ESP-NOW init failed: %s", esp_err_to_name(err));
        prepare_wakeup_before_sleep();
        power_deep_sleep();
    }

#if CONFIG_BUTTON_NODE_ACCEPT_SHORT_PRESS
    /* Нажатие 0.1-0.2 с заканчивается раньше, чем грузится прошивка (~250 мс):
     * кнопка уже отпущена, но пробуждение по НИЗКОМУ уровню GPIO - это и есть
     * факт нажатия. Служебные пробуждения (опрос удержания, страховочный
     * таймер) обработаны выше и сюда не попадают. */
    if (!press && armed_for_press && by_gpio) {
        ESP_LOGW(TAG, "short press: button released during boot, sending anyway");
        press = true;
    }
#endif

    if (!press) {
        ESP_LOGI(TAG, "no stable press, back to deep sleep");
        espnow_tx_deinit();
        prepare_wakeup_before_sleep();
        power_deep_sleep();
    }

    /* Диагностика: без хоста на USB печатать некуда - ждём подключения (0 - не ждать). */
    wait_usb_host();

    button_packet_t packet = {0};
    ESP_ERROR_CHECK(esp_read_mac(packet.device_id, ESP_MAC_WIFI_STA));
    packet.event = (uint8_t)BUTTON_EVENT_PRESS;
    packet.seq = seq;
    packet.battery_mv = battery_mv;
    button_packet_seal(&packet);

    ESP_LOGI(TAG, "TX seq=%u battery=%u mV device=" MACSTR,
             (unsigned)packet.seq, (unsigned)packet.battery_mv, MAC2STR(packet.device_id));

    /* Повторы (до CONFIG_BUTTON_NODE_SEND_ATTEMPTS) делает espnow_tx_send():
     * после deep sleep радио «холодное», одиночный кадр иногда теряется. */
    err = espnow_tx_send(&packet, CONFIG_BUTTON_NODE_SEND_TIMEOUT_MS);

    ESP_LOGI(TAG, "TX %s after %d attempt(s), total awake %.1f ms",
             err == ESP_OK ? "OK" : "FAILED", espnow_tx_last_attempts(),
             (double)(esp_timer_get_time() - s_boot_us) / 1000.0);

    /* Диагностика: подержать бодрствование, чтобы хост успел вычитать лог из USB. */
    hold_awake_for_usb();

#if CONFIG_BUTTON_NODE_LIGHT_SLEEP_MS > 0
    /* 4. Не засыпаем сразу: остаёмся в light sleep на
     *    CONFIG_BUTTON_NODE_LIGHT_SLEEP_MS, чтобы следующие нажатия в этом
     *    окне отправлялись без перезагрузки. По истечении окна функция сама
     *    гасит радио и уходит в deep sleep (не возвращается). */
    light_sleep_session();
#else
    /* 4. Гасим радио и уходим в сон. */
    espnow_tx_deinit();
    prepare_wakeup_before_sleep();
    power_deep_sleep();
#endif
}
#endif /* !CONFIG_BUTTON_NODE_UART_ONLY && !CONFIG_BUTTON_NODE_NO_SLEEP */

#if (CONFIG_BUTTON_NODE_UART_ONLY && CONFIG_BUTTON_NODE_UART_ONLY_KEEP_AWAKE) || \
    CONFIG_BUTTON_NODE_NO_SLEEP
/** Период heartbeat-строки в режимах без сна (мкс). */
#define HEARTBEAT_PERIOD_US (2000 * 1000)
#endif

#if CONFIG_BUTTON_NODE_UART_ONLY && CONFIG_BUTTON_NODE_UART_ONLY_KEEP_AWAKE
/**
 * @brief Диагностика без сна: печатать каждое подтверждённое нажатие в UART/USB.
 *
 * Узел не уходит в deep sleep, поэтому порт USB-Serial/JTAG не пропадает и
 * нажатия можно проверять в любой момент. Wi-Fi/ESP-NOW не используются.
 */
static void uart_press_loop(void)
{
    uint8_t mac[BUTTON_MAC_LEN] = {0};
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_STA));

    ESP_LOGI(TAG, "UART-only keep-awake: press the button, each press is logged (device=" MACSTR ")",
             MAC2STR(mac));
    ESP_LOGI(TAG, "GPIO%d level now: %d (0 = pressed, 1 = released)",
             (int)CONFIG_BUTTON_NODE_BUTTON_GPIO, button_is_pressed() ? 0 : 1);

    uint32_t presses = 0;
    int64_t next_alive_us = esp_timer_get_time() + HEARTBEAT_PERIOD_US;

    for (;;) {
        if (button_wait_stable_press(CONFIG_BUTTON_NODE_DEBOUNCE_MS)) {
            presses++;
            const uint16_t seq = power_next_seq();
            const uint16_t battery_mv = power_battery_mv();

            ESP_LOGI(TAG, "UART_PRESS seq=%u battery=%u mV device=" MACSTR " press #%lu",
                     (unsigned)seq, (unsigned)battery_mv, MAC2STR(mac), (unsigned long)presses);

            /* Ждём отпускания: одно нажатие - одна строка в логе. */
            while (button_is_pressed()) {
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            ESP_LOGI(TAG, "release detected, ready for next press");
            next_alive_us = esp_timer_get_time() + HEARTBEAT_PERIOD_US;
        } else {
            vTaskDelay(pdMS_TO_TICKS(10));
        }

        /* Heartbeat: видно, что узел жив и какой уровень на пине прямо сейчас. */
        if (esp_timer_get_time() >= next_alive_us) {
            ESP_LOGI(TAG, "alive: GPIO%d level=%d (0 = pressed), presses=%lu",
                     (int)CONFIG_BUTTON_NODE_BUTTON_GPIO, button_is_pressed() ? 0 : 1,
                     (unsigned long)presses);
            next_alive_us = esp_timer_get_time() + HEARTBEAT_PERIOD_US;
        }
    }
}
#endif

#if CONFIG_BUTTON_NODE_NO_SLEEP
/**
 * @brief Диагностика без сна: каждое реальное нажатие -> ESP-NOW пакет.
 *
 * Узел не уходит в deep sleep: Wi-Fi/ESP-NOW подняты постоянно, watchdog
 * бодрствования не взводится, порт USB-Serial/JTAG доступен всё время.
 * Поэтому каждая отправка видна в логе: "ESP_NOW_PRESS seq=... -> TX OK".
 * Одно нажатие - один пакет: после отправки узел ждёт отпускания кнопки,
 * затем печатает heartbeat каждые 2 с (видно, что узел жив).
 *
 * Функция не возвращается. Если ESP-NOW не поднимается (например, MAC
 * получателя не задан), узел остаётся бодрым и повторяет попытку раз в 5 с -
 * deep sleep в этом режиме запрещён по определению.
 */
static void espnow_press_loop(void)
{
    uint8_t mac[BUTTON_MAC_LEN] = {0};
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_STA));

    esp_err_t err = espnow_tx_init();
    while (err != ESP_OK) {
        ESP_LOGE(TAG, "ESP-NOW init failed: %s, retry in 5000 ms (deep sleep disabled)",
                 esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(5000));
        err = espnow_tx_init();
    }

    ESP_LOGI(TAG, "NO-SLEEP: real presses -> ESP-NOW, device=" MACSTR ", battery=%u mV",
             MAC2STR(mac), (unsigned)power_battery_mv());
    ESP_LOGI(TAG, "GPIO%d level now: %d (0 = pressed, 1 = released), deep sleep disabled",
             (int)CONFIG_BUTTON_NODE_BUTTON_GPIO, button_is_pressed() ? 0 : 1);

    uint32_t presses = 0;
    uint32_t tx_ok = 0;
    uint32_t tx_fail = 0;
    int64_t next_alive_us = esp_timer_get_time() + HEARTBEAT_PERIOD_US;

    for (;;) {
        if (button_wait_stable_press(CONFIG_BUTTON_NODE_DEBOUNCE_MS)) {
            presses++;

            /* Узел не спит, поэтому press_age_ms надо отсчитывать от момента
             * обнаружения нажатия, а не от старта прошивки. */
            espnow_tx_set_press_reference(esp_timer_get_time());

            button_packet_t packet = {0};
            memcpy(packet.device_id, mac, sizeof(packet.device_id));
            packet.event = (uint8_t)BUTTON_EVENT_PRESS;
            packet.seq = power_next_seq();
            packet.battery_mv = power_battery_mv();
            button_packet_seal(&packet);

            err = espnow_tx_send(&packet, CONFIG_BUTTON_NODE_SEND_TIMEOUT_MS);
            if (err != ESP_OK) {
                vTaskDelay(pdMS_TO_TICKS(CONFIG_BUTTON_NODE_SEND_RETRY_DELAY_MS));
                err = espnow_tx_send(&packet, CONFIG_BUTTON_NODE_SEND_TIMEOUT_MS);
            }

            if (err == ESP_OK) {
                tx_ok++;
            } else {
                tx_fail++;
            }

            ESP_LOGI(TAG, "ESP_NOW_PRESS seq=%u battery=%u mV device=" MACSTR " press #%lu -> %s",
                     (unsigned)packet.seq, (unsigned)packet.battery_mv, MAC2STR(packet.device_id),
                     (unsigned long)presses, err == ESP_OK ? "TX OK" : esp_err_to_name(err));

            /* Ждём отпускания: одно нажатие - один пакет. */
            while (button_is_pressed()) {
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            ESP_LOGI(TAG, "release detected, ready for next press");
            next_alive_us = esp_timer_get_time() + HEARTBEAT_PERIOD_US;
        } else {
            vTaskDelay(pdMS_TO_TICKS(10));
        }

        if (esp_timer_get_time() >= next_alive_us) {
            ESP_LOGI(TAG, "alive: GPIO%d level=%d (0 = pressed), presses=%lu tx_ok=%lu tx_fail=%lu",
                     (int)CONFIG_BUTTON_NODE_BUTTON_GPIO, button_is_pressed() ? 0 : 1,
                     (unsigned long)presses, (unsigned long)tx_ok, (unsigned long)tx_fail);
            next_alive_us = esp_timer_get_time() + HEARTBEAT_PERIOD_US;
        }
    }
}
#endif

#if CONFIG_BUTTON_NODE_TEST_SPAM
/**
 * @brief Тестовый режим: бесконечно отправлять фальшивые нажатия.
 *
 * Кнопка не опрашивается, deep sleep не используется, seq берётся из того же
 * RTC-счётчика, что и в обычном режиме (значит приёмник видит каждое нажатие
 * как новое). Функция не возвращается, пока ESP-NOW не поднимется.
 */
static void test_spam_loop(void)
{
    const uint16_t battery_mv = power_battery_mv();

    uint8_t mac[BUTTON_MAC_LEN] = {0};
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_STA));

    esp_err_t err = espnow_tx_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ESP-NOW init failed: %s, spam stopped", esp_err_to_name(err));
        return;
    }

    ESP_LOGI(TAG, "TEST SPAM: fake PRESS every %u ms, device=" MACSTR ", battery=%u mV",
             (unsigned)CONFIG_BUTTON_NODE_TEST_SPAM_PERIOD_MS, MAC2STR(mac),
             (unsigned)battery_mv);

    uint32_t count = 0;
    while (true) {
        espnow_tx_set_press_reference(esp_timer_get_time());

        button_packet_t packet = {0};
        memcpy(packet.device_id, mac, sizeof(packet.device_id));
        packet.event = (uint8_t)BUTTON_EVENT_PRESS;
        packet.seq = power_next_seq();
        packet.battery_mv = battery_mv;
        button_packet_seal(&packet);

        err = espnow_tx_send(&packet, CONFIG_BUTTON_NODE_SEND_TIMEOUT_MS);
        count++;
        ESP_LOGI(TAG, "SPAM #%lu seq=%u -> %s", (unsigned long)count, (unsigned)packet.seq,
                 err == ESP_OK ? "TX OK" : esp_err_to_name(err));

        vTaskDelay(pdMS_TO_TICKS(CONFIG_BUTTON_NODE_TEST_SPAM_PERIOD_MS));
    }
}
#endif

#if CONFIG_BUTTON_NODE_TEST_COLD_TX
/**
 * @brief Тест «холодного» радио: init -> send -> deinit в цикле.
 *
 * Воспроизводит ровно ту ситуацию, что и нажатие после deep sleep: Wi-Fi/ESP-NOW
 * поднимаются с нуля, канал переключается, PHY калибруется - и сразу уходит
 * пакет. Кнопка не нужна, узел не спит, поэтому по логам узла и приёмника
 * можно посчитать потери (TX OK в логе узла, PRESS в логе Receiver).
 * Функция не возвращается.
 */
static void test_cold_tx_loop(void)
{
    uint8_t mac[BUTTON_MAC_LEN] = {0};
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_STA));

    ESP_LOGI(TAG,
             "COLD_TX: radio re-init before every fake press, device=" MACSTR
             ", period=%u ms, attempts=%u, settle=%u ms",
             MAC2STR(mac), (unsigned)CONFIG_BUTTON_NODE_TEST_COLD_TX_PERIOD_MS,
             (unsigned)CONFIG_BUTTON_NODE_SEND_ATTEMPTS,
             (unsigned)CONFIG_BUTTON_NODE_TX_SETTLE_MS);

    uint32_t count = 0;
    uint32_t ok = 0;
    uint32_t fail = 0;

    for (;;) {
        count++;

        const int64_t t0_us = esp_timer_get_time();
        /* Фальшивое «нажатие» - прямо сейчас: опорная точка для press_age_ms. */
        espnow_tx_set_press_reference(t0_us);
        esp_err_t err = espnow_tx_init();
        const int64_t init_ms = (esp_timer_get_time() - t0_us) / 1000;

        if (err == ESP_OK) {
            button_packet_t packet = {0};
            memcpy(packet.device_id, mac, sizeof(packet.device_id));
            packet.event = (uint8_t)BUTTON_EVENT_PRESS;
            packet.seq = power_next_seq();
            packet.battery_mv = power_battery_mv();
            button_packet_seal(&packet);

            err = espnow_tx_send(&packet, CONFIG_BUTTON_NODE_SEND_TIMEOUT_MS);
            const int attempts = espnow_tx_last_attempts();
            const int64_t first_ms = (esp_timer_get_time() - t0_us) / 1000;

            if (err == ESP_OK) {
                ok++;
            } else {
                fail++;
            }

            ESP_LOGI(TAG,
                     "COLD_TX #%lu seq=%u init=%lld ms first_send=%lld ms attempts=%d -> %s "
                     "(ok=%lu fail=%lu)",
                     (unsigned long)count, (unsigned)packet.seq, (long long)init_ms,
                     (long long)first_ms, attempts,
                     err == ESP_OK ? "TX OK" : esp_err_to_name(err), (unsigned long)ok,
                     (unsigned long)fail);

            /* Диагностика: если «холодный» кадр не дошёл, повторяем на том же
             * (уже поднятом) радио - так видно, сколько времени нужно PHY. */
            int late_ok = -1;
            for (int late = 1; late <= 5 && err != ESP_OK; late++) {
                vTaskDelay(pdMS_TO_TICKS(200));

                esp_err_t late_err = espnow_tx_send(&packet, CONFIG_BUTTON_NODE_SEND_TIMEOUT_MS);
                if (late_err == ESP_OK) {
                    late_ok = late;
                    ESP_LOGW(TAG, "COLD_TX #%lu late send OK at +%lld ms (try %d)",
                             (unsigned long)count, (long long)((esp_timer_get_time() - t0_us) / 1000),
                             late);
                    break;
                }
            }
            if (late_ok < 0 && err != ESP_OK) {
                ESP_LOGE(TAG, "COLD_TX #%lu late send FAILED at +%lld ms (radio is up)",
                         (unsigned long)count, (long long)((esp_timer_get_time() - t0_us) / 1000));
            }

            espnow_tx_deinit();
        } else {
            fail++;
            ESP_LOGE(TAG, "COLD_TX #%lu radio init failed: %s (ok=%lu fail=%lu)",
                     (unsigned long)count, esp_err_to_name(err), (unsigned long)ok,
                     (unsigned long)fail);
        }

        vTaskDelay(pdMS_TO_TICKS(CONFIG_BUTTON_NODE_TEST_COLD_TX_PERIOD_MS));
    }
}
#endif

void app_main(void)
{
#if !CONFIG_BUTTON_NODE_ENABLE_LOGS
    esp_log_level_set("*", ESP_LOG_NONE);
#endif

    s_boot_us = esp_timer_get_time();

    /* Состояние прошлого сна: на что был взведён wakeup.
     * Читаем до power_init_wakeup(), который перезапишет его на «по нажатию».
     * В режиме NO_SLEEP эти флаги не используются (сна нет) - не читаем их,
     * чтобы не получить -Wunused-variable. */
#if !CONFIG_BUTTON_NODE_NO_SLEEP
    const bool wakeup_armed_for_press = power_wakeup_armed_for_press();
    const bool wakeup_is_hold_poll = power_wakeup_armed_for_hold_poll();
    const bool wakeup_by_gpio = power_wakeup_cause_is_gpio();
#endif

    /* Watchdog: если что-то пойдёт не так, узел всё равно уснёт через 500 мс.
     * В тестовом режиме спама deep sleep не предполагается, поэтому watchdog не нужен. */
#if !CONFIG_BUTTON_NODE_TEST_SPAM && !CONFIG_BUTTON_NODE_UART_ONLY_KEEP_AWAKE && \
    !CONFIG_BUTTON_NODE_NO_SLEEP && !CONFIG_BUTTON_NODE_TEST_COLD_TX
    power_arm_watchdog(CONFIG_BUTTON_NODE_AWAKE_WATCHDOG_MS);
#endif
    power_log_wakeup_cause();

    ESP_LOGI(TAG, "Button Node (ESP32-C3) boot");

#if CONFIG_BUTTON_NODE_TEST_SPAM
    /* Тестовый режим: кнопка не опрашивается, узел не спит. */
    test_spam_loop();
    return; /* сюда попадаем только если ESP-NOW не поднялся */
#endif

#if CONFIG_BUTTON_NODE_TEST_COLD_TX
    /* Тест «холодного» радио: кнопка не нужна, узел не спит. */
    test_cold_tx_loop();
    return;
#endif

    /* GPIO кнопки + источник пробуждения по низкому уровню. */
    ESP_ERROR_CHECK(power_init_wakeup());

#if !CONFIG_BUTTON_NODE_NO_SLEEP
    /* Служебное пробуждение «опрос удержания» (по таймеру): нажатие уже
     * отправлено, пакет повторять нельзя. Если кнопку всё ещё держат - снова
     * спим по таймеру; если отпустили - взводим обычное пробуждение по нажатию. */
    if (wakeup_is_hold_poll) {
        if (button_is_pressed()) {
            ESP_LOGI(TAG, "hold-poll: button still held, sleep again (no packet)");
            power_prepare_hold_poll_wakeup(CONFIG_BUTTON_NODE_HOLD_POLL_MS);
        } else {
            ESP_LOGI(TAG, "hold-poll: button released, wakeup armed for next press");
            power_prepare_press_wakeup();
        }
        power_deep_sleep();
    }

#if !CONFIG_BUTTON_NODE_UART_ONLY
    /* 1-4. Нажатие -> пакет -> сон. Функция не возвращается: проверка кнопки
     * идёт параллельно с подъёмом Wi-Fi (минимальная задержка до символа). */
    press_and_sleep(wakeup_armed_for_press, wakeup_by_gpio);
#else
    /* 1. Антидребезг: кнопка должна быть стабильно нажата. */
    bool press = button_wait_stable_press(CONFIG_BUTTON_NODE_DEBOUNCE_MS);

#if CONFIG_BUTTON_NODE_ACCEPT_SHORT_PRESS
    /* Нажатие 0.1-0.2 с заканчивается раньше, чем грузится прошивка (~250 мс):
     * кнопка уже отпущена, но пробуждение по НИЗКОМУ уровню GPIO - это и есть
     * факт нажатия. Служебные пробуждения (wakeup_is_hold_poll, страховочный
     * таймер) обработаны выше и сюда не попадают. */
    if (!press && wakeup_armed_for_press && wakeup_by_gpio) {
        ESP_LOGW(TAG, "short press: button released during boot, sending anyway");
        press = true;
    }
#endif

    if (!press) {
        ESP_LOGI(TAG, "no stable press, back to deep sleep");
        prepare_wakeup_before_sleep();
        power_deep_sleep();
    }
#endif /* !CONFIG_BUTTON_NODE_UART_ONLY */
#endif

    /* Диагностика: без хоста на USB печатать некуда - ждём подключения (0 = не ждать). */
    wait_usb_host();

#if CONFIG_BUTTON_NODE_UART_ONLY
    /* Диагностика: только лог нажатия в UART/USB, без Wi-Fi и ESP-NOW. */
#if CONFIG_BUTTON_NODE_UART_ONLY_KEEP_AWAKE
    /* Без сна: порт USB не пропадает, каждое нажатие -> строка в логе. */
    uart_press_loop(); /* не возвращается */
#else
    const uint16_t uart_seq = power_next_seq();
    const uint16_t uart_battery_mv = power_battery_mv();
    uint8_t uart_mac[BUTTON_MAC_LEN] = {0};
    ESP_ERROR_CHECK(esp_read_mac(uart_mac, ESP_MAC_WIFI_STA));

    ESP_LOGI(TAG, "UART_PRESS seq=%u battery=%u mV device=" MACSTR " awake=%.1f ms",
             (unsigned)uart_seq, (unsigned)uart_battery_mv, MAC2STR(uart_mac),
             (double)(esp_timer_get_time() - s_boot_us) / 1000.0);

    hold_awake_for_usb();
    prepare_wakeup_before_sleep();
    power_deep_sleep();
#endif
#endif

#if CONFIG_BUTTON_NODE_NO_SLEEP
    /* Диагностика тракта «кнопка -> ESP-NOW -> Receiver» без deep sleep. */
    espnow_press_loop(); /* не возвращается */
#endif
}
