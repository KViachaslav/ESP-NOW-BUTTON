/**
 * @file espnow_rx.h
 * @brief Приём пакетов кнопок по ESP-NOW (ESP32-S3, STA-режим).
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "button_packet.h"
#include "esp_err.h"

/**
 * @brief Callback валидного пакета (вызывается из контекста Wi-Fi задачи).
 *
 * Обработчик обязан быть неблокирующим: всё, что дольше пары микросекунд
 * (NVS, логи на 115200, мьютексы с ожиданием), задерживает приём следующих
 * кадров и портит порядок одновременных нажатий.
 *
 * @param src     MAC отправителя.
 * @param packet  Проверенный пакет (magic/version/crc уже проверены).
 * @param rssi    Уровень сигнала кадра, дБм.
 * @param rx_us   Время приёма кадра (esp_timer_get_time, снятое первым действием
 *                callback-а - до любой обработки и логирования).
 */
typedef void (*espnow_rx_cb_t)(const uint8_t src[6], const button_packet_t *packet, int8_t rssi,
                               int64_t rx_us);

/**
 * @brief Поднять Wi-Fi (STA) и ESP-NOW, начать приём.
 *
 * @param channel Канал Wi-Fi (должен совпадать с кнопками).
 * @param cb      Callback для валидных пакетов нажатия.
 */
esp_err_t espnow_rx_start(uint8_t channel, espnow_rx_cb_t cb);

/** MAC STA-интерфейса приёмника - его нужно прописать в прошивке кнопок. */
void espnow_rx_get_mac(uint8_t mac[6]);

/** Текущий канал Wi-Fi (для логирования). */
uint8_t espnow_rx_get_channel(void);
