/**
 * @file button.c
 * @brief Драйвер кнопки для Button Node (ESP32-C3).
 *
 * Кнопка: GPIO0 -> кнопка -> GND. Внутренняя подтяжка к 3.3 В включена всегда,
 * нажатие = низкий уровень. GPIO0 входит в RTC-домен ESP32-C3 (GPIO0..GPIO5),
 * поэтому подтяжка и пробуждение из deep sleep работают без внешних элементов
 * (внешний резистор 10 кОм всё равно рекомендуется - см. README).
 */

#include "button.h"

#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "button";

/** GPIO кнопки (по умолчанию GPIO0, настраивается в menuconfig). */
#define BUTTON_GPIO ((gpio_num_t)CONFIG_BUTTON_NODE_BUTTON_GPIO)

/** Сколько контрольных выборок уровня делается после паузы антидребезга. */
#define BUTTON_STABLE_SAMPLES 5

/** Интервал между контрольными выборками, мс. */
#define BUTTON_SAMPLE_INTERVAL_MS 2

esp_err_t button_init(void)
{
    const gpio_config_t config = {
        .pin_bit_mask = 1ULL << BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
#if CONFIG_ESP_SLEEP_GPIO_ENABLE_INTERNAL_RESISTORS
        /* pull-up only: подтяжка вверх включена, подтяжка вниз выключена. */
        .pull_up_en = GPIO_PULLUP_ENABLE,
#else
        .pull_up_en = GPIO_PULLUP_DISABLE,
#endif
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };

    esp_err_t err = gpio_config(&config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "gpio_config(GPIO%d) failed: %s", (int)BUTTON_GPIO, esp_err_to_name(err));
    }
    return err;
}

bool button_is_pressed(void)
{
    return gpio_get_level(BUTTON_GPIO) == 0;
}

bool button_wait_stable_press(uint32_t debounce_ms)
{
    /* 1. Кнопка должна быть нажата уже в момент пробуждения, иначе это помеха/дребезг. */
    if (!button_is_pressed()) {
        ESP_LOGD(TAG, "GPIO%d is not pressed right after wakeup", (int)BUTTON_GPIO);
        return false;
    }

    /* 2. Пауза антидребезга: 20-30 мс по требованиям. */
    vTaskDelay(pdMS_TO_TICKS(debounce_ms));

    /* 3. Уровень должен быть стабильно низким несколько выборок подряд. */
    for (int i = 0; i < BUTTON_STABLE_SAMPLES; i++) {
        if (!button_is_pressed()) {
            ESP_LOGD(TAG, "bounce detected on sample %d", i);
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(BUTTON_SAMPLE_INTERVAL_MS));
    }

    ESP_LOGI(TAG, "stable press confirmed (%u ms debounce)", (unsigned)debounce_ms);
    return true;
}
