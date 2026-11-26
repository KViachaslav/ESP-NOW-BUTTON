/**
 * @file main.c
 * @brief Receiver (ESP32-S3): ESP-NOW -> USB HID клавиатура.
 *
 * Логика:
 *   1. Приём ESP-NOW пакетов нажатия от кнопок (button_packet.h, CRC проверяется).
 *   2. Реестр MAC -> клавиша (q,w,e,r,... '0'); новое устройство получает
 *      следующую свободную клавишу, таблица сохраняется в NVS.
 *   3. Нажатие отправляется как USB HID клавиатура (TinyUSB).
 *   4. По UART0 принимаются команды обслуживания (RESET и др.).
 */

#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "button_packet.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "espnow_rx.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "heap_memory_layout.h"
#if CONFIG_RECEIVER_ENABLE_HID
#include "hid_keyboard.h"
#endif
#include "arbiter.h"
#include "nvs_store.h"
#include "registry.h"

#if CONFIG_RECEIVER_RESERVE_FAULTY_SRAM_PAGE
/*
 * Обход дефекта SRAM конкретного модуля ESP32-S3: ячейка 0x3FCEAFBE не
 * удерживает бит 0x20. Резервируем всю страницу, в которой она находится,
 * чтобы куча (а значит и стеки задач, буферы Wi-Fi/LWIP/TinyUSB) никогда
 * её не использовала.
 */
SOC_RESERVE_MEMORY_REGION(0x3FCEA000, 0x3FCEB000, faulty_sram_page);
#endif

static const char *TAG = "receiver";

/** Максимальная длина строки UART-команды. */
#define CONSOLE_LINE_MAX 32

/**
 * @brief Обработка кандидата раунда (вызывается из задачи арбитража).
 *
 * Здесь уже можно работать с NVS (реестр) и очередью HID: это не контекст
 * Wi-Fi задачи, приём ESP-NOW не блокируется.
 *
 * @param candidate Кандидат с восстановленным временем нажатия.
 * @param winner    true, если это самое раннее нажатие раунда.
 */
static void handle_candidate(const arb_core_candidate_t *candidate, bool winner)
{
    bool newly_assigned = false;
    uint8_t keycode = registry_get_or_assign(candidate->mac, &newly_assigned);

    if (keycode == REGISTRY_NO_KEY) {
        ESP_LOGW(TAG, "registry is full: " MACSTR " gets no key, press dropped",
                 MAC2STR(candidate->mac));
        return;
    }
    if (newly_assigned) {
        ESP_LOGI(TAG, "new node " MACSTR " -> key '%c' (battery %u mV)", MAC2STR(candidate->mac),
                 registry_key_char(keycode), (unsigned)candidate->battery_mv);
    }

    /* В режиме викторины печатается только победитель раунда. */
#if CONFIG_RECEIVER_FIRST_WINS
    const bool type_key = winner;
#else
    const bool type_key = true;
#endif

    if (!type_key) {
        ESP_LOGI(TAG, "node " MACSTR " (key '%c') pressed later - ignored, quiz round is closed",
                 MAC2STR(candidate->mac), registry_key_char(keycode));
        return;
    }

#if CONFIG_RECEIVER_ENABLE_HID
    esp_err_t err = hid_keyboard_send_key(keycode);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "failed to queue key '%c': %s", registry_key_char(keycode),
                 esp_err_to_name(err));
    }
#else
    ESP_LOGI(TAG, "press: node " MACSTR " -> key '%c' (HID disabled, log only)",
             MAC2STR(candidate->mac), registry_key_char(keycode));
#endif

    ESP_LOGI(TAG, "%s: node " MACSTR " -> key '%c' (pressed %lld ms before its frame arrived, rssi=%d)",
             winner ? "winner" : "in order", MAC2STR(candidate->mac), registry_key_char(keycode),
             (long long)((candidate->arrival_us - candidate->press_us) / 1000),
             (int)candidate->rssi);
}

/**
 * @brief Вывести таблицу зарегистрированных устройств.
 */
static void console_print_list(void)
{
    nvs_store_entry_t entries[NVS_STORE_MAX_DEVICES];
    size_t count = registry_snapshot(entries, NVS_STORE_MAX_DEVICES);

    if (count == 0) {
        ESP_LOGI(TAG, "registry is empty");
        return;
    }

    ESP_LOGI(TAG, "%u device(s) registered:", (unsigned)count);
    for (size_t i = 0; i < count; i++) {
        ESP_LOGI(TAG, "  %2u. " MACSTR " -> '%c' (0x%02X)", (unsigned)(i + 1),
                 MAC2STR(entries[i].mac), registry_key_char(entries[i].keycode),
                 entries[i].keycode);
    }
}

/**
 * @brief Вывести состояние приёмника.
 */
static void console_print_status(void)
{
    uint8_t mac[6] = {0};
    espnow_rx_get_mac(mac);

    ESP_LOGI(TAG, "--- status ---");
    ESP_LOGI(TAG, "receiver MAC : " MACSTR, MAC2STR(mac));
    ESP_LOGI(TAG, "Wi-Fi channel: %u", espnow_rx_get_channel());
#if CONFIG_RECEIVER_ENABLE_HID
    ESP_LOGI(TAG, "USB keyboard : %s", hid_keyboard_is_mounted() ? "mounted" : "not mounted");
#else
    ESP_LOGI(TAG, "USB HID      : disabled (diagnostic build, console-only)");
#endif
    ESP_LOGI(TAG, "devices      : %u/%u", (unsigned)registry_count(), NVS_STORE_MAX_DEVICES);
    ESP_LOGI(TAG, "uptime       : %lu s", (unsigned long)(esp_timer_get_time() / 1000000));
    ESP_LOGI(TAG, "free heap    : %lu bytes", (unsigned long)esp_get_free_heap_size());
    arbiter_print_status();
}

static void console_print_help(void)
{
    ESP_LOGI(TAG, "Console commands (UART0 or USB-Serial/JTAG, 115200 8N1):");
    ESP_LOGI(TAG, "  RESET  - clear device->key registry in NVS and reboot");
    ESP_LOGI(TAG, "  LIST   - show registered devices and assigned keys");
    ESP_LOGI(TAG, "  STATUS - show MAC, channel, USB state, arbitration state, uptime");
    ESP_LOGI(TAG, "  NEXT   - start a new press-ordering round (quiz mode)");
    ESP_LOGI(TAG, "  HELP   - this text");
}

/**
 * @brief Выполнить команду, введённую в UART0 (регистр не важен).
 */
static void console_handle_line(const char *line)
{
    char command[CONSOLE_LINE_MAX];
    size_t i = 0;
    for (; line[i] != '\0' && i < sizeof(command) - 1; i++) {
        command[i] = (char)toupper((unsigned char)line[i]);
    }
    command[i] = '\0';

    if (strcmp(command, "RESET") == 0) {
        ESP_LOGW(TAG, "RESET: clearing registry and rebooting");
        esp_err_t err = registry_reset();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "registry_reset failed: %s", esp_err_to_name(err));
        }
        vTaskDelay(pdMS_TO_TICKS(100));
        esp_restart();
    } else if (strcmp(command, "LIST") == 0) {
        console_print_list();
    } else if (strcmp(command, "STATUS") == 0) {
        console_print_status();
    } else if (strcmp(command, "NEXT") == 0) {
        /* Новый раунд: в режиме RECEIVER_FIRST_WINS снова принимаем нажатия. */
        arbiter_arm("console NEXT");
    } else if (strcmp(command, "HELP") == 0 || strcmp(command, "?") == 0) {
        console_print_help();
    } else {
        ESP_LOGW(TAG, "unknown command '%s' (type HELP)", line);
    }
}

/**
 * @brief Задача чтения UART0 (построчно, команды завершаются CR/LF).
 */
static void console_task(void *arg)
{
    (void)arg;
    char line[CONSOLE_LINE_MAX];
    size_t len = 0;

    for (;;) {
        int c = getchar();
        if (c == EOF) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        if (c == '\r' || c == '\n') {
            if (len > 0) {
                line[len] = '\0';
                console_handle_line(line);
                len = 0;
            }
            continue;
        }
        if (c == 0x08 || c == 0x7F) { /* backspace */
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

void app_main(void)
{
#if !CONFIG_RECEIVER_ENABLE_LOGS
    esp_log_level_set("*", ESP_LOG_NONE);
#endif

    ESP_LOGI(TAG, "==== ESP Button Receiver (ESP32-S3) ====");

    /* NVS -> реестр -> USB HID -> ESP-NOW. */
    esp_err_t err = nvs_store_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS init failed: %s", esp_err_to_name(err));
    }
    ESP_ERROR_CHECK(registry_init());

#if CONFIG_RECEIVER_ENABLE_HID
    err = hid_keyboard_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "USB HID init failed: %s (keys will be dropped)", esp_err_to_name(err));
    }
#endif

    /* Арбитраж: окно сбора и выбор самого раннего нажатия среди близких.
     * Инициализируется до ESP-NOW, потому что callback приёма пишет в него. */
    err = arbiter_init(handle_candidate);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "arbiter init failed: %s, receiver halted", esp_err_to_name(err));
        return;
    }

    err = espnow_rx_start(CONFIG_RECEIVER_WIFI_CHANNEL, arbiter_on_press);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ESP-NOW init failed: %s, receiver halted", esp_err_to_name(err));
        return;
    }

    if (xTaskCreate(console_task, "console", 3072, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "failed to create console task");
    }

    console_print_status();
    console_print_help();

#if CONFIG_RECEIVER_ENABLE_HID
    ESP_LOGI(TAG, "ready: press a button, its key will be typed over USB (ordering window %d ms)",
             CONFIG_RECEIVER_ARBITRATION_WINDOW_MS);
#else
    ESP_LOGI(TAG, "ready (no HID): press a button, the press is only logged (ordering window %d ms)",
             CONFIG_RECEIVER_ARBITRATION_WINDOW_MS);
#endif
}

