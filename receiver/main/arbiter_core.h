/**
 * @file arbiter_core.h
 * @brief Чистая логика арбитража близких по времени нажатий (без FreeRTOS/ESP-IDF).
 *
 * Задача: из пакетов, прилетевших почти одновременно, выбрать тот, который был
 * нажат раньше всех. Приёмник не знает момент нажатия напрямую, но узел
 * сообщает press_age_ms (сколько прошло от старта его прошивки до отправки
 * кадра), поэтому
 *
 *     t_press = t_arrival - press_age_ms * 1000        (часы приёмника)
 *
 * Для всех кнопок это одна и та же шкала с точностью до разброса ROM-загрузчика
 * (он у одинаковых плат с одинаковой прошивкой почти постоянный). Порядок
 * прилёта кадров при этом может быть любым: узел с более поздним нажатием
 * может отправить пакет раньше соседа.
 *
 * Схема работы:
 *   1. первый принятый кадр открывает окно ARB window_ms;
 *   2. пока окно открыто, собираются кандидаты (по одному на устройство),
 *      времена нажатия уточняются по повторам;
 *   3. по закрытии окна кандидаты сортируются по t_press, первый - победитель;
 *   4. в режиме first_wins раунд переходит в LOCKED: остальные нажатия
 *      игнорируются до arb_core_arm() (следующий раунд).
 *
 * Модуль намеренно не использует мьютексы, задачи и esp_timer: всё время
 * передаётся параметром now_us/rx_us. Обёртка с задачей - arbiter.c.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "button_packet.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Сколько кандидатов можно собрать в одном окне (10 кнопок + запас). */
#define ARB_CORE_MAX_CANDIDATES 32

/** Кандидат на победу в раунде. */
typedef struct {
    uint8_t mac[BUTTON_MAC_LEN];
    uint16_t seq;
    uint16_t battery_mv; /**< напряжение батареи из пакета (для логов) */
    int64_t press_us;    /**< оценка момента нажатия на часах приёмника */
    int64_t arrival_us;  /**< когда приёмник услышал первый кадр от этого узла */
    int8_t rssi;
} arb_core_candidate_t;

/** Результат arb_core_add(). */
typedef enum {
    /** Новый кандидат добавлен в текущее окно. */
    ARB_CORE_ADD_NEW = 0,
    /** Повтор уже принятого нажатия (тот же MAC и seq) - только уточнение времени. */
    ARB_CORE_ADD_DUPLICATE,
    /** Раунд уже закрыт (режим first_wins), нажатие проигнорировано. */
    ARB_CORE_ADD_LATE,
    /** Таблица кандидатов заполнена. */
    ARB_CORE_ADD_FULL,
} arb_core_add_t;

/** Фаза раунда. */
typedef enum {
    ARB_CORE_PHASE_COLLECTING = 0,
    ARB_CORE_PHASE_LOCKED,
} arb_core_phase_t;

/** Последний seq устройства (дедупликация повторов отправки). */
typedef struct {
    uint8_t mac[BUTTON_MAC_LEN];
    uint16_t seq;
    int64_t at_us;
    bool used;
} arb_core_dedup_t;

/** Состояние арбитража. */
typedef struct {
    /* Настройки (задаются arb_core_init). */
    int window_ms;   /**< длина окна сбора, мс (0 - решать сразу) */
    bool first_wins; /**< true - один победитель на раунд, остальные игнорируются */
    int auto_arm_ms; /**< автозапуск следующего раунда после победы, мс (0 - выкл) */
    int dedup_ms;    /**< окно подавления повторов (MAC, seq), мс */

    /* Состояние. */
    int round;                               /**< номер раунда (с 1) */
    arb_core_phase_t phase;                  /**< сейчас собираем или уже закрыто */
    arb_core_candidate_t cand[ARB_CORE_MAX_CANDIDATES];
    size_t count;
    int64_t deadline_us; /**< когда закрывать окно (для task-обёртки) */
    int64_t lock_us;     /**< когда раунд был закрыт (для auto_arm) */
    arb_core_dedup_t dedup[ARB_CORE_MAX_CANDIDATES];
} arb_core_t;

/**
 * @brief Инициализировать состояние: раунд начинается сразу (COLLECTING).
 *
 * @param window_ms   окно сбора кандидатов, мс.
 * @param first_wins  true - печатать только первое нажатие раунда.
 * @param auto_arm_ms автозапуск следующего раунда после победы, мс (0 - только
 *                    arb_core_arm()).
 * @param dedup_ms    окно подавления повторов (MAC, seq), мс.
 */
void arb_core_init(arb_core_t *core, int window_ms, bool first_wins, int auto_arm_ms, int dedup_ms);

/** Начать новый раунд: очистить кандидатов, снова собирать. */
void arb_core_arm(arb_core_t *core, int64_t now_us);

/**
 * @brief Принять пакет нажатия.
 *
 * @param mac     MAC отправителя (адрес ESP-NOW, а не device_id из пакета).
 * @param packet  Проверенный пакет: используются seq, press_age_ms, battery_mv.
 * @param rssi    Уровень сигнала (для логов).
 * @param rx_us   Время приёма кадра на часах приёмника.
 */
arb_core_add_t arb_core_add(arb_core_t *core, const uint8_t mac[BUTTON_MAC_LEN],
                            const button_packet_t *packet, int8_t rssi, int64_t rx_us);

/** Пора ли решать (окно закрылось и есть кандидаты). */
bool arb_core_decide_due(const arb_core_t *core, int64_t now_us);

/**
 * @brief Закрыть окно и получить кандидатов в порядке нажатия.
 *
 * В режиме first_wins раунд переходит в LOCKED, а список всё равно содержит
 * всех кандидатов окна (вызывающий печатает только out[0], остальным можно
 * назначить клавиши, чтобы нумерация шла по порядку нажатий).
 *
 * @return Количество кандидатов, записанных в @p out (0 - решать нечего).
 */
size_t arb_core_decide(arb_core_t *core, int64_t now_us, arb_core_candidate_t *out,
                       size_t max_out);

/** Пора автоматически начать новый раунд (LOCKED + auto_arm_ms). */
bool arb_core_auto_arm_due(const arb_core_t *core, int64_t now_us);

/**
 * @brief Абсолютное время следующего события для task-обёртки.
 *
 * @return Момент закрытия окна или автозапуска раунда; -1 - событий нет
 *         (можно ждать уведомления без таймаута).
 */
int64_t arb_core_next_event_us(const arb_core_t *core, int64_t now_us);

#ifdef __cplusplus
}
#endif
