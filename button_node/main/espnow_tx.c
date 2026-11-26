/**
 * @file espnow_tx.c
 * @brief ESP-NOW отправка пакетов на фиксированный MAC Receiver.
 *
 * Реализация рассчитана на "проснулся -> отправил -> уснул": каждый старт
 * (в том числе после deep sleep или light sleep - радио перед сном гасится)
 * заново поднимает Wi-Fi в режиме STA.
 */

#include "espnow_tx.h"

#include <stdio.h>
#include <string.h>

#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_now.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "nvs_flash.h"

static const char *TAG = "espnow_tx";

/** Бит «интерфейс STA запущен» (WIFI_EVENT_STA_START получен). */
#define STA_STARTED_BIT BIT0

/** Сколько ждать WIFI_EVENT_STA_START после esp_wifi_start(), мс. */
#define STA_START_TIMEOUT_MS 1000

static uint8_t s_receiver_mac[BUTTON_MAC_LEN];
static bool s_peer_ready;
static SemaphoreHandle_t s_send_done;
static volatile esp_now_send_status_t s_send_status = ESP_NOW_SEND_FAIL;

/** События Wi-Fi (нужны, чтобы не отправлять до готовности интерфейса). */
static EventGroupHandle_t s_sta_events;
static esp_event_handler_instance_t s_sta_handler;
static bool s_sta_handler_registered;

/** Сколько попыток реально сделала последняя отправка (для лога). */
static int s_last_attempts;

/**
 * Опорный момент нажатия, мкс от старта прошивки (0 - старт прошивки).
 *
 * Узел просыпается из deep sleep ИЗ-ЗА нажатия, поэтому по умолчанию опорная
 * точка - 0: старт прошивки практически совпадает с нажатием. Приёмник считает
 * t_press = t_arrival - press_age_ms и выбирает самое раннее нажатие.
 */
static int64_t s_press_us;

/** Поле press_age_ms для текущего момента: (сейчас - нажатие), мс. */
static uint16_t press_age_ms_now(void)
{
    const int64_t age_us = esp_timer_get_time() - s_press_us;

    if (age_us <= 0) {
        return 0;
    }
    const int64_t age_ms = age_us / 1000;
    return (age_ms > (int64_t)UINT16_MAX) ? (uint16_t)UINT16_MAX : (uint16_t)age_ms;
}

uint16_t espnow_tx_press_age_ms(void)
{
    return press_age_ms_now();
}

void espnow_tx_set_press_reference(int64_t press_us)
{
    s_press_us = (press_us > 0) ? press_us : 0;
}

/**
 * @brief Пауза перед очередной попыткой отправки, мс.
 *
 * К базовой паузе добавляется случайный разброс: десять кнопок, нажатых
 * одновременно, иначе повторяют кадры синхронно и снова бьются в коллизию.
 * Разброс должен оставаться в пределах RECEIVER_ARBITRATION_WINDOW_MS, чтобы
 * приёмник успел учесть повторы до выбора победителя.
 */
static uint32_t attempt_gap_ms(void)
{
    uint32_t gap_ms = CONFIG_BUTTON_NODE_SEND_ATTEMPT_GAP_MS;

#if CONFIG_BUTTON_NODE_SEND_ATTEMPT_JITTER_MS > 0
    gap_ms += esp_random() % ((uint32_t)CONFIG_BUTTON_NODE_SEND_ATTEMPT_JITTER_MS + 1u);
#endif
    return gap_ms;
}

/**
 * @brief Обработчик событий Wi-Fi: отмечает готовность интерфейса STA.
 */
static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id,
                               void *event_data)
{
    (void)arg;
    (void)event_data;

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        if (s_sta_events != NULL) {
            xEventGroupSetBits(s_sta_events, STA_STARTED_BIT);
        }
    }
}

/**
 * @brief Разобрать строку "AA:BB:CC:DD:EE:FF" в массив из 6 байт.
 *
 * Broadcast и нулевой MAC отвергаются: по требованиям отправка идёт только
 * на конкретный Receiver.
 */
static bool parse_mac(const char *text, uint8_t out[BUTTON_MAC_LEN])
{
    unsigned int values[BUTTON_MAC_LEN] = {0};

    if (text == NULL) {
        return false;
    }
    if (sscanf(text, "%x:%x:%x:%x:%x:%x", &values[0], &values[1], &values[2], &values[3],
               &values[4], &values[5]) != BUTTON_MAC_LEN) {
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

static void send_callback(const esp_now_send_info_t *tx_info, esp_now_send_status_t status)
{
    (void)tx_info;
    s_send_status = status;
    if (s_send_done != NULL) {
        xSemaphoreGive(s_send_done);
    }
}

esp_err_t espnow_tx_init(void)
{
    if (!parse_mac(CONFIG_BUTTON_NODE_RECEIVER_MAC, s_receiver_mac)) {
        ESP_LOGE(TAG,
                 "CONFIG_BUTTON_NODE_RECEIVER_MAC=\"%s\" is invalid: set real Receiver MAC "
                 "(broadcast is not allowed)",
                 CONFIG_BUTTON_NODE_RECEIVER_MAC);
        return ESP_ERR_INVALID_ARG;
    }

    if (s_send_done == NULL) {
        s_send_done = xSemaphoreCreateBinary();
        if (s_send_done == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs_flash_init failed: %s (PHY calibration will not be cached)",
                 esp_err_to_name(err));
    }

    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "esp_netif_init failed");
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_event_loop_create_default failed: %s", esp_err_to_name(err));
        return err;
    }

    if (s_sta_events == NULL) {
        s_sta_events = xEventGroupCreate();
        if (s_sta_events == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    xEventGroupClearBits(s_sta_events, STA_STARTED_BIT);

    if (!s_sta_handler_registered) {
        err = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler,
                                                  NULL, &s_sta_handler);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_event_handler_instance_register(WIFI_EVENT) failed: %s",
                     esp_err_to_name(err));
            return err;
        }
        s_sta_handler_registered = true;
    }

    const wifi_init_config_t wifi_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&wifi_cfg), TAG, "esp_wifi_init failed");
    /* Конфигурацию Wi-Fi не сохраняем во flash: узел всё равно спит. */
    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG,
                        "esp_wifi_set_storage failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "esp_wifi_set_mode failed");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "esp_wifi_start failed");

    /* После deep sleep радио стартует «холодным»: без этого ожидания канал и
     * интерфейс могут быть ещё не готовы, а esp_now_send - уйти в пустоту. */
    const EventBits_t bits = xEventGroupWaitBits(s_sta_events, STA_STARTED_BIT, pdFALSE, pdTRUE,
                                                 pdMS_TO_TICKS(STA_START_TIMEOUT_MS));
    if ((bits & STA_STARTED_BIT) == 0) {
        ESP_LOGW(TAG, "WIFI_EVENT_STA_START not received in %d ms, sending anyway",
                 STA_START_TIMEOUT_MS);
    }

    /* Фиксированный канал: оба конца должны быть на одном канале. */
    ESP_RETURN_ON_ERROR(esp_wifi_set_channel(CONFIG_BUTTON_NODE_WIFI_CHANNEL,
                                            WIFI_SECOND_CHAN_NONE),
                        TAG, "esp_wifi_set_channel failed");
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_ps(WIFI_PS_NONE));

    ESP_RETURN_ON_ERROR(esp_now_init(), TAG, "esp_now_init failed");
    ESP_RETURN_ON_ERROR(esp_now_register_send_cb(send_callback), TAG,
                        "esp_now_register_send_cb failed");

    esp_now_peer_info_t peer = {0};
    memcpy(peer.peer_addr, s_receiver_mac, BUTTON_MAC_LEN);
    peer.channel = CONFIG_BUTTON_NODE_WIFI_CHANNEL;
    peer.ifidx = WIFI_IF_STA;
    peer.encrypt = false;
    ESP_RETURN_ON_ERROR(esp_now_add_peer(&peer), TAG, "esp_now_add_peer failed");

#if CONFIG_BUTTON_NODE_TX_SETTLE_MS > 0
    /* Дать PHY/каналу доготовиться: первый кадр на «холодном» радио теряется
     * чаще всего, а у узла со сном всего одна попытка до засыпания. */
    vTaskDelay(pdMS_TO_TICKS(CONFIG_BUTTON_NODE_TX_SETTLE_MS));
#endif

    s_peer_ready = true;
    ESP_LOGI(TAG, "ESP-NOW ready, receiver=" MACSTR ", channel=%d",
             MAC2STR(s_receiver_mac), CONFIG_BUTTON_NODE_WIFI_CHANNEL);
    return ESP_OK;
}

/**
 * @brief Одна попытка отправки: esp_now_send + ожидание callback-а.
 */
static esp_err_t tx_once(const button_packet_t *packet, uint32_t timeout_ms)
{
    /* Сбрасываем возможный "хвост" от предыдущей отправки. */
    xSemaphoreTake(s_send_done, 0);
    s_send_status = ESP_NOW_SEND_FAIL;

    esp_err_t err = esp_now_send(s_receiver_mac, (const uint8_t *)packet, sizeof(*packet));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_now_send failed: %s", esp_err_to_name(err));
        return err;
    }

    if (xSemaphoreTake(s_send_done, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        ESP_LOGW(TAG, "esp_now_send callback timeout (%u ms)", (unsigned)timeout_ms);
        return ESP_ERR_TIMEOUT;
    }

    if (s_send_status != ESP_NOW_SEND_SUCCESS) {
        ESP_LOGW(TAG, "esp_now_send status: FAIL (no ACK from receiver)");
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t espnow_tx_send(const button_packet_t *packet, uint32_t timeout_ms)
{
    if (packet == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (!s_peer_ready) {
        s_last_attempts = 0;
        return ESP_ERR_INVALID_STATE;
    }

    /* После deep sleep радио «холодное», поэтому одиночная отправка иногда
     * теряется. Шлём один и тот же пакет до CONFIG_BUTTON_NODE_SEND_ATTEMPTS раз:
     * Receiver гасит повторы по (MAC, seq), лишних символов не будет.
     *
     * press_age_ms пересчитывается ПЕРЕД КАЖДОЙ попыткой: приёмник
     * восстанавливает время нажатия как t_arrival - press_age_ms, поэтому
     * поздний повтор не выглядит «более поздним нажатием» и не портит порядок. */
    esp_err_t last_err = ESP_FAIL;

    for (int attempt = 1; attempt <= CONFIG_BUTTON_NODE_SEND_ATTEMPTS; attempt++) {
        if (attempt > 1) {
            vTaskDelay(pdMS_TO_TICKS(attempt_gap_ms()));
        }

        button_packet_t frame = *packet;
        frame.press_age_ms = press_age_ms_now();
        button_packet_seal(&frame);

        last_err = tx_once(&frame, timeout_ms);
        s_last_attempts = attempt;

        if (last_err == ESP_OK) {
            if (attempt > 1) {
                ESP_LOGW(TAG, "ACK only on attempt %d/%d (first frames were lost, press_age=%u ms)",
                         attempt, CONFIG_BUTTON_NODE_SEND_ATTEMPTS,
                         (unsigned)frame.press_age_ms);
            }
            return ESP_OK;
        }
    }

    return last_err;
}

bool espnow_tx_peer_ready(void)
{
    return s_peer_ready;
}

int espnow_tx_last_attempts(void)
{
    return s_last_attempts;
}

void espnow_tx_deinit(void)
{
    if (s_sta_handler_registered) {
        esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, s_sta_handler);
        s_sta_handler_registered = false;
    }

    if (!s_peer_ready) {
        return;
    }
    esp_now_unregister_send_cb();
    esp_now_deinit();
    esp_wifi_stop();
    esp_wifi_deinit();
    s_peer_ready = false;
    ESP_LOGD(TAG, "ESP-NOW/Wi-Fi stopped");
}
