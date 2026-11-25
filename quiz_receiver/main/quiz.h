/**
 * @file quiz.h
 * @brief Логика викторины: «кто нажал первым».
 *
 * Модуль не знает ничего про GPIO и Wi-Fi: он принимает уже проверенные пакеты
 * нажатия, ведёт состояние раунда (ARMED -> LOCKED) и сообщает о событиях
 * наружу через callback (quiz_io превращает их в LED/пищалку).
 *
 * Раунд:
 *   1. quiz_arm() - старт раунда, все нажатия заново нумеруются.
 *   2. Первое валидное нажатие = победитель (событие QUIZ_EVENT_WINNER).
 *   3. Остальные нажатия до следующего quiz_arm() считаются опоздавшими
 *      (QUIZ_EVENT_LATE) и попадают в итоговый протокол раунда.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "button_packet.h"

/** Максимальное число игроков (кнопок) в одной викторине. */
#define QUIZ_MAX_PLAYERS 4

/**
 * @brief События раунда.
 *
 * Вызываются из контекста Wi-Fi задачи: обработчик обязан быть неблокирующим
 * (только gpio_set_level и отправка в очередь).
 */
typedef enum {
    QUIZ_EVENT_WINNER = 0, /**< @p player нажал первым */
    QUIZ_EVENT_LATE,       /**< @p player нажал после победителя */
    QUIZ_EVENT_ARMED,      /**< начат новый раунд (@p player = -1) */
    QUIZ_EVENT_LEARNED,    /**< неизвестному MAC назначен номер @p player */
    QUIZ_EVENT_UNKNOWN,    /**< нажатие с MAC, которого нет и нельзя выучить */
} quiz_event_t;

/** Callback события раунда. */
typedef void (*quiz_event_cb_t)(quiz_event_t event, int player);

/**
 * @brief Инициализировать логику и разобрать CONFIG_QUIZ_PLAYER_MACS.
 *
 * @param cb Обработчик событий (может быть NULL).
 */
void quiz_init(quiz_event_cb_t cb);

/**
 * @brief Начать новый раунд: печатает итог прошлого, гасит LED, ждёт нажатие.
 *
 * @param reason Источник события для лога ("boot", "reset button", "console"...).
 */
void quiz_arm(const char *reason);

/** Идёт ли раунд (победитель ещё не определён). */
bool quiz_is_armed(void);

/** Номер победителя (0..QUIZ_MAX_PLAYERS-1) или -1, если его ещё нет. */
int quiz_winner(void);

/**
 * @brief Обработать валидный пакет нажатия (magic/version/CRC уже проверены).
 *
 * Вызывается из контекста Wi-Fi задачи; дубли одного и того же пакета гасятся.
 *
 * @param mac    MAC отправителя.
 * @param packet Пакет нажатия.
 */
void quiz_on_press(const uint8_t mac[6], const button_packet_t *packet);

/** Периодическая работа (авто-перезарядка раунда); вызывать раз в ~10 мс. */
void quiz_poll(void);

/**
 * @brief Время последнего принятого нажатия от старта раунда, мкс.
 *
 * Используется для показа результата в браузере (wire.c) - событие callback-а
 * приходит сразу после обновления этого значения.
 */
int64_t quiz_last_dt_us(void);


/** Напечатать состояние раунда и победителя. */
void quiz_print_status(void);

/** Напечатать таблицу игроков P1..P4 (MAC + откуда взят номер). */
void quiz_print_players(void);

/**
 * @brief MAC игрока.
 *
 * @param player Номер игрока (0..QUIZ_MAX_PLAYERS-1).
 * @param mac    [out] MAC-адрес.
 * @return false, если слот пуст.
 */
bool quiz_player_mac(int player, uint8_t mac[6]);
