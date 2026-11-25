/**
 * @file quiz.c
 * @brief Арбитраж «кто первый» для квиз-приёмника.
 *
 * Состояние защищено мьютексом: нажатия приходят из задачи Wi-Fi, а сброс
 * раунда - из задачи кнопки/консоли. Внутри мьютекса нет блокирующих вызовов
 * (только логи и memcpy), callback вызывается уже после разблокировки.
 */

#include "quiz.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"

static const char *TAG = "quiz";

/** Как часто можно сообщать о «чужих» пакетах (антиспам пищалки и лога). */
#define QUIZ_UNKNOWN_REPORT_US (2 * 1000 * 1000)

/** Слот игрока. */
typedef struct {
    uint8_t mac[BUTTON_MAC_LEN];
    bool used;
    bool from_config; /**< MAC взят из CONFIG_QUIZ_PLAYER_MACS (а не выучен) */
    bool has_last;    /**< есть ли last_seq/last_us */
    uint16_t last_seq;
    int64_t last_us;
} quiz_player_t;

/** Порядок нажатий внутри раунда. */
typedef struct {
    int player;
    int64_t dt_us; /**< время от старта раунда */
} quiz_order_t;

static quiz_player_t s_players[QUIZ_MAX_PLAYERS];
static quiz_order_t s_order[QUIZ_MAX_PLAYERS];
static size_t s_order_count;
static bool s_armed;
static bool s_round_started;
static int64_t s_armed_us;
static int s_winner = -1;
static int64_t s_last_unknown_us;
static int64_t s_last_dt_us;
static quiz_event_cb_t s_cb;
static SemaphoreHandle_t s_lock;

static inline void quiz_lock(void)
{
    if (s_lock != NULL) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
}

static inline void quiz_unlock(void)
{
    if (s_lock != NULL) {
        xSemaphoreGive(s_lock);
    }
}

/**
 * @brief Разобрать строку "AA:BB:CC:DD:EE:FF" в массив из 6 байт.
 *
 * Broadcast и нулевой MAC отвергаются: это признак незаполненного конфига.
 */
static bool parse_mac(const char *text, uint8_t out[BUTTON_MAC_LEN])
{
    unsigned int values[BUTTON_MAC_LEN] = {0};

    if (text == NULL) {
        return false;
    }
    if (sscanf(text, "%x:%x:%x:%x:%x:%x", &values[0], &values[1], &values[2], &values[3],
               &values[4], &values[5]) != (int)BUTTON_MAC_LEN) {
        return false;
    }

    bool all_ff = true;
    bool all_zero = true;
    for (int i = 0; i < BUTTON_MAC_LEN; i++) {
        if (values[i] > 0xFFu) {
            return false;
        }
        out[i] = (uint8_t)values[i];
        all_ff = all_ff && (out[i] == 0xFFu);
        all_zero = all_zero && (out[i] == 0x00u);
    }
    return !all_ff && !all_zero;
}

/**
 * @brief Разобрать CONFIG_QUIZ_PLAYER_MACS в s_players (P1..P4 по порядку).
 */
static void quiz_load_players(void)
{
    const char *cursor = CONFIG_QUIZ_PLAYER_MACS;
    int index = 0;

    memset(s_players, 0, sizeof(s_players));

    while ((cursor != NULL) && (*cursor != '\0') && (index < QUIZ_MAX_PLAYERS)) {
        char token[24];
        size_t len = 0;

        /* Пропускаем разделители и пробелы. */
        while ((*cursor == ' ') || (*cursor == '\t') || (*cursor == ',') || (*cursor == ';') ||
               (*cursor == '|')) {
            cursor++;
        }
        if (*cursor == '\0') {
            break;
        }

        while ((cursor[len] != '\0') && (cursor[len] != ',') && (cursor[len] != ';') &&
               (cursor[len] != '|') && (cursor[len] != ' ') && (cursor[len] != '\t')) {
            len++;
        }
        if ((len == 0) || (len >= sizeof(token))) {
            ESP_LOGE(TAG, "bad entry #%d in CONFIG_QUIZ_PLAYER_MACS", index + 1);
            cursor += len;
            continue;
        }
        memcpy(token, cursor, len);
        token[len] = '\0';
        cursor += len;

        uint8_t mac[BUTTON_MAC_LEN];
        if (!parse_mac(token, mac)) {
            ESP_LOGE(TAG, "invalid MAC '%s' (expected AA:BB:CC:DD:EE:FF)", token);
            continue;
        }

        bool duplicate = false;
        for (int i = 0; i < index; i++) {
            if (memcmp(s_players[i].mac, mac, BUTTON_MAC_LEN) == 0) {
                duplicate = true;
            }
        }
        if (duplicate) {
            ESP_LOGW(TAG, "duplicate MAC '%s' ignored", token);
            continue;
        }

        memcpy(s_players[index].mac, mac, BUTTON_MAC_LEN);
        s_players[index].used = true;
        s_players[index].from_config = true;
        ESP_LOGI(TAG, "player P%d = " MACSTR, index + 1, MAC2STR(mac));
        index++;
    }

    if (index == 0) {
        ESP_LOGW(TAG, "no player MACs in config: learn mode, P1..P%d assigned on first press",
                 QUIZ_MAX_PLAYERS);
    }
}

/** Найти игрока по MAC (-1 = не найден). */
static int quiz_find(const uint8_t mac[BUTTON_MAC_LEN])
{
    for (int i = 0; i < QUIZ_MAX_PLAYERS; i++) {
        if (s_players[i].used && (memcmp(s_players[i].mac, mac, BUTTON_MAC_LEN) == 0)) {
            return i;
        }
    }
    return -1;
}

/** Назначить неизвестному MAC первый свободный номер (если режим обучения включён). */
static int quiz_learn(const uint8_t mac[BUTTON_MAC_LEN])
{
#if CONFIG_QUIZ_ACCEPT_UNKNOWN_MACS
    for (int i = 0; i < QUIZ_MAX_PLAYERS; i++) {
        if (!s_players[i].used) {
            memcpy(s_players[i].mac, mac, BUTTON_MAC_LEN);
            s_players[i].used = true;
            s_players[i].from_config = false;
            ESP_LOGI(TAG,
                     "learned P%d = " MACSTR
                     " (to keep numbering after reboot add it to CONFIG_QUIZ_PLAYER_MACS)",
                     i + 1, MAC2STR(mac));
            return i;
        }
    }
    ESP_LOGW(TAG, "all %u slots are used: press from " MACSTR " ignored", (unsigned)QUIZ_MAX_PLAYERS,
             MAC2STR(mac));
    return -1;
#else
    (void)mac;
    return -1;
#endif
}

/** Напечатать протокол текущего/прошлого раунда (вызывать под мьютексом). */
static void quiz_print_round_result_locked(void)
{
    if (s_order_count == 0) {
        return;
    }

    ESP_LOGI(TAG, "round result, %u press(es):", (unsigned)s_order_count);
    for (size_t i = 0; i < s_order_count; i++) {
        ESP_LOGI(TAG, "  #%u P%d  +%.3f s", (unsigned)(i + 1), s_order[i].player + 1,
                 (double)s_order[i].dt_us / 1000000.0);
    }
}

void quiz_init(quiz_event_cb_t cb)
{
    s_cb = cb;

    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL) {
            ESP_LOGE(TAG, "failed to create state mutex");
        }
    }

    quiz_lock();
    s_armed = false;
    s_round_started = false;
    s_armed_us = 0;
    s_winner = -1;
    s_order_count = 0;
    s_last_unknown_us = 0;
    s_last_dt_us = 0;
    memset(s_order, 0, sizeof(s_order));
    quiz_load_players();
    quiz_unlock();

    ESP_LOGI(TAG, "quiz logic ready: %d player slot(s)", QUIZ_MAX_PLAYERS);
}

void quiz_arm(const char *reason)
{
    const char *why = (reason != NULL) ? reason : "manual";

    quiz_lock();
    quiz_print_round_result_locked();
    s_armed = true;
    s_round_started = true;
    s_armed_us = esp_timer_get_time();
    s_winner = -1;
    s_order_count = 0;
    s_last_dt_us = 0;
    quiz_unlock();

    ESP_LOGI(TAG, "round ARMED (%s): waiting for the first press", why);

    if (s_cb != NULL) {
        s_cb(QUIZ_EVENT_ARMED, -1);
    }
}

bool quiz_is_armed(void)
{
    quiz_lock();
    const bool armed = s_armed;
    quiz_unlock();
    return armed;
}

int quiz_winner(void)
{
    quiz_lock();
    const int winner = s_winner;
    quiz_unlock();
    return winner;
}

void quiz_on_press(const uint8_t mac[BUTTON_MAC_LEN], const button_packet_t *packet)
{
    if ((mac == NULL) || (packet == NULL)) {
        return;
    }

    const int64_t now_us = esp_timer_get_time();
    bool learned = false;
    bool report_unknown = false;
    quiz_event_t event = QUIZ_EVENT_LATE;
    int event_player = -1;

    quiz_lock();

    int player = quiz_find(mac);
    if (player < 0) {
        player = quiz_learn(mac);
        learned = (player >= 0);
    }
    if (player < 0) {
        if ((now_us - s_last_unknown_us) >= QUIZ_UNKNOWN_REPORT_US) {
            s_last_unknown_us = now_us;
            report_unknown = true;
        }
        quiz_unlock();

        if (report_unknown) {
            ESP_LOGW(TAG, "press from unknown " MACSTR " ignored (add it to CONFIG_QUIZ_PLAYER_MACS)",
                     MAC2STR(mac));
            if (s_cb != NULL) {
                s_cb(QUIZ_EVENT_UNKNOWN, -1);
            }
        }
        return;
    }

    quiz_player_t *p = &s_players[player];

    /* Узел повторяет отправку с тем же seq - это не новое нажатие. */
    if (p->has_last && (p->last_seq == packet->seq) &&
        ((now_us - p->last_us) < ((int64_t)CONFIG_QUIZ_DEDUP_MS * 1000))) {
        quiz_unlock();
        ESP_LOGD(TAG, "duplicate seq=%u from P%d ignored", (unsigned)packet->seq, player + 1);
        return;
    }
    p->has_last = true;
    p->last_seq = packet->seq;
    p->last_us = now_us;

    const int64_t dt_us = s_round_started ? (now_us - s_armed_us) : 0;
    s_last_dt_us = dt_us;

    if (s_order_count < QUIZ_MAX_PLAYERS) {
        s_order[s_order_count].player = player;
        s_order[s_order_count].dt_us = dt_us;
        s_order_count++;
    }

    if (s_armed) {
        s_armed = false;
        s_winner = player;
        event = QUIZ_EVENT_WINNER;
        event_player = player;
        ESP_LOGI(TAG, ">>> WINNER P%d <<<  +%.3f s (seq=%u, battery=%u mV)", player + 1,
                 (double)dt_us / 1000000.0, (unsigned)packet->seq, (unsigned)packet->battery_mv);
    } else if (s_winner >= 0) {
        event = QUIZ_EVENT_LATE;
        event_player = player;
        ESP_LOGI(TAG, "P%d pressed too late: +%.3f s (winner P%d)", player + 1,
                 (double)dt_us / 1000000.0, s_winner + 1);
    } else {
        event = QUIZ_EVENT_LATE;
        ESP_LOGW(TAG, "round is not armed: P%d press ignored", player + 1);
    }

    quiz_unlock();

    if (learned && (s_cb != NULL)) {
        s_cb(QUIZ_EVENT_LEARNED, player);
    }
    if (s_cb != NULL) {
        s_cb(event, event_player);
    }
}

void quiz_poll(void)
{
#if CONFIG_QUIZ_AUTO_REARM_MS > 0
    bool need_arm = false;

    quiz_lock();
    if (!s_armed && (s_winner >= 0) &&
        ((esp_timer_get_time() - s_armed_us) >= ((int64_t)CONFIG_QUIZ_AUTO_REARM_MS * 1000))) {
        need_arm = true;
    }
    quiz_unlock();

    if (need_arm) {
        quiz_arm("auto");
    }
#endif
}

bool quiz_player_mac(int player, uint8_t mac[BUTTON_MAC_LEN])
{
    if ((mac == NULL) || (player < 0) || (player >= QUIZ_MAX_PLAYERS)) {
        return false;
    }

    quiz_lock();
    const bool used = s_players[player].used;
    if (used) {
        memcpy(mac, s_players[player].mac, BUTTON_MAC_LEN);
    }
    quiz_unlock();

    return used;
}

void quiz_print_players(void)
{
    quiz_lock();
    for (int i = 0; i < QUIZ_MAX_PLAYERS; i++) {
        if (s_players[i].used) {
            ESP_LOGI(TAG, "  P%d: " MACSTR " (%s)", i + 1, MAC2STR(s_players[i].mac),
                     s_players[i].from_config ? "config" : "learned");
        } else {
            ESP_LOGI(TAG, "  P%d: empty", i + 1);
        }
    }
    quiz_unlock();
}

void quiz_print_status(void)
{
    quiz_lock();

    if (s_armed) {
        ESP_LOGI(TAG, "state: ARMED, %.3f s waiting for the first press",
                 (double)(esp_timer_get_time() - s_armed_us) / 1000000.0);
    } else if (s_winner >= 0) {
        ESP_LOGI(TAG, "state: LOCKED, winner P%d, %u press(es) in round", s_winner + 1,
                 (unsigned)s_order_count);
    } else {
        ESP_LOGI(TAG, "state: IDLE (press 'r' + Enter or the reset button to start a round)");
    }

    quiz_unlock();
}

int64_t quiz_last_dt_us(void)
{
    quiz_lock();
    const int64_t dt_us = s_last_dt_us;
    quiz_unlock();
    return dt_us;
}
