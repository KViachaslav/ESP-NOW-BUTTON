/**
 * @file arbiter_core.c
 * @brief Чистая логика арбитража близких нажатий (см. arbiter_core.h).
 *
 * Здесь нет ни FreeRTOS, ни esp_timer: все времена приходят параметрами, поэтому
 * модуль собирается и проверяется обычным gcc (см. tools/test_arbiter_core.c).
 */

#include "arbiter_core.h"

#include <string.h>

/** Найти кандидата по MAC (-1 = нет). */
static int cand_find(const arb_core_t *core, const uint8_t mac[BUTTON_MAC_LEN])
{
    for (size_t i = 0; i < core->count; i++) {
        if (memcmp(core->cand[i].mac, mac, BUTTON_MAC_LEN) == 0) {
            return (int)i;
        }
    }
    return -1;
}

/** Найти запись дедупликации по MAC (-1 = нет). */
static int dedup_find(const arb_core_t *core, const uint8_t mac[BUTTON_MAC_LEN])
{
    for (size_t i = 0; i < ARB_CORE_MAX_CANDIDATES; i++) {
        if (core->dedup[i].used && memcmp(core->dedup[i].mac, mac, BUTTON_MAC_LEN) == 0) {
            return (int)i;
        }
    }
    return -1;
}

/**
 * @brief Запомнить последний seq устройства.
 *
 * Таблица фиксированного размера: если свободных слотов нет, вытесняется
 * самая старая запись. При 32 слотах и 10 кнопках вытеснение практически
 * невозможно.
 */
static void dedup_store(arb_core_t *core, const uint8_t mac[BUTTON_MAC_LEN], uint16_t seq,
                        int64_t at_us)
{
    int slot = dedup_find(core, mac);

    if (slot < 0) {
        slot = 0;
        for (size_t i = 0; i < ARB_CORE_MAX_CANDIDATES; i++) {
            if (!core->dedup[i].used) {
                slot = (int)i;
                break;
            }
            if (core->dedup[i].at_us < core->dedup[slot].at_us) {
                slot = (int)i;
            }
        }
    }

    memcpy(core->dedup[slot].mac, mac, BUTTON_MAC_LEN);
    core->dedup[slot].seq = seq;
    core->dedup[slot].at_us = at_us;
    core->dedup[slot].used = true;
}

/** Упорядочить кандидатов: сначала самое раннее нажатие. */
static void candidates_sort(arb_core_candidate_t *list, size_t count)
{
    for (size_t i = 1; i < count; i++) {
        const arb_core_candidate_t item = list[i];
        size_t j = i;

        while (j > 0) {
            const arb_core_candidate_t *prev = &list[j - 1];
            bool item_earlier;

            if (item.press_us != prev->press_us) {
                item_earlier = item.press_us < prev->press_us;
            } else if (item.arrival_us != prev->arrival_us) {
                /* Одинаковое время нажатия (точность press_age_ms = 1 мс):
                 * выигрывает тот, чей кадр пришёл раньше. */
                item_earlier = item.arrival_us < prev->arrival_us;
            } else {
                item_earlier = memcmp(item.mac, prev->mac, BUTTON_MAC_LEN) < 0;
            }

            if (!item_earlier) {
                break;
            }
            list[j] = *prev;
            j--;
        }
        list[j] = item;
    }
}


void arb_core_init(arb_core_t *core, int window_ms, bool first_wins, int auto_arm_ms, int dedup_ms)
{
    if (core == NULL) {
        return;
    }

    memset(core, 0, sizeof(*core));
    core->window_ms = (window_ms > 0) ? window_ms : 0;
    core->first_wins = first_wins;
    core->auto_arm_ms = (auto_arm_ms > 0) ? auto_arm_ms : 0;
    core->dedup_ms = (dedup_ms > 0) ? dedup_ms : 0;
    core->round = 1; /* раунды нумеруются с 1, приём открыт сразу */
    core->phase = ARB_CORE_PHASE_COLLECTING;
    core->deadline_us = 0;
    core->lock_us = 0;
}

void arb_core_arm(arb_core_t *core, int64_t now_us)
{
    if (core == NULL) {
        return;
    }

    core->round++;
    core->phase = ARB_CORE_PHASE_COLLECTING;
    core->count = 0;
    core->deadline_us = 0;
    core->lock_us = now_us;
    memset(core->cand, 0, sizeof(core->cand));
}

arb_core_add_t arb_core_add(arb_core_t *core, const uint8_t mac[BUTTON_MAC_LEN],
                            const button_packet_t *packet, int8_t rssi, int64_t rx_us)
{
    if ((core == NULL) || (mac == NULL) || (packet == NULL)) {
        return ARB_CORE_ADD_FULL;
    }

    const uint16_t seq = packet->seq;
    /* press_age_ms = 0: отправитель не заполняет поле (диагностика) - считаем,
     * что нажатие произошло в момент приёма кадра. */
    const int64_t press_us = rx_us - (int64_t)packet->press_age_ms * 1000;

    /* 1. Повтор отправки того же нажатия (узел не получил ACK и переслал кадр). */
    const int dedup = dedup_find(core, mac);
    if ((dedup >= 0) && (core->dedup[dedup].seq == seq) &&
        ((rx_us - core->dedup[dedup].at_us) < (int64_t)core->dedup_ms * 1000)) {
        core->dedup[dedup].at_us = rx_us;

        const int index = cand_find(core, mac);
        if ((index >= 0) && (press_us < core->cand[index].press_us)) {
            core->cand[index].press_us = press_us;
        }
        return ARB_CORE_ADD_DUPLICATE;
    }

    dedup_store(core, mac, seq, rx_us);

    if (core->phase == ARB_CORE_PHASE_LOCKED) {
        return ARB_CORE_ADD_LATE;
    }

    /* 2. Второй пакет того же устройства в окне (другой seq) - это уже другое
     *    нажатие той же кнопки; второй символ печатать не нужно. */
    const int index = cand_find(core, mac);
    if (index >= 0) {
        if (press_us < core->cand[index].press_us) {
            core->cand[index].press_us = press_us;
        }
        return ARB_CORE_ADD_DUPLICATE;
    }

    if (core->count >= ARB_CORE_MAX_CANDIDATES) {
        return ARB_CORE_ADD_FULL;
    }

    arb_core_candidate_t *candidate = &core->cand[core->count];
    memcpy(candidate->mac, mac, BUTTON_MAC_LEN);
    candidate->seq = seq;
    candidate->battery_mv = packet->battery_mv;
    candidate->press_us = press_us;
    candidate->arrival_us = rx_us;
    candidate->rssi = rssi;
    core->count++;

    /* 3. Окно отсчитывается от ПЕРВОГО принятого кадра: повтор отправки у
     *    соседа может прийти на ARB window_ms позже, и его нужно успеть учесть
     *    (press_age_ms в повторе пересчитан, поэтому время нажатия верное). */
    if (core->count == 1) {
        core->deadline_us = rx_us + (int64_t)core->window_ms * 1000;
    }

    return ARB_CORE_ADD_NEW;
}

bool arb_core_decide_due(const arb_core_t *core, int64_t now_us)
{
    if ((core == NULL) || (core->count == 0)) {
        return false;
    }
    if (core->phase != ARB_CORE_PHASE_COLLECTING) {
        return false;
    }
    return now_us >= core->deadline_us;
}

size_t arb_core_decide(arb_core_t *core, int64_t now_us, arb_core_candidate_t *out,
                       size_t max_out)
{
    if ((core == NULL) || (out == NULL) || (core->count == 0)) {
        return 0;
    }

    const size_t count = (core->count < max_out) ? core->count : max_out;
    memcpy(out, core->cand, count * sizeof(out[0]));
    candidates_sort(out, count);

    core->count = 0;
    core->deadline_us = 0;
    memset(core->cand, 0, sizeof(core->cand));

    if (core->first_wins) {
        core->phase = ARB_CORE_PHASE_LOCKED;
        core->lock_us = now_us;
    }

    return count;
}

bool arb_core_auto_arm_due(const arb_core_t *core, int64_t now_us)
{
    if ((core == NULL) || (core->phase != ARB_CORE_PHASE_LOCKED)) {
        return false;
    }
    if (core->auto_arm_ms <= 0) {
        return false;
    }
    return now_us >= (core->lock_us + (int64_t)core->auto_arm_ms * 1000);
}

int64_t arb_core_next_event_us(const arb_core_t *core, int64_t now_us)
{
    /* now_us пока не нужен (все времена абсолютные), но остаётся в API,
     * чтобы вызывающий код не менялся, если появится относительный расчёт. */
    (void)now_us;

    if (core == NULL) {
        return -1;
    }
    if ((core->phase == ARB_CORE_PHASE_COLLECTING) && (core->count > 0)) {
        return core->deadline_us;
    }
    if ((core->phase == ARB_CORE_PHASE_LOCKED) && (core->auto_arm_ms > 0)) {
        return core->lock_us + (int64_t)core->auto_arm_ms * 1000;
    }
    return -1;
}
