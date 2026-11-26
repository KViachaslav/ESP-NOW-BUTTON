/**
 * @file arbiter.c
 * @brief Задача арбитража близких нажатий: окно сбора -> победитель по времени нажатия.
 */

#include "arbiter.h"

#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

static const char *TAG = "arbiter";

/** Стек задачи: реестр/NVS и логи вызываются из неё. */
#define ARBITER_TASK_STACK 5120

/** Приоритет задачи: ниже Wi-Fi (он не должен ждать), выше консоли. */
#define ARBITER_TASK_PRIO 6

/* CONFIG_RECEIVER_FIRST_WINS - опция типа bool: при выключенном значении
 * макрос не определён, поэтому в выражении его использовать нельзя. */
#if CONFIG_RECEIVER_FIRST_WINS
#define ARBITER_FIRST_WINS 1
#else
#define ARBITER_FIRST_WINS 0
#endif

static arb_core_t s_core;
static SemaphoreHandle_t s_lock;
static TaskHandle_t s_task;
static arbiter_candidate_cb_t s_cb;

/* Счётчики для STATUS (под мьютексом). */
static uint32_t s_accepted;
static uint32_t s_duplicates;
static uint32_t s_late;
static uint32_t s_full;

static inline void arbiter_lock(void)
{
    if (s_lock != NULL) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
}

static inline void arbiter_unlock(void)
{
    if (s_lock != NULL) {
        xSemaphoreGive(s_lock);
    }
}

/** Отдать кандидатов в порядке нажатия (вызывается без мьютекса). */
static void arbiter_emit(arb_core_candidate_t *list, size_t count)
{
    const arb_core_candidate_t *winner = &list[0];
    /* Целые миллисекунды: %f зависит от NEWLIB_NANO_FORMAT и в nano-режиме
     * печатается как пустая строка. */
    const long long winner_age_ms = (long long)((winner->arrival_us - winner->press_us) / 1000);

    ESP_LOGI(TAG, "round %d: %u press(es) in window, winner " MACSTR " (seq=%u, press %lld ms before 1st arrival)",
             arbiter_round(), (unsigned)count, MAC2STR(winner->mac), (unsigned)winner->seq,
             winner_age_ms);

    for (size_t i = 0; i < count; i++) {
        if (i > 0) {
            ESP_LOGI(TAG, "  candidate %u: " MACSTR " pressed %lld ms later than the winner (rssi=%d)",
                     (unsigned)(i + 1), MAC2STR(list[i].mac),
                     (long long)((list[i].press_us - winner->press_us) / 1000), (int)list[i].rssi);
        }
        if (s_cb != NULL) {
            s_cb(&list[i], i == 0);
        }
    }
}

/**
 * @brief Задача арбитража.
 *
 * Ждёт уведомления о новом кандидате (или таймаута до конца окна), закрывает
 * окно, отдаёт кандидатов в порядке нажатия и при необходимости взводит
 * следующий раунд автоматически.
 */
static void arbiter_task(void *arg)
{
    (void)arg;

    /* Буфер под кандидатов окна - статический (задача одна): 32 записи это
     * ~1.3 КБ, а стек нужен реестру и NVS при записи blob-а. */
    static arb_core_candidate_t chosen[ARB_CORE_MAX_CANDIDATES];

    for (;;) {
        const int64_t now_us = esp_timer_get_time();
        TickType_t wait_ticks = portMAX_DELAY;
        size_t chosen_count = 0;
        bool armed = false;
        int round = 0;

        arbiter_lock();
        const int64_t next_us = arb_core_next_event_us(&s_core, now_us);

        if ((next_us >= 0) && (now_us >= next_us)) {
            if (arb_core_decide_due(&s_core, now_us)) {
                chosen_count = arb_core_decide(&s_core, now_us, chosen, ARB_CORE_MAX_CANDIDATES);
            } else if (arb_core_auto_arm_due(&s_core, now_us)) {
                arb_core_arm(&s_core, now_us);
                armed = true;
            }
        } else if (next_us >= 0) {
            const uint32_t delta_ms = (uint32_t)((next_us - now_us + 999) / 1000);
            wait_ticks = pdMS_TO_TICKS(delta_ms);
            if (wait_ticks == 0) {
                wait_ticks = 1;
            }
        } else {
            /* Событие уже наступило, но решать нечего (окно закрыто) - не спим
             * вечно: проснёмся и проверим состояние снова. */
            wait_ticks = pdMS_TO_TICKS(10);
        }
        round = s_core.round;
        arbiter_unlock();

        if (armed) {
            ESP_LOGI(TAG, "round %d ARMED (auto): waiting for the first press", round);
            continue;
        }
        if (chosen_count > 0) {
            arbiter_emit(chosen, chosen_count);
            continue;
        }

        /* Уведомление придёт из arbiter_on_press(); таймаут - закрытие окна. */
        ulTaskNotifyTake(pdTRUE, wait_ticks);
    }
}

esp_err_t arbiter_init(arbiter_candidate_cb_t cb)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    s_cb = cb;

    arbiter_lock();
    /* arb_core_init открывает первый раунд (round = 1), поэтому arm() здесь не нужен. */
    arb_core_init(&s_core, CONFIG_RECEIVER_ARBITRATION_WINDOW_MS, ARBITER_FIRST_WINS,
                  CONFIG_RECEIVER_ROUND_AUTO_ARM_MS, CONFIG_RECEIVER_DEDUP_WINDOW_MS);
    s_accepted = s_duplicates = s_late = s_full = 0;
    arbiter_unlock();

    if (s_task == NULL) {
        const BaseType_t created =
            xTaskCreate(arbiter_task, "arbiter", ARBITER_TASK_STACK, NULL, ARBITER_TASK_PRIO,
                        &s_task);
        if (created != pdPASS) {
            s_task = NULL;
            return ESP_ERR_NO_MEM;
        }
    }

    ESP_LOGI(TAG,
             "arbiter ready: window=%d ms, first_wins=%d, auto_arm=%d ms, dedup=%d ms",
             CONFIG_RECEIVER_ARBITRATION_WINDOW_MS, ARBITER_FIRST_WINS,
             CONFIG_RECEIVER_ROUND_AUTO_ARM_MS, CONFIG_RECEIVER_DEDUP_WINDOW_MS);
    return ESP_OK;
}

void arbiter_on_press(const uint8_t mac[6], const button_packet_t *packet, int8_t rssi,
                      int64_t rx_us)
{
    if ((mac == NULL) || (packet == NULL)) {
        return;
    }

    arb_core_add_t result;

    /* Только быстрые операции: задача арбитража держит мьютекс на время выбора
     * победителя (микросекунды), а не на время печати клавиши. */
    arbiter_lock();
    result = arb_core_add(&s_core, mac, packet, rssi, rx_us);
    switch (result) {
    case ARB_CORE_ADD_NEW:
        s_accepted++;
        break;
    case ARB_CORE_ADD_DUPLICATE:
        s_duplicates++;
        break;
    case ARB_CORE_ADD_LATE:
        s_late++;
        break;
    case ARB_CORE_ADD_FULL:
    default:
        s_full++;
        break;
    }
    const int round = s_core.round;
    arbiter_unlock();

    if (result == ARB_CORE_ADD_NEW) {
        if (s_task != NULL) {
            xTaskNotifyGive(s_task);
        }
        return;
    }

    /* Повторы и опоздавшие нажатия - только в debug-лог: ESP_LOGI здесь
     * задержал бы приём следующих кадров на ~8 мс (UART 115200). */
    if (result == ARB_CORE_ADD_LATE) {
        ESP_LOGD(TAG, "press from " MACSTR " ignored: round %d is already closed", MAC2STR(mac),
                 round);
    }
}

void arbiter_arm(const char *reason)
{
    arbiter_lock();
    arb_core_arm(&s_core, esp_timer_get_time());
    const int round = s_core.round;
    arbiter_unlock();

    if (s_task != NULL) {
        xTaskNotifyGive(s_task);
    }
    ESP_LOGI(TAG, "round %d ARMED (%s): waiting for the first press", round,
             (reason != NULL) ? reason : "manual");
}

bool arbiter_is_locked(void)
{
    arbiter_lock();
    const bool locked = (s_core.phase == ARB_CORE_PHASE_LOCKED);
    arbiter_unlock();
    return locked;
}

int arbiter_round(void)
{
    arbiter_lock();
    const int round = s_core.round;
    arbiter_unlock();
    return round;
}

void arbiter_print_status(void)
{
    arbiter_lock();
    const int round = s_core.round;
    const bool locked = (s_core.phase == ARB_CORE_PHASE_LOCKED);
    const size_t pending = s_core.count;
    const uint32_t accepted = s_accepted;
    const uint32_t duplicates = s_duplicates;
    const uint32_t late = s_late;
    const uint32_t full = s_full;
    arbiter_unlock();

    ESP_LOGI(TAG, "arbitration  : round %d, %s, %u candidate(s) waiting", round,
             locked ? "closed (winner chosen)" : "collecting presses", (unsigned)pending);
    ESP_LOGI(TAG, "  window     : %d ms, first_wins=%d, auto_arm=%d ms, dedup=%d ms",
             CONFIG_RECEIVER_ARBITRATION_WINDOW_MS, ARBITER_FIRST_WINS,
             CONFIG_RECEIVER_ROUND_AUTO_ARM_MS, CONFIG_RECEIVER_DEDUP_WINDOW_MS);
    ESP_LOGI(TAG, "  packets    : %lu accepted, %lu duplicate(s), %lu late, %lu dropped",
             (unsigned long)accepted, (unsigned long)duplicates, (unsigned long)late,
             (unsigned long)full);
}

