/**
 * @file espnow_tx.h
 * @brief ESP-NOW передатчик Button Node: инициализация Wi-Fi (STA) и отправка пакета
 *        на фиксированный MAC-адрес Receiver.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "button_packet.h"
#include "esp_err.h"

/**
 * @brief Поднять Wi-Fi в режиме STA и ESP-NOW, добавить Receiver как peer.
 *
 * MAC Receiver берётся из Kconfig (CONFIG_BUTTON_NODE_RECEIVER_MAC).
 *
 * @return ESP_OK при успехе;
 *         ESP_ERR_INVALID_ARG если MAC не задан/некорректен (broadcast запрещён).
 */
esp_err_t espnow_tx_init(void);

/**
 * @brief Отправить пакет на Receiver и дождаться подтверждения (ACK).
 *
 * Пакет отправляется до CONFIG_BUTTON_NODE_SEND_ATTEMPTS раз с паузой
 * CONFIG_BUTTON_NODE_SEND_ATTEMPT_GAP_MS: после deep sleep радио стартует
 * «холодным», и одиночный кадр иногда теряется. Повторы безопасны - Receiver
 * гасит дубли по (MAC, seq) в окне RECEIVER_DEDUP_WINDOW_MS.
 *
 * @param packet     Пакет (должен быть "запечатан" button_packet_seal()).
 * @param timeout_ms Таймаут ожидания callback-а об отправке (на одну попытку).
 *
 * @return ESP_OK при подтверждённой отправке (ESP_NOW_SEND_SUCCESS),
 *         ESP_ERR_TIMEOUT если callback не пришёл вовремя, ESP_FAIL при ошибке эфира.
 */
esp_err_t espnow_tx_send(const button_packet_t *packet, uint32_t timeout_ms);

/**
 * @brief Задать опорный момент нажатия (мкс от старта прошивки).
 *
 * Из него считается поле press_age_ms: приёмник восстанавливает время нажатия
 * как t_arrival - press_age_ms и по нему упорядочивает близкие нажатия разных
 * кнопок. По умолчанию опорная точка - старт прошивки (0): узел просыпается
 * ИЗ-ЗА нажатия, поэтому старт и есть нажатие (с точностью до загрузки ROM).
 *
 * В режимах без deep sleep (диагностика) опорную точку нужно обновлять перед
 * каждым нажатием, иначе все нажатия будут выглядеть так, будто случились при
 * старте прошивки.
 *
 * @param press_us Время нажатия на часах узла (esp_timer_get_time), 0 - старт.
 */
void espnow_tx_set_press_reference(int64_t press_us);

/** Сколько мс уйдёт в press_age_ms при следующей отправке (для логов). */
uint16_t espnow_tx_press_age_ms(void);

/** Сколько попыток сделала последняя espnow_tx_send() (0 - отправки не было). */
int espnow_tx_last_attempts(void);

/** Настроен ли корректный MAC получателя. */
bool espnow_tx_peer_ready(void);

/** Остановить Wi-Fi/ESP-NOW перед уходом в deep sleep. */
void espnow_tx_deinit(void);
