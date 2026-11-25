/**
 * @file wire.h
 * @brief Машиночитаемый вывод для веб-интерфейса (Web Serial API).
 *
 * В stdout (USB-Serial/JTAG или UART0) печатаются строки вида:
 *   #QUIZ {"ev":"win","p":2,"dt_ms":1234}
 *
 * Обычные логи ESP_LOG идут в тот же поток, поэтому JS фильтрует строки по
 * префиксу "#QUIZ ". Формат стабилен: JSON в одну строку, целые миллисекунды
 * (без float, чтобы не зависеть от поддержки %f в newlib).
 */

#pragma once

#include <stdint.h>

#include "quiz.h"

/** Префикс служебных строк (его же ищет web/app.js). */
#define WIRE_PREFIX "#QUIZ "

/** Настроить вывод (вызывать один раз при старте). */
void wire_init(void);

/**
 * @brief Сообщить браузеру параметры приёмника: MAC, канал, список игроков.
 *
 * @param receiver_mac MAC STA-интерфейса приёмника (6 байт).
 */
void wire_hello(const uint8_t receiver_mac[6]);

/**
 * @brief Превратить событие раунда в строку JSON для браузера.
 *
 * Вызывается из callback-а quiz.c (контекст Wi-Fi задачи): только printf+fflush.
 */
void wire_event(quiz_event_t event, int player);
