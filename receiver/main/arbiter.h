/**
 * @file arbiter.h
 * @brief Арбитраж близких по времени нажатий на Receiver (ESP32-S3).
 *
 * Обёртка над чистой логикой arbiter_core: приём пакетов из ESP-NOW callback,
 * отдельная задача, которая закрывает окно сбора и отдаёт кандидатов в порядке
 * нажатия. Решение (и запись реестра в NVS) выполняется в задаче, а не в
 * контексте Wi-Fi: иначе десять одновременно проснувшихся кнопок блокируют
 * приёмный путь на время записи NVS и порядок пакетов портится.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "arbiter_core.h"
#include "button_packet.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Callback на каждого кандидата раунда, в порядке нажатия.
 *
 * Вызывается из задачи арбитража (не из Wi-Fi callback), поэтому внутри можно
 * обращаться к NVS/реестру и ставить клавиши в очередь HID.
 *
 * @param candidate Проверенный кандидат (MAC, seq, время нажатия, RSSI).
 * @param winner    true для самого раннего нажатия раунда.
 */
typedef void (*arbiter_candidate_cb_t)(const arb_core_candidate_t *candidate, bool winner);

/**
 * @brief Запустить арбитраж (вызывать после registry_init()).
 *
 * Параметры окна/режима берутся из Kconfig:
 * RECEIVER_ARBITRATION_WINDOW_MS, RECEIVER_FIRST_WINS, RECEIVER_ROUND_AUTO_ARM_MS,
 * RECEIVER_DEDUP_WINDOW_MS.
 */
esp_err_t arbiter_init(arbiter_candidate_cb_t cb);

/**
 * @brief Принять пакет нажатия (контекст Wi-Fi задачи, без блокирующих вызовов).
 *
 * @param mac     MAC отправителя.
 * @param packet  Проверенный пакет (magic/version/crc уже проверены).
 * @param rssi    Уровень сигнала (для логов).
 * @param rx_us   Время приёма кадра (esp_timer_get_time в начале callback-а).
 */
void arbiter_on_press(const uint8_t mac[6], const button_packet_t *packet, int8_t rssi,
                      int64_t rx_us);

/** Начать новый раунд вручную (UART-команда NEXT). */
void arbiter_arm(const char *reason);

/** Раунд закрыт (в режиме RECEIVER_FIRST_WINS победитель уже определён). */
bool arbiter_is_locked(void);

/** Номер текущего раунда (с 1). */
int arbiter_round(void);

/** Напечатать состояние арбитража (команда STATUS). */
void arbiter_print_status(void);

#ifdef __cplusplus
}
#endif
