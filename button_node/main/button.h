/**
 * @file button.h
 * @brief Кнопка на GPIO (GPIO0 по умолчанию) с внутренней подтяжкой к питанию.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/** Настроить GPIO кнопки как вход с внутренней подтяжкой вверх (GPIO_PULLUP_ONLY). */
esp_err_t button_init(void);

/** true, если кнопка нажата (низкий уровень на GPIO). */
bool button_is_pressed(void);

/**
 * @brief Антидребезг после пробуждения.
 *
 * Сначала проверяет, что кнопка нажата сразу после пробуждения, затем ждёт
 * @p debounce_ms и ещё несколько раз подтверждает, что уровень стабильно низкий.
 * Если в любой момент кнопка отпущена - возвращает false (ложное пробуждение).
 */
bool button_wait_stable_press(uint32_t debounce_ms);
