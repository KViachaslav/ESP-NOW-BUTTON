/**
 * @file hid_keyboard.c
 * @brief USB HID клавиатура: дескрипторы TinyUSB и задача отправки report-ов.
 *
 * Устройство определяется ПК как обычная boot-клавиатура (Windows/Linux/macOS).
 * Нажатие отправляется двумя отчётами: [key] -> пауза 15 мс -> [release].
 * Отправка вынесена в отдельную задачу, чтобы не задерживать ESP-NOW callback.
 */

#include "hid_keyboard.h"

#include <string.h>

#include "class/hid/hid.h"
#include "class/hid/hid_device.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"

static const char *TAG = "hid_kbd";

/** Длина конфигурационного дескриптора: 1 конфигурация + 1 HID интерфейс. */
#define TUSB_DESC_TOTAL_LEN (TUD_CONFIG_DESC_LEN + TUD_HID_DESC_LEN)

/** Адрес IN-endpoint HID. */
#define HID_EP_IN 0x81

/** Размер HID отчёта клавиатуры (8 байт, boot protocol). */
#define HID_EP_SIZE 8

/** Интервал опроса endpoint, мс (влияет на задержку: <= 10 мс). */
#define HID_POLL_INTERVAL_MS 8

/** Размер очереди нажатий. */
#define HID_QUEUE_LEN 16

/** Сколько ждать подключения к USB-хосту при отправке (мкс). */
#define HID_MOUNT_TIMEOUT_US 200000

/** Report descriptor: стандартная клавиатура, без report ID. */
static const uint8_t s_hid_report_descriptor[] = {
    TUD_HID_REPORT_DESC_KEYBOARD(),
};

/** Строковые дескрипторы (индексы используются в конфигурационном дескрипторе). */
static const char *s_string_descriptors[5] = {
    (char[]){0x09, 0x04},      /* 0: language (English, US) */
    "ESP Button Receiver",     /* 1: manufacturer */
    "ESP32-S3 HID Keyboard",   /* 2: product */
    "0001",                    /* 3: serial */
    "Button Receiver HID",     /* 4: HID interface */
};

/** Конфигурационный дескриптор: 1 интерфейс, boot-клавиатура. */
static const uint8_t s_configuration_descriptor[] = {
    /* config number, interfaces, string index, total length, attributes, power (mA)
     * attributes = 0: bus-powered, remote wakeup не используется. */
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, TUSB_DESC_TOTAL_LEN, 0, 100),
    /* interface, string index, boot protocol, report len, EP IN, EP size, poll interval */
    TUD_HID_DESCRIPTOR(0, 4, true, sizeof(s_hid_report_descriptor), HID_EP_IN, HID_EP_SIZE,
                       HID_POLL_INTERVAL_MS),
};

/* ------------------------------------------------------------------------- */
/* TinyUSB HID callbacks (должны быть определены приложением)                */
/* ------------------------------------------------------------------------- */

uint8_t const *tud_hid_descriptor_report_cb(uint8_t instance)
{
    (void)instance;
    return s_hid_report_descriptor;
}

uint16_t tud_hid_get_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type,
                               uint8_t *buffer, uint16_t reqlen)
{
    (void)instance;
    (void)report_id;
    (void)report_type;
    (void)buffer;
    (void)reqlen;
    return 0;
}

void tud_hid_set_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type,
                           uint8_t const *buffer, uint16_t bufsize)
{
    /* LED-состояние (Caps/Num Lock) эмулировать не нужно. */
    (void)instance;
    (void)report_id;
    (void)report_type;
    (void)buffer;
    (void)bufsize;
}

/* ------------------------------------------------------------------------- */
/* Задача отправки                                                           */
/* ------------------------------------------------------------------------- */

typedef struct {
    uint8_t keycode;
    int64_t queued_us;
} hid_command_t;

static QueueHandle_t s_queue;
static TaskHandle_t s_task;

static void hid_keyboard_task(void *arg)
{
    (void)arg;
    hid_command_t command;

    for (;;) {
        if (xQueueReceive(s_queue, &command, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        int64_t start_us = esp_timer_get_time();
        while (!tud_mounted() && (esp_timer_get_time() - start_us) < HID_MOUNT_TIMEOUT_US) {
            vTaskDelay(pdMS_TO_TICKS(5));
        }
        if (!tud_mounted()) {
            ESP_LOGW(TAG, "USB host is not connected, key 0x%02X dropped", command.keycode);
            continue;
        }

        /* Ждём готовности endpoint (предыдущий отчёт мог ещё не уйти). */
        for (int attempt = 0; attempt < 20 && !tud_hid_ready(); attempt++) {
            vTaskDelay(pdMS_TO_TICKS(2));
        }

        uint8_t keys[6] = {command.keycode, 0, 0, 0, 0, 0};
        if (!tud_hid_keyboard_report(0, 0, keys)) {
            ESP_LOGW(TAG, "HID report (press) failed for 0x%02X", command.keycode);
            continue;
        }
        vTaskDelay(pdMS_TO_TICKS(CONFIG_RECEIVER_HID_PRESS_MS));
        if (!tud_hid_keyboard_report(0, 0, NULL)) {
            ESP_LOGW(TAG, "HID report (release) failed for 0x%02X", command.keycode);
        }

        ESP_LOGI(TAG, "key 0x%02X sent: packet->HID %.1f ms", command.keycode,
                 (double)(esp_timer_get_time() - command.queued_us) / 1000.0);
    }
}

/* ------------------------------------------------------------------------- */
/* Public API                                                                */
/* ------------------------------------------------------------------------- */

esp_err_t hid_keyboard_init(void)
{
    if (s_queue == NULL) {
        s_queue = xQueueCreate(HID_QUEUE_LEN, sizeof(hid_command_t));
        if (s_queue == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    tinyusb_config_t tusb_cfg = TINYUSB_DEFAULT_CONFIG();
    tusb_cfg.descriptor.device = NULL; /* встроенный descriptor esp_tinyusb */
    tusb_cfg.descriptor.string = s_string_descriptors;
    tusb_cfg.descriptor.string_count =
        sizeof(s_string_descriptors) / sizeof(s_string_descriptors[0]);
    tusb_cfg.descriptor.full_speed_config = s_configuration_descriptor;

    esp_err_t err = tinyusb_driver_install(&tusb_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "tinyusb_driver_install failed: %s", esp_err_to_name(err));
        return err;
    }

    if (s_task == NULL) {
        BaseType_t created = xTaskCreate(hid_keyboard_task, "hid_kbd", 3072, NULL, 10, &s_task);
        if (created != pdPASS) {
            s_task = NULL;
            return ESP_ERR_NO_MEM;
        }
    }

    ESP_LOGI(TAG, "USB HID keyboard installed");
    return ESP_OK;
}

bool hid_keyboard_is_mounted(void)
{
    return tud_mounted();
}

esp_err_t hid_keyboard_send_key(uint8_t keycode)
{
    if (s_queue == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    const hid_command_t command = {
        .keycode = keycode,
        .queued_us = esp_timer_get_time(),
    };
    if (xQueueSend(s_queue, &command, 0) != pdTRUE) {
        ESP_LOGW(TAG, "HID queue is full, key 0x%02X dropped", keycode);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
