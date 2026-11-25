/**
 * @file nvs_store.h
 * @brief Хранение таблицы "device_id -> assigned_key" в NVS.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

/** Максимальное количество кнопок на один Receiver. */
#define NVS_STORE_MAX_DEVICES 32

/** Одна запись реестра: MAC кнопки + назначенная HID-клавиша (usage ID). */
typedef struct __attribute__((packed)) {
    uint8_t mac[6];
    uint8_t keycode;
} nvs_store_entry_t;

/** Инициализировать NVS (при повреждении - стереть и инициализировать заново). */
esp_err_t nvs_store_init(void);

/**
 * @brief Прочитать таблицу устройств из NVS.
 *
 * Отсутствие таблицы - не ошибка: возвращается ESP_OK и *count = 0.
 */
esp_err_t nvs_store_load(nvs_store_entry_t *entries, size_t capacity, size_t *count);

/** Сохранить таблицу устройств в NVS (атомарно в рамках одного ключа). */
esp_err_t nvs_store_save(const nvs_store_entry_t *entries, size_t count);

/** Удалить таблицу устройств из NVS. */
esp_err_t nvs_store_erase(void);
