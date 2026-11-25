/**
 * @file wire.c
 * @brief Печать машиночитаемых строк "#QUIZ {...}" для веб-интерфейса.
 *
 * Почему отдельный префикс, а не только ESP_LOG: браузер читает тот же поток,
 * где идут логи (цвета/таймстампы), поэтому JS берёт только строки с префиксом.
 * Внутри JSON только целые числа (dt_ms в миллисекундах), без плавающей точки:
 * так вывод не зависит от поддержки %f в newlib.
 */

#include "wire.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"

static const char *TAG = "wire";

/** Номер раунда (для браузера): увеличивается на каждом ARMED. */
static unsigned s_round;

/** "AA:BB:CC:DD:EE:FF" в буфер не меньше 18 байт. */
static void mac_to_str(const uint8_t mac[6], char out[18])
{
    (void)snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4],
                   mac[5]);
}

void wire_init(void)
{
    s_round = 0;
    ESP_LOGI(TAG, "web interface lines start with \"%s\" (see quiz_receiver/web)", WIRE_PREFIX);
}

void wire_hello(const uint8_t receiver_mac[6])
{
    char mac[18];
    char players[128] = "[";
    mac_to_str(receiver_mac, mac);

    for (int i = 0; i < QUIZ_MAX_PLAYERS; i++) {
        uint8_t player_mac[BUTTON_MAC_LEN];
        char entry[24];

        if (quiz_player_mac(i, player_mac)) {
            char player_mac_str[18];
            mac_to_str(player_mac, player_mac_str);
            (void)snprintf(entry, sizeof(entry), "%s\"%s\"", (i == 0) ? "" : ",", player_mac_str);
        } else {
            (void)snprintf(entry, sizeof(entry), "%snull", (i == 0) ? "" : ",");
        }
        strncat(players, entry, sizeof(players) - strlen(players) - 1);
    }
    strncat(players, "]", sizeof(players) - strlen(players) - 1);

    printf(WIRE_PREFIX
           "{\"ev\":\"hello\",\"fw\":\"quiz-rx\",\"ver\":1,\"ch\":%d,\"mac\":\"%s\","
           "\"players\":%s,\"auto_rearm_ms\":%d,\"buzzer_gpio\":%d,\"led_gpios\":[%d,%d,%d,%d]}\n",
           CONFIG_QUIZ_WIFI_CHANNEL, mac, players, CONFIG_QUIZ_AUTO_REARM_MS,
           CONFIG_QUIZ_BUZZER_GPIO, CONFIG_QUIZ_LED_P1_GPIO, CONFIG_QUIZ_LED_P2_GPIO,
           CONFIG_QUIZ_LED_P3_GPIO, CONFIG_QUIZ_LED_P4_GPIO);
    fflush(stdout);
}

void wire_event(quiz_event_t event, int player)
{
    const int64_t dt_us = quiz_last_dt_us();
    const long dt_ms = (long)((dt_us > 0) ? (dt_us / 1000) : 0);

    switch (event) {
    case QUIZ_EVENT_ARMED:
        s_round++;
        printf(WIRE_PREFIX "{\"ev\":\"armed\",\"round\":%u}\n", s_round);
        break;
    case QUIZ_EVENT_WINNER:
        printf(WIRE_PREFIX "{\"ev\":\"win\",\"p\":%d,\"dt_ms\":%ld}\n", player + 1, dt_ms);
        break;
    case QUIZ_EVENT_LATE:
        printf(WIRE_PREFIX "{\"ev\":\"late\",\"p\":%d,\"dt_ms\":%ld}\n", player + 1, dt_ms);
        break;
    case QUIZ_EVENT_LEARNED:
        printf(WIRE_PREFIX "{\"ev\":\"learned\",\"p\":%d}\n", player + 1);
        break;
    case QUIZ_EVENT_UNKNOWN:
        printf(WIRE_PREFIX "{\"ev\":\"unknown\"}\n");
        break;
    default:
        return;
    }

    fflush(stdout);
}
