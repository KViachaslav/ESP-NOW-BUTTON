/**
 * @file registry.h
 * @brief Реестр устройств: MAC кнопки -> назначенная клавиша (HID usage ID).
 *
 * Назначение клавиш идёт по очереди q,w,e,r,t,y,u,i,o,p,a,s,d,f,g,h,j,k,l,
 * z,x,c,v,b,n,m,1..0. Первое неизвестное устройство получает 'q', второе 'w' и т.д.
 * Таблица (до 32 устройств) сохраняется в NVS и переживает перезагрузку.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "nvs_store.h"

/** Значение, означающее "свободных клавиш/мест нет". */
#define REGISTRY_NO_KEY 0xFFu

/** Загрузить реестр из NVS (вызывать после nvs_store_init()). */
esp_err_t registry_init(void);

/**
 * @brief Найти устройство в реестре.
 *
 * @param mac     MAC кнопки.
 * @param keycode Сюда записывается назначенная HID-клавиша.
 * @return true, если устройство уже зарегистрировано.
 */
bool registry_lookup(const uint8_t mac[6], uint8_t *keycode);

/**
 * @brief Найти устройство или назначить ему следующую свободную клавишу.
 *
 * Назначение сразу сохраняется в NVS.
 *
 * @param mac            MAC кнопки.
 * @param newly_assigned true, если устройство было добавлено этим вызовом.
 * @return HID usage ID клавиши либо REGISTRY_NO_KEY (таблица заполнена).
 */
uint8_t registry_get_or_assign(const uint8_t mac[6], bool *newly_assigned);

/** Количество устройств в реестре. */
size_t registry_count(void);

/**
 * @brief Скопировать текущую таблицу (для команд UART).
 *
 * @return Количество записей, скопированных в @p out.
 */
size_t registry_snapshot(nvs_store_entry_t *out, size_t capacity);

/** Очистить реестр в RAM и NVS (команда RESET). */
esp_err_t registry_reset(void);

/** Символ назначенной клавиши для логов ('q', '1', '?' ...). */
char registry_key_char(uint8_t keycode);
