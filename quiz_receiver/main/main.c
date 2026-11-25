/**
 * @file main.c
 * @brief Quiz Receiver (ESP32-C3): ESP-NOW -> «кто нажал первым».
 *
 * Отличия от receiver/ (ESP32-S3 + USB HID):
 *   - на ESP32-C3 нет USB-OTG, поэтому HID-клавиатура невозможна;
 *   - результат уходит в браузер строками "#QUIZ {json}" через USB-Serial/JTAG
 *     (web/index.html + Web Serial API) и дублируется LED + пищалкой.
 *
 * Сценарий: раунд ARMED -> первое нажатие = победитель -> раунд LOCKED ->
 * новый раунд по кнопке на QUIZ_RESET_GPIO, команде 'R' в консоли или
 * автоматически (QUIZ_AUTO_REARM_MS).
 */

#include <stdio.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "espnow_rx.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "quiz.h"
#include "quiz_io.h"
#include "wire.h"

static const char *TAG = "quiz_rx";

/** Callback ESP-NOW (контекст задачи Wi-Fi): все проверки уже сделаны. */
static void on_button_press(const uint8_t src[6], const button_packet_t *packet)
{
    quiz_on_press(src, packet);
}

/**
 * @brief Событие раунда -> железо (LED/пищалка) и строка для браузера.
 */
static void on_quiz_event(quiz_event_t event, int player)
{
    quiz_io_on_event(event, player);
    wire_event(event, player);
}

void app_main(void)
{
    ESP_LOGI(TAG, "==== ESP-NOW Quiz Receiver (ESP32-C3) ====");
    ESP_LOGI(TAG, "no USB HID on C3: results go to the web page (USB-Serial/JTAG), LED and buzzer");

    quiz_init(on_quiz_event);
    quiz_io_init();
    wire_init();

    esp_err_t err =
        espnow_rx_start(CONFIG_QUIZ_WIFI_CHANNEL, CONFIG_QUIZ_STA_MAC_OVERRIDE, on_button_press);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ESP-NOW init failed: %s, receiver halted", esp_err_to_name(err));
        return;
    }

    uint8_t mac[6] = {0};
    espnow_rx_get_mac(mac);
    wire_hello(mac);

    quiz_print_players();
    quiz_io_start_tasks();
    quiz_arm("boot");

    ESP_LOGI(TAG, "ready: first press wins; 'R'+Enter or the reset button starts a new round");
}
