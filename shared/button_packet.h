/**
 * @file button_packet.h
 * @brief Общий формат ESP-NOW пакета между Button Node (ESP32-C3) и Receiver (ESP32-S3).
 *
 * Пакет передаётся "как есть" (packed struct), поэтому обе прошивки обязаны
 * использовать этот файл и одинаковую версию протокола (BUTTON_PACKET_VERSION).
 *
 * Раскладка пакета (17 байт, little-endian):
 *  смещение | размер | поле
 *  ---------+--------+------------------------------------------
 *      0    |   1    | magic        (BUTTON_PACKET_MAGIC)
 *      1    |   1    | version      (BUTTON_PACKET_VERSION)
 *      2    |   6    | device_id    (MAC-адрес кнопки, STA)
 *      8    |   1    | event        (button_event_t)
 *      9    |   2    | seq          (счётчик пакетов, uint16)
 *     11    |   2    | battery_mv   (напряжение батареи, мВ)
 *     13    |   2    | press_age_ms (сколько мс прошло от старта прошивки
 *                    |               до отправки ЭТОГО кадра, см. ниже)
 *     15    |   2    | crc          (CRC16-CCITT-FALSE по байтам 0..14)
 *
 * press_age_ms нужен, чтобы упорядочить близкие по времени нажатия разных
 * кнопок. Узел просыпается из deep sleep и доходит до отправки за разное время
 * (ROM/загрузчик, подъём Wi-Fi, прогрев PHY, повторы при потере ACK), поэтому
 * порядок прилёта кадров не равен порядку нажатий. Приёмник считает
 *      t_press = t_arrival - press_age_ms * 1000   (на своих часах)
 * и выбирает победителя по минимальному t_press. Поле пересчитывается перед
 * каждой попыткой отправки, поэтому оценка не зависит от номера попытки.
 * Значение 0 означает "отправитель не заполняет поле" (диагностические режимы):
 * приёмник считает, что нажатие произошло в момент приёма.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Идентификатор пакета протокола (защита от мусора в эфире). */
#define BUTTON_PACKET_MAGIC 0xB7u

/**
 * @brief Версия протокола.
 *
 * v2 добавила поле press_age_ms (упорядочивание близких нажатий). Прошивки
 * кнопок и приёмника должны быть одной версии: пакеты другой версии
 * отбрасываются как невалидные.
 */
#define BUTTON_PACKET_VERSION 2u

/** Максимальный допустимый размер ESP-NOW пакета (ограничение ESP-IDF - 250 байт). */
#define BUTTON_PACKET_MAX_LEN 250u

/** Размер MAC-адреса в байтах. */
#define BUTTON_MAC_LEN 6u

/**
 * @brief Тип события кнопки.
 *
 * Сейчас используется только PRESS; RELEASE/LONG_PRESS зарезервированы под
 * будущее расширение (Receiver их принимает и логирует, но клавишу не эмулирует).
 */
typedef enum {
    BUTTON_EVENT_PRESS = 0,
    BUTTON_EVENT_RELEASE = 1,
    BUTTON_EVENT_LONG_PRESS = 2,
} button_event_t;

/**
 * @brief Пакет кнопки (wire-format).
 *
 * @note Структура packed, чтобы раскладка не зависела от компилятора/архитектуры
 *       (C3 - RISC-V, S3 - Xtensa) и от выравнивания полей.
 */
typedef struct __attribute__((packed)) {
    uint8_t magic;
    uint8_t version;
    uint8_t device_id[BUTTON_MAC_LEN];
    uint8_t event;      /* button_event_t */
    uint16_t seq;
    uint16_t battery_mv;
    uint16_t press_age_ms; /* мс от старта прошивки узла до этого кадра */
    uint16_t crc;
} button_packet_t;

/** Смещение поля crc (CRC считается по всем байтам до него). */
#define BUTTON_PACKET_CRC_OFFSET offsetof(button_packet_t, crc)

_Static_assert(sizeof(button_packet_t) <= BUTTON_PACKET_MAX_LEN,
               "button_packet_t превышает лимит ESP-NOW (250 байт)");

/* Раскладка в комментарии выше должна совпадать с реальной: обе прошивки
 * собираются из этого заголовка, но проверка ловит случайное поле/выравнивание. */
_Static_assert(sizeof(button_packet_t) == 17u, "wire-format v2 должен быть ровно 17 байт");
_Static_assert(BUTTON_PACKET_CRC_OFFSET == 15u, "crc должен идти последним полем");

/**
 * @brief CRC16-CCITT-FALSE (poly 0x1021, init 0xFFFF, без финального XOR).
 *
 * Дёшево считается и на C3, и на S3; детерминирован для обеих архитектур.
 */
static inline uint16_t button_packet_crc16(const void *data, size_t len)
{
    const uint8_t *bytes = (const uint8_t *)data;
    uint16_t crc = 0xFFFFu;

    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)((uint16_t)bytes[i] << 8);
        for (int bit = 0; bit < 8; bit++) {
            if (crc & 0x8000u) {
                crc = (uint16_t)((crc << 1) ^ 0x1021u);
            } else {
                crc = (uint16_t)(crc << 1);
            }
        }
    }
    return crc;
}

/**
 * @brief Заполнить служебные поля (magic/version/crc) перед отправкой.
 */
static inline void button_packet_seal(button_packet_t *packet)
{
    packet->magic = (uint8_t)BUTTON_PACKET_MAGIC;
    packet->version = (uint8_t)BUTTON_PACKET_VERSION;
    packet->crc = button_packet_crc16(packet, BUTTON_PACKET_CRC_OFFSET);
}

/**
 * @brief Проверить magic/version и CRC16 принятого пакета.
 *
 * @return true, если пакет целый и принадлежит текущей версии протокола.
 */
static inline bool button_packet_validate(const button_packet_t *packet)
{
    if (packet->magic != (uint8_t)BUTTON_PACKET_MAGIC ||
        packet->version != (uint8_t)BUTTON_PACKET_VERSION) {
        return false;
    }
    return packet->crc == button_packet_crc16(packet, BUTTON_PACKET_CRC_OFFSET);
}

/**
 * @brief Человекочитаемое имя события (для логов).
 */
static inline const char *button_event_name(uint8_t event)
{
    switch (event) {
    case BUTTON_EVENT_PRESS:
        return "PRESS";
    case BUTTON_EVENT_RELEASE:
        return "RELEASE";
    case BUTTON_EVENT_LONG_PRESS:
        return "LONG_PRESS";
    default:
        return "UNKNOWN";
    }
}

#ifdef __cplusplus
}
#endif
