/**
 * @file power.h
 * @brief Питание, батарея (ADC), RTC-счётчик, light sleep и deep sleep для Button Node.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/**
 * @brief На что взведён deep sleep (сохраняется в RTC-памяти между снами).
 */
typedef enum {
    /** Пробуждение по НИЗКОМУ уровню на GPIO кнопки - это нажатие. */
    POWER_WAKE_TARGET_PRESS = 1,
    /**
     * Пробуждение по таймеру: кнопку всё ещё держат, узел проверяет уровень.
     * Пакет при таком пробуждении не отправляется (нажатие уже отправлено).
     */
    POWER_WAKE_TARGET_HOLD_POLL = 2,
} power_wake_target_t;

/**
 * @brief Настроить GPIO кнопки и источник пробуждения из deep sleep.
 *
 * Включает внутреннюю подтяжку кнопки и настраивает пробуждение по НИЗКОМУ
 * уровню на GPIO кнопки (esp_deep_sleep_enable_gpio_wakeup).
 */
esp_err_t power_init_wakeup(void);

/**
 * @brief Переключить режим пробуждения по кнопке.
 *
 * @param low_level true - просыпаться по низкому уровню (нажатие).
 *
 * @warning Режим high_level (@c false) на этом железе использовать нельзя:
 *          в esp_deep_sleep_start() ESP-IDF для пробуждения по высокому уровню
 *          принудительно отключает pull-up и включает pull-down на пине
 *          (gpio_deep_sleep_wakeup_prepare() в sleep_modes.c), поэтому кнопка
 *          "пин -> GND" с подтяжкой вверх во сне уже не даёт высокого уровня:
 *          узел засыпает и не просыпается. Вместо этого см.
 *          power_prepare_hold_poll_wakeup().
 */
esp_err_t power_set_wakeup_mode(bool low_level);

/**
 * @brief Подготовить обычный сон: пробуждение по нажатию + страховочный таймер.
 *
 * Пробуждение по низкому уровню GPIO кнопки плюс (если включено)
 * CONFIG_BUTTON_NODE_SLEEP_GUARD_MS: даже при неудачном взводе GPIO узел
 * проснётся по таймеру и перевзведёт сон.
 */
esp_err_t power_prepare_press_wakeup(void);

/**
 * @brief Подготовить сон «опрос удержания»: пробуждение только по таймеру.
 *
 * Используется, если кнопку так и не отпустили: GPIO-пробуждение при этом
 * отключается (пин удерживается в низком уровне, и взвод по низкому уровню
 * дал бы мгновенное пробуждение и цикл перезагрузок).
 *
 * @param period_ms Период пробуждения по таймеру, мс.
 */
esp_err_t power_prepare_hold_poll_wakeup(uint32_t period_ms);

/** Залогировать причину текущего пробуждения (GPIO/таймер/сброс питания/...). */
void power_log_wakeup_cause(void);

/**
 * @brief Был ли последний сон взведён на нажатие (низкий уровень GPIO).
 *
 * false означает служебное пробуждение (таймер опроса удержания): пакет
 * отправлять не нужно.
 *
 * @note Читать до power_init_wakeup()/power_set_wakeup_mode(), которые
 *       перезапишут сохранённое состояние.
 */
bool power_wakeup_armed_for_press(void);

/**
 * @brief Просыпались по таймеру опроса удержания (кнопку держали).
 *
 * @note Читать до power_init_wakeup()/power_set_wakeup_mode().
 */
bool power_wakeup_armed_for_hold_poll(void);

/** Проснулись по уровню на GPIO кнопки (а не по таймеру/сбросу питания). */
bool power_wakeup_cause_is_gpio(void);


/** Прочитать напряжение батареи в мВ (ADC1 + калибровка, делитель из Kconfig). */
uint16_t power_battery_mv(void);

/** Следующий номер пакета seq (счётчик сохраняется в RTC-памяти между снами). */
uint16_t power_next_seq(void);

/** Время с момента старта прошивки в миллисекундах (для логов/замеров задержки). */
double power_awake_time_ms(void);

/**
 * @brief Запустить watchdog бодрствования.
 *
 * Если за @p timeout_ms устройство не уйдёт в deep sleep, esp_timer принудительно
 * вызовет esp_deep_sleep_start(). Режим пробуждения к этому моменту уже должен
 * быть настроен (power_set_wakeup_mode).
 */
void power_arm_watchdog(uint32_t timeout_ms);

/**
 * @brief Снять watchdog бодрствования.
 *
 * Нужно перед light sleep: esp_timer «догоняет» время, пока ядро спало, и
 * просроченный watchdog сработал бы сразу после пробуждения, отправив узел в
 * deep sleep вне расписания.
 */
void power_disarm_watchdog(void);

/**
 * @brief Уснуть в light sleep: пробуждение по кнопке и/или по таймеру.
 *
 * Light sleep (в отличие от deep sleep) не перезагружает чип: после
 * esp_light_sleep_start() управление возвращается в то же место, RAM и
 * состояние периферии сохраняются, esp_timer остаётся корректным.
 *
 * Перед вызовом радио должно быть погашено: ESP-IDF требует выключить Wi-Fi
 * (esp_wifi_stop) до входа в light/deep sleep, иначе сон отклоняется
 * (ESP_ERR_SLEEP_REJECT). См. espnow_tx_deinit().
 *
 * Сон всегда взводится на таймер (не дольше @p max_ms), а при
 * @p wake_on_button - ещё и на НИЗКИЙ уровень GPIO кнопки
 * (gpio_wakeup_enable + esp_sleep_enable_gpio_wakeup). Не путать с
 * esp_deep_sleep_enable_gpio_wakeup() из power_set_wakeup_mode() - это
 * разные API для разных режимов сна.
 *
 * Если GPIO-пробуждение недоступно, сон разбивается на порции по
 * CONFIG_BUTTON_NODE_LIGHT_SLEEP_POLL_MS: после каждой порции вызывающий код
 * должен проверить button_is_pressed().
 *
 * @param max_ms         Максимальная длительность сна, мс (0 трактуется как 1).
 * @param wake_on_button true - просыпаться по нажатию (низкий уровень GPIO).
 *
 * @return ESP_OK - проснулись (причина: esp_sleep_get_wakeup_cause());
 *         иначе - light sleep не удался (ESP_ERR_SLEEP_REJECT и т.п.),
 *         вызывающему коду следует уходить в deep sleep.
 */
esp_err_t power_light_sleep_ms(uint32_t max_ms, bool wake_on_button);

/** Уйти в deep sleep (функция не возвращается). */
void power_deep_sleep(void) __attribute__((noreturn));
