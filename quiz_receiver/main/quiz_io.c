/**
 * @file quiz_io.c
 * @brief LED игроков, пищалка, кнопка нового раунда и консольные команды.
 *
 * Все функции, вызываемые из контекста Wi-Fi задачи (quiz_io_on_event),
 * неблокирующие: только gpio_set_level и отправка импульса в очередь.
 */

#include "quiz_io.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "sdkconfig.h"

static const char *TAG = "quiz_io";

/** Максимальная длина строки консольной команды. */
#define CONSOLE_LINE_MAX 32

/** GPIO светодиодов игроков (-1 = не используется). */
static const int s_led_gpio[QUIZ_MAX_PLAYERS] = {
    CONFIG_QUIZ_LED_P1_GPIO,
    CONFIG_QUIZ_LED_P2_GPIO,
    CONFIG_QUIZ_LED_P3_GPIO,
    CONFIG_QUIZ_LED_P4_GPIO,
};

_Static_assert((int)(sizeof(s_led_gpio) / sizeof(s_led_gpio[0])) == QUIZ_MAX_PLAYERS,
               "таблица LED должна покрывать всех игроков");

/** Шаблоны звуковых сигналов. */
typedef enum {
    BEEP_WINNER = 0, /**< победитель: длинный сигнал */
    BEEP_LATE,       /**< опоздавшее нажатие: короткий тик */
    BEEP_ARMED,      /**< новый раунд: двойной короткий */
    BEEP_LEARNED,    /**< выучен новый MAC: тройной короткий */
    BEEP_UNKNOWN,    /**< чужой пакет: длинный низкий */
} beep_pattern_t;

static QueueHandle_t s_beep_queue;

static void beep_post(beep_pattern_t pattern)
{
    if (s_beep_queue != NULL) {
        (void)xQueueSend(s_beep_queue, &pattern, 0);
    }
}

/** Уровень на пищалке (ничего не делает, если GPIO не задан). */
static void buzzer_level(int level)
{
#if CONFIG_QUIZ_BUZZER_GPIO >= 0
    gpio_set_level((gpio_num_t)CONFIG_QUIZ_BUZZER_GPIO, level);
#else
    (void)level;
#endif
}

/** Зажечь/погасить LED игрока (номер 0..QUIZ_MAX_PLAYERS-1). */
static void led_set(int player, bool on)
{
    if ((player < 0) || (player >= QUIZ_MAX_PLAYERS)) {
        return;
    }
    const int pin = s_led_gpio[player];
    if (pin < 0) {
        return;
    }
    gpio_set_level((gpio_num_t)pin, on ? 1 : 0);
}

void quiz_io_leds_off(void)
{
    for (int i = 0; i < QUIZ_MAX_PLAYERS; i++) {
        led_set(i, false);
    }
}

/**
 * @brief Задача пищалки: проигрывает шаблоны по одному, не блокируя Wi-Fi.
 */
static void beep_task(void *arg)
{
    (void)arg;

    for (;;) {
        beep_pattern_t pattern;
        if (xQueueReceive(s_beep_queue, &pattern, portMAX_DELAY) != pdTRUE) {
            continue;
        }

#if CONFIG_QUIZ_BUZZER_GPIO >= 0
        switch (pattern) {
        case BEEP_WINNER:
            buzzer_level(1);
            vTaskDelay(pdMS_TO_TICKS(CONFIG_QUIZ_BUZZER_MS));
            buzzer_level(0);
            break;
        case BEEP_LATE:
            buzzer_level(1);
            vTaskDelay(pdMS_TO_TICKS(20));
            buzzer_level(0);
            break;
        case BEEP_ARMED:
            for (int i = 0; i < 2; i++) {
                buzzer_level(1);
                vTaskDelay(pdMS_TO_TICKS(40));
                buzzer_level(0);
                vTaskDelay(pdMS_TO_TICKS(60));
            }
            break;
        case BEEP_LEARNED:
            for (int i = 0; i < 3; i++) {
                buzzer_level(1);
                vTaskDelay(pdMS_TO_TICKS(25));
                buzzer_level(0);
                vTaskDelay(pdMS_TO_TICKS(25));
            }
            break;
        case BEEP_UNKNOWN:
            buzzer_level(1);
            vTaskDelay(pdMS_TO_TICKS(200));
            buzzer_level(0);
            break;
        default:
            break;
        }
#else
        (void)pattern;
#endif
    }
}

/**
 * @brief Задача кнопки «новый раунд» + авто-перезарядка раунда.
 */
static void control_task(void *arg)
{
    (void)arg;

    for (;;) {
#if CONFIG_QUIZ_RESET_GPIO >= 0
        if (gpio_get_level((gpio_num_t)CONFIG_QUIZ_RESET_GPIO) == 0) {
            vTaskDelay(pdMS_TO_TICKS(CONFIG_QUIZ_RESET_DEBOUNCE_MS));
            if (gpio_get_level((gpio_num_t)CONFIG_QUIZ_RESET_GPIO) == 0) {
                quiz_arm("reset button");
                /* Ждём отпускания: удержание не должно начинать раунды подряд. */
                while (gpio_get_level((gpio_num_t)CONFIG_QUIZ_RESET_GPIO) == 0) {
                    vTaskDelay(pdMS_TO_TICKS(10));
                }
                ESP_LOGI(TAG, "reset button released");
            }
        }
#endif

        quiz_poll();
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

static void console_print_help(void)
{
    ESP_LOGI(TAG, "console commands (type + Enter):");
    ESP_LOGI(TAG, "  R / RESET  - start a new round");
    ESP_LOGI(TAG, "  S / STATUS - show round state and winner");
    ESP_LOGI(TAG, "  L / LIST   - show players P1..P%d and their MACs", QUIZ_MAX_PLAYERS);
    ESP_LOGI(TAG, "  H / HELP   - this text");
}

/**
 * @brief Выполнить строку команды (регистр не важен).
 */
static void console_handle_line(const char *line)
{
    char command[CONSOLE_LINE_MAX];
    size_t i = 0;

    for (; (line[i] != '\0') && (i < sizeof(command) - 1); i++) {
        command[i] = (char)toupper((unsigned char)line[i]);
    }
    command[i] = '\0';

    if ((strcmp(command, "R") == 0) || (strcmp(command, "RESET") == 0)) {
        quiz_arm("console");
    } else if ((strcmp(command, "S") == 0) || (strcmp(command, "STATUS") == 0)) {
        quiz_print_status();
    } else if ((strcmp(command, "L") == 0) || (strcmp(command, "LIST") == 0)) {
        quiz_print_players();
    } else if ((strcmp(command, "H") == 0) || (strcmp(command, "HELP") == 0) ||
               (strcmp(command, "?") == 0)) {
        console_print_help();
    } else {
        ESP_LOGW(TAG, "unknown command '%s' (type H)", line);
    }
}

/**
 * @brief Задача консоли: построчное чтение stdin (USB-Serial/JTAG или UART0).
 */
static void console_task(void *arg)
{
    (void)arg;

    char line[CONSOLE_LINE_MAX];
    size_t len = 0;

    console_print_help();

    for (;;) {
        int c = getchar();
        if (c == EOF) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        if ((c == '\r') || (c == '\n')) {
            if (len > 0) {
                line[len] = '\0';
                console_handle_line(line);
                len = 0;
            }
            continue;
        }
        if ((c == 0x08) || (c == 0x7F)) { /* backspace */
            if (len > 0) {
                len--;
            }
            continue;
        }
        if (len < sizeof(line) - 1) {
            line[len++] = (char)c;
        }
    }
}

void quiz_io_init(void)
{
    uint64_t outputs = 0;
    uint64_t inputs = 0;

    for (int i = 0; i < QUIZ_MAX_PLAYERS; i++) {
        if (s_led_gpio[i] >= 0) {
            outputs |= (1ULL << s_led_gpio[i]);
            ESP_LOGI(TAG, "LED P%d -> GPIO%d", i + 1, s_led_gpio[i]);
        }
    }

#if CONFIG_QUIZ_BUZZER_GPIO >= 0
    outputs |= (1ULL << CONFIG_QUIZ_BUZZER_GPIO);
    ESP_LOGI(TAG, "buzzer -> GPIO%d", CONFIG_QUIZ_BUZZER_GPIO);
#endif

#if CONFIG_QUIZ_RESET_GPIO >= 0
    inputs |= (1ULL << CONFIG_QUIZ_RESET_GPIO);
    ESP_LOGI(TAG, "reset button -> GPIO%d (to GND)", CONFIG_QUIZ_RESET_GPIO);
#endif

    if (outputs != 0) {
        const gpio_config_t out_cfg = {
            .pin_bit_mask = outputs,
            .mode = GPIO_MODE_OUTPUT,
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        ESP_ERROR_CHECK(gpio_config(&out_cfg));
    }

    if (inputs != 0) {
        const gpio_config_t in_cfg = {
            .pin_bit_mask = inputs,
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        ESP_ERROR_CHECK(gpio_config(&in_cfg));
    }

    quiz_io_leds_off();
    buzzer_level(0);

    s_beep_queue = xQueueCreate(8, sizeof(beep_pattern_t));
    if (s_beep_queue == NULL) {
        ESP_LOGE(TAG, "failed to create beep queue");
    }
}

void quiz_io_on_event(quiz_event_t event, int player)
{
    switch (event) {
    case QUIZ_EVENT_WINNER:
        quiz_io_leds_off();
        led_set(player, true);
        beep_post(BEEP_WINNER);
        break;
    case QUIZ_EVENT_LATE:
        beep_post(BEEP_LATE);
        break;
    case QUIZ_EVENT_ARMED:
        quiz_io_leds_off();
        beep_post(BEEP_ARMED);
        break;
    case QUIZ_EVENT_LEARNED:
        beep_post(BEEP_LEARNED);
        break;
    case QUIZ_EVENT_UNKNOWN:
        beep_post(BEEP_UNKNOWN);
        break;
    default:
        break;
    }
}

void quiz_io_start_tasks(void)
{
    if (xTaskCreate(beep_task, "quiz_beep", 2048, NULL, 3, NULL) != pdPASS) {
        ESP_LOGE(TAG, "failed to create beep task");
    }
    if (xTaskCreate(control_task, "quiz_ctl", 3072, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "failed to create control task");
    }
    if (xTaskCreate(console_task, "quiz_con", 3072, NULL, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "failed to create console task");
    }
}
