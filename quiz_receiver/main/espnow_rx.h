/**
 * @file espnow_rx.h
 * @brief Приём пакетов кнопок по ESP-NOW (квиз-приёмник, ESP32-C3, STA-режим).
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "button_packet.h"
#include "esp_err.h"

/**
 * @brief Callback валидного пакета (вызывается из контекста Wi-Fi задачи).
 *
 * @param src      MAC отправителя.
 * @param packet   Проверенный пакет (magic/version/crc уже проверены).
 */
typedef void (*espnow_rx_cb_t)(const uint8_t src[6], const button_packet_t *packet);

/**
 * @brief Поднять Wi-Fi (STA) и ESP-NOW, начать приём.
 *
 * @param channel          Канал Wi-Fi (должен совпадать с кнопками).
 * @param sta_mac_override MAC, которым представиться (AA:BB:CC:DD:EE:FF), или
 *                         NULL/"" - использовать MAC чипа.
 * @param cb               Callback для валидных пакетов нажатия.
 *
 * @return ESP_OK при успехе; ESP_ERR_INVALID_ARG при некорректном MAC.
 */
esp_err_t espnow_rx_start(uint8_t channel, const char *sta_mac_override, espnow_rx_cb_t cb);

/** MAC STA-интерфейса приёмника - его нужно прописать в прошивке кнопок. */
void espnow_rx_get_mac(uint8_t mac[6]);

/** Текущий канал Wi-Fi (для логирования). */
uint8_t espnow_rx_get_channel(void);
