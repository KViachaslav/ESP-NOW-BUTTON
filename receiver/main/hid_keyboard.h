/**
 * @file hid_keyboard.h
 * @brief USB HID клавиатура на ESP32-S3 (TinyUSB / esp_tinyusb v2).
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/** Установить TinyUSB и запустить задачу отправки HID-отчётов. */
esp_err_t hid_keyboard_init(void);

/** Подключена ли клавиатура к USB-хосту (tud_mounted). */
bool hid_keyboard_is_mounted(void);

/**
 * @brief Поставить нажатие клавиши в очередь.
 *
 * Задача HID отправит report с нажатой клавишей, подождёт 15 мс и отправит
 * report с отпущенной. Функция не блокирует вызывающего (вызывается из
 * ESP-NOW callback).
 *
 * @param keycode HID usage ID (например HID_KEY_Q).
 */
esp_err_t hid_keyboard_send_key(uint8_t keycode);
