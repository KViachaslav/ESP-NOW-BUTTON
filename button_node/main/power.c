/**
 * @file power.c
 * @brief Deep sleep, пробуждение по кнопке, чтение батареи и watchdog бодрствования.
 */

#include "power.h"

#include <stdio.h>

#include "button.h"
#include "driver/gpio.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "power";

/** GPIO кнопки (источник пробуждения). */
#define BUTTON_GPIO ((gpio_num_t)CONFIG_BUTTON_NODE_BUTTON_GPIO)

/** Маска GPIO кнопки. */
#define BUTTON_GPIO_MASK (1ULL << BUTTON_GPIO)

/** Канал ADC батареи: на ESP32-C3 ADC1_CHx = GPIOx. */
#define BATTERY_ADC_CHANNEL ((adc_channel_t)CONFIG_BUTTON_NODE_ADC_GPIO)

_Static_assert(CONFIG_BUTTON_NODE_ADC_GPIO <= 4, "ESP32-C3: ADC1 доступен только на GPIO0..GPIO4");
_Static_assert(CONFIG_BUTTON_NODE_BUTTON_GPIO <= 5, "ESP32-C3: deep sleep wakeup только GPIO0..GPIO5");

/** Количество отсчётов ADC для усреднения. */
#define BATTERY_ADC_SAMPLES 8

/** Счётчик пакетов, сохраняется в RTC-памяти во время deep sleep. */
RTC_DATA_ATTR static uint16_t s_seq;

/** Количество пробуждений (диагностика). */
RTC_DATA_ATTR static uint32_t s_boot_count;

/**
 * На что взведён wakeup перед последним сном (power_wake_target_t).
 * Значение переживает deep sleep (RTC-память).
 *
 * Нужно, чтобы отличить пробуждение по нажатию от служебных:
 *  - при пробуждении по нажатию кнопку могли отпустить, пока грузилась
 *    прошивка (~250 мс), и нажатие всё равно надо отправить;
 *  - пробуждение «опрос удержания» (по таймеру) пакет отправлять не должно.
 */
RTC_DATA_ATTR static uint8_t s_wake_target = POWER_WAKE_TARGET_PRESS;

static adc_oneshot_unit_handle_t s_adc_unit;
static adc_cali_handle_t s_adc_cali;
static bool s_adc_ready;
static esp_timer_handle_t s_watchdog;

esp_err_t power_set_wakeup_mode(bool low_level)
{
    esp_deepsleep_gpio_wake_up_mode_t mode =
        low_level ? ESP_GPIO_WAKEUP_GPIO_LOW : ESP_GPIO_WAKEUP_GPIO_HIGH;
    esp_err_t err = esp_deep_sleep_enable_gpio_wakeup(BUTTON_GPIO_MASK, mode);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_deep_sleep_enable_gpio_wakeup(GPIO%d, %s) failed: %s",
                 (int)BUTTON_GPIO, low_level ? "LOW" : "HIGH", esp_err_to_name(err));
        return err;
    }

    /* Запоминаем в RTC, на что взведён wakeup: при следующей загрузке это
     * отличает нажатие от служебного пробуждения. */
    s_wake_target = low_level ? (uint8_t)POWER_WAKE_TARGET_PRESS : 0;
    return ESP_OK;
}

esp_err_t power_prepare_press_wakeup(void)
{
    esp_err_t err = power_set_wakeup_mode(true);
    if (err != ESP_OK) {
        return err;
    }

#if CONFIG_BUTTON_NODE_SLEEP_GUARD_MS > 0
    /* Страховка: даже если пробуждение по GPIO не сработает, узел проснётся
     * по таймеру, проверит кнопку и снова заснёт - «застрять» в сне нельзя. */
    esp_err_t timer_err = esp_sleep_enable_timer_wakeup(
        (uint64_t)CONFIG_BUTTON_NODE_SLEEP_GUARD_MS * 1000ULL);
    if (timer_err != ESP_OK) {
        ESP_LOGE(TAG, "guard timer %d ms failed: %s", (int)CONFIG_BUTTON_NODE_SLEEP_GUARD_MS,
                 esp_err_to_name(timer_err));
        return timer_err;
    }
    ESP_LOGD(TAG, "wakeup on GPIO%d LOW + guard timer %d ms", (int)BUTTON_GPIO,
             (int)CONFIG_BUTTON_NODE_SLEEP_GUARD_MS);
#else
    ESP_LOGD(TAG, "wakeup on GPIO%d LOW (guard timer disabled)", (int)BUTTON_GPIO);
#endif
    return ESP_OK;
}

esp_err_t power_prepare_hold_poll_wakeup(uint32_t period_ms)
{
    if (period_ms == 0) {
        period_ms = 100;
    }

    /* GPIO-пробуждение отключаем: кнопка держит пин в LOW, и взвод по низкому
     * уровню дал бы мгновенное пробуждение -> цикл перезагрузок на удержании. */
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);

    esp_err_t err = esp_sleep_enable_timer_wakeup((uint64_t)period_ms * 1000ULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_sleep_enable_timer_wakeup(%u ms) failed: %s", (unsigned)period_ms,
                 esp_err_to_name(err));
        return err;
    }

    s_wake_target = POWER_WAKE_TARGET_HOLD_POLL;
    ESP_LOGD(TAG, "wakeup on timer only, poll every %u ms (button is held)", (unsigned)period_ms);
    return ESP_OK;
}

bool power_wakeup_armed_for_press(void)
{
    /* Нажатие - любое пробуждение, кроме служебного опроса удержания. */
    return !power_wakeup_armed_for_hold_poll();
}

bool power_wakeup_armed_for_hold_poll(void)
{
    /* Состояние должно подтверждаться причиной пробуждения: RTC-память
     * переживает и сброс по USB, поэтому «висящий» флаг не должен
     * заставлять узел игнорировать реальное нажатие. */
    return s_wake_target == POWER_WAKE_TARGET_HOLD_POLL &&
           esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER;
}

bool power_wakeup_cause_is_gpio(void)
{
    return esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_GPIO;
}

esp_err_t power_init_wakeup(void)
{
    esp_err_t err = button_init();
    if (err != ESP_OK) {
        return err;
    }
    /* Пробуждение по нажатию (низкий уровень). */
    return power_set_wakeup_mode(true);
}

void power_log_wakeup_cause(void)
{
    s_boot_count++;

    esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
    switch (cause) {
    case ESP_SLEEP_WAKEUP_GPIO: {
        uint64_t mask = esp_sleep_get_gpio_wakeup_status();
        ESP_LOGI(TAG, "wakeup #%lu: GPIO (mask=0x%llx), armed=%s", (unsigned long)s_boot_count,
                 (unsigned long long)mask,
                 s_wake_target == POWER_WAKE_TARGET_HOLD_POLL ? "hold-poll" : "press");
        break;
    }
    case ESP_SLEEP_WAKEUP_TIMER:
        ESP_LOGI(TAG, "wakeup #%lu: timer, armed=%s", (unsigned long)s_boot_count,
                 s_wake_target == POWER_WAKE_TARGET_HOLD_POLL ? "hold-poll"
                                                              : "press (guard)");
        break;
    case ESP_SLEEP_WAKEUP_UNDEFINED:
        ESP_LOGI(TAG, "wakeup #%lu: power-on / hard reset", (unsigned long)s_boot_count);
        break;
    default:
        ESP_LOGI(TAG, "wakeup #%lu: cause=%d", (unsigned long)s_boot_count, (int)cause);
        break;
    }
}


static esp_err_t battery_adc_init(void)
{
    if (s_adc_ready) {
        return ESP_OK;
    }

    const adc_oneshot_unit_init_cfg_t unit_cfg = {
        .unit_id = ADC_UNIT_1,
    };
    ESP_RETURN_ON_ERROR(adc_oneshot_new_unit(&unit_cfg, &s_adc_unit), TAG,
                        "adc_oneshot_new_unit failed");

    const adc_oneshot_chan_cfg_t chan_cfg = {
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    ESP_RETURN_ON_ERROR(adc_oneshot_config_channel(s_adc_unit, BATTERY_ADC_CHANNEL, &chan_cfg),
                        TAG, "adc_oneshot_config_channel failed");

#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    const adc_cali_curve_fitting_config_t cali_cfg = {
        .unit_id = ADC_UNIT_1,
        .chan = BATTERY_ADC_CHANNEL,
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    if (adc_cali_create_scheme_curve_fitting(&cali_cfg, &s_adc_cali) != ESP_OK) {
        ESP_LOGW(TAG, "ADC calibration is not available, using raw-to-mV approximation");
        s_adc_cali = NULL;
    }
#else
    s_adc_cali = NULL;
#endif

    s_adc_ready = true;
    return ESP_OK;
}

uint16_t power_battery_mv(void)
{
    if (battery_adc_init() != ESP_OK) {
        return 0;
    }

    int32_t raw_sum = 0;
    int samples = 0;
    for (int i = 0; i < BATTERY_ADC_SAMPLES; i++) {
        int raw = 0;
        if (adc_oneshot_read(s_adc_unit, BATTERY_ADC_CHANNEL, &raw) == ESP_OK) {
            raw_sum += raw;
            samples++;
        }
        esp_rom_delay_us(200);
    }
    if (samples == 0) {
        ESP_LOGW(TAG, "battery ADC read failed");
        return 0;
    }

    const int raw_avg = (int)(raw_sum / samples);
    int pin_mv = 0;
    if (s_adc_cali == NULL || adc_cali_raw_to_voltage(s_adc_cali, raw_avg, &pin_mv) != ESP_OK) {
        /* Грубая оценка для 12 дБ: 0..~3100 мВ на 0..4095. */
        pin_mv = raw_avg * 3100 / 4095;
    }

    uint32_t battery_mv = (uint32_t)pin_mv * CONFIG_BUTTON_NODE_BATTERY_DIVIDER_X100 / 100u;
    if (battery_mv > UINT16_MAX) {
        battery_mv = UINT16_MAX;
    }

    ESP_LOGI(TAG, "battery: raw=%d pin=%d mV -> %lu mV", raw_avg, pin_mv,
             (unsigned long)battery_mv);
    return (uint16_t)battery_mv;
}

uint16_t power_next_seq(void)
{
    s_seq++;
    return s_seq;
}

double power_awake_time_ms(void)
{
    return (double)esp_timer_get_time() / 1000.0;
}

static void watchdog_callback(void *arg)
{
    (void)arg;
    ESP_LOGW(TAG, "awake watchdog fired at %.1f ms, forcing timer-only deep sleep",
             power_awake_time_ms());
    /* Сон должен быть безопасным: кнопку могли зажать, и взведённое
     * пробуждение по низкому уровню GPIO дало бы мгновенную перезагрузку ->
     * цикл перезагрузок и повторные пакеты. Таймерный опрос удержания
     * сохраняет и то, и другое (см. power_prepare_hold_poll_wakeup). */
    power_prepare_hold_poll_wakeup(CONFIG_BUTTON_NODE_HOLD_POLL_MS);
    esp_deep_sleep_start();
}

void power_arm_watchdog(uint32_t timeout_ms)
{
    if (s_watchdog == NULL) {
        const esp_timer_create_args_t args = {
            .callback = watchdog_callback,
            .name = "awake_wdt",
        };
        ESP_ERROR_CHECK(esp_timer_create(&args, &s_watchdog));
    }
    esp_timer_stop(s_watchdog);
    ESP_ERROR_CHECK(esp_timer_start_once(s_watchdog, (uint64_t)timeout_ms * 1000ULL));
    ESP_LOGD(TAG, "awake watchdog armed for %u ms", (unsigned)timeout_ms);
}

void power_disarm_watchdog(void)
{
    if (s_watchdog != NULL) {
        esp_timer_stop(s_watchdog);
    }
}

esp_err_t power_light_sleep_ms(uint32_t max_ms, bool wake_on_button)
{
    if (max_ms == 0) {
        max_ms = 1;
    }

    /* Источники пробуждения задаём с нуля: в регистрах сна мог остаться прошлый
     * набор (GPIO от deep sleep, страховочный таймер, прежний light sleep). */
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);

    bool gpio_armed = false;
    bool poll_instead = false;
    if (wake_on_button) {
        /* Кнопка уже настроена как вход с подтяжкой (button_init), нажатие -
         * низкий уровень. gpio_wakeup_enable() + esp_sleep_enable_gpio_wakeup()
         * включают пробуждение именно из LIGHT sleep (для deep sleep в этом
         * проекте используется esp_deep_sleep_enable_gpio_wakeup). */
        esp_err_t err = gpio_wakeup_enable(BUTTON_GPIO, GPIO_INTR_LOW_LEVEL);
        if (err == ESP_OK) {
            err = esp_sleep_enable_gpio_wakeup();
        }
        if (err == ESP_OK) {
            gpio_armed = true;
        } else {
            /* Страховка: если GPIO-пробуждение недоступно, спим короткими
             * порциями и проверяем уровень кнопки после каждой (вызывающий код
             * смотрит button_is_pressed() после возврата). */
            poll_instead = true;
            ESP_LOGW(TAG, "GPIO light-sleep wakeup unavailable (%s), polling every %d ms",
                     esp_err_to_name(err), (int)CONFIG_BUTTON_NODE_LIGHT_SLEEP_POLL_MS);
        }
    } else {
        /* Кнопку держат: пробуждение по низкому уровню дало бы мгновенный
         * выход из сна, поэтому просыпаемся только по таймеру. */
        gpio_wakeup_disable(BUTTON_GPIO);
    }

    uint32_t sleep_ms = max_ms;
    if (poll_instead && sleep_ms > (uint32_t)CONFIG_BUTTON_NODE_LIGHT_SLEEP_POLL_MS) {
        sleep_ms = (uint32_t)CONFIG_BUTTON_NODE_LIGHT_SLEEP_POLL_MS;
    }

    esp_err_t err = esp_sleep_enable_timer_wakeup((uint64_t)sleep_ms * 1000ULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_sleep_enable_timer_wakeup(%u ms) failed: %s", (unsigned)sleep_ms,
                 esp_err_to_name(err));
        return err;
    }

    err = esp_light_sleep_start();
    if (err != ESP_OK) {
        /* Сон может быть отклонён, если остался активный PM-lock (например,
         * Wi-Fi не погашен) - тогда вызывающий код уходит в deep sleep. */
        ESP_LOGE(TAG, "esp_light_sleep_start(%u ms) failed: %s", (unsigned)sleep_ms,
                 esp_err_to_name(err));
        return err;
    }

    ESP_LOGD(TAG, "light sleep %u ms -> cause=%d, gpio_armed=%d", (unsigned)sleep_ms,
             (int)esp_sleep_get_wakeup_cause(), (int)gpio_armed);
    return ESP_OK;
}

void power_deep_sleep(void)
{
    power_disarm_watchdog();

    ESP_LOGI(TAG, "deep sleep now (awake %.1f ms)", power_awake_time_ms());
    /* Дать UART-логу уйти в линию до отключения питания. */
    fflush(stdout);
    vTaskDelay(pdMS_TO_TICKS(5));

    esp_deep_sleep_start();
}
