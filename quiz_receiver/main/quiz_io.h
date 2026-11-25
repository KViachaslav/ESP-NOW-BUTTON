/**
 * @file quiz_io.h
 * @brief «Железо» квиз-приёмника: LED игроков, пищалка, кнопка нового раунда
 *        и консольные команды.
 *
 * Модуль работает без блокировок в контексте Wi-Fi задачи: события от quiz.c
 * только ставят импульс в очередь пищалки и переключают GPIO.
 */

#pragma once

#include "quiz.h"

/** Настроить GPIO и создать очередь пищалки (до quiz_arm()). */
void quiz_io_init(void);

/** Запустить задачи: пищалка, кнопка/авто-раунд, консоль. */
void quiz_io_start_tasks(void);

/** Callback событий раунда - передаётся в quiz_init(). */
void quiz_io_on_event(quiz_event_t event, int player);

/** Погасить все LED игроков. */
void quiz_io_leds_off(void);
