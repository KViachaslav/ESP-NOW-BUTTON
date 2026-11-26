/**
 * @file espnow_rx.c
 * @brief Wi-Fi STA + ESP-NOW приёмник.
 *
 * Приёмник работает в STA-режиме без подключения к точке доступа: канал
 * фиксируется вручную, ESP-NOW принимает пакеты от кнопок на этом канале.
 */

#include "espnow_rx.h"

#include <string.h>

#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_now.h"
#include "esp_timer.h"
#include "esp_wifi.h"

static const char *TAG = "espnow_rx";

static espnow_rx_cb_t s_callback;
static uint8_t s_channel;
static uint32_t s_invalid_packets;

/**
 * @brief Callback ESP-NOW: фильтрация и проверка пакетов.
 *
 * Вызывается из контекста задачи Wi-Fi, поэтому здесь нет блокирующих вызовов:
 * обработчик только проверяет пакет и передаёт его наверх.
 */
static void espnow_recv_cb(const esp_now_recv_info_t *info, const uint8_t *data, int data_len)
{
    /* Время приёма - ПЕРВОЕ действие: логирование кадра (115200 -> ~8 мс на
     * строку) и проверка CRC не должны сдвигать метку, по которой приёмник
     * упорядочивает одновременные нажатия. */
    const int64_t rx_us = esp_timer_get_time();

    if (info == NULL || info->src_addr == NULL || data == NULL) {
        return;
    }

    if (data_len != (int)sizeof(button_packet_t)) {
        s_invalid_packets++;
        if ((s_invalid_packets % 10) == 1) {
            ESP_LOGW(TAG, "unexpected packet size %d from " MACSTR, data_len,
                     MAC2STR(info->src_addr));
        }
        return;
    }

    button_packet_t packet;
    memcpy(&packet, data, sizeof(packet));

    if (!button_packet_validate(&packet)) {
        s_invalid_packets++;
        if ((s_invalid_packets % 10) == 1) {
            ESP_LOGW(TAG, "invalid packet (magic/version/crc) from " MACSTR ", total invalid: %lu",
                     MAC2STR(info->src_addr), (unsigned long)s_invalid_packets);
        }
        return;
    }

    if (packet.event != (uint8_t)BUTTON_EVENT_PRESS) {
        ESP_LOGD(TAG, "ignoring event %s from " MACSTR, button_event_name(packet.event),
                 MAC2STR(info->src_addr));
        return;
    }

    const int8_t rssi = (info->rx_ctrl != NULL) ? info->rx_ctrl->rssi : 0;
    /* Уровень LOGD, а не LOGI: строка в UART на 115200 занимает ~8 мс и
     * откладывает приём следующих кадров (порядок одновременных нажатий). */
    ESP_LOGD(TAG, "PRESS from " MACSTR " seq=%u battery=%u mV age=%u ms rssi=%d dBm",
             MAC2STR(info->src_addr), (unsigned)packet.seq, (unsigned)packet.battery_mv,
             (unsigned)packet.press_age_ms, rssi);

    if (s_callback != NULL) {
        s_callback(info->src_addr, &packet, rssi, rx_us);
    }
}

esp_err_t espnow_rx_start(uint8_t channel, espnow_rx_cb_t cb)
{
    s_callback = cb;
    s_channel = channel;

    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "esp_netif_init failed");

    esp_err_t err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_event_loop_create_default failed: %s", esp_err_to_name(err));
        return err;
    }

    if (esp_netif_create_default_wifi_sta() == NULL) {
        ESP_LOGE(TAG, "failed to create default Wi-Fi STA netif");
        return ESP_FAIL;
    }

    /* NVS нужен Wi-Fi для хранения калибровочных данных PHY. */
    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init_cfg), TAG, "esp_wifi_init failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG, "esp_wifi_set_storage failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "esp_wifi_set_mode failed");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "esp_wifi_start failed");

    /* Без энергосбережения: кнопка спит, приёмник должен слышать пакет сразу. */
    ESP_RETURN_ON_ERROR(esp_wifi_set_ps(WIFI_PS_NONE), TAG, "esp_wifi_set_ps failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE), TAG,
                        "esp_wifi_set_channel(%u) failed", channel);

    ESP_RETURN_ON_ERROR(esp_now_init(), TAG, "esp_now_init failed");
    ESP_RETURN_ON_ERROR(esp_now_register_recv_cb(espnow_recv_cb), TAG,
                        "esp_now_register_recv_cb failed");

    uint8_t mac[6] = {0};
    ESP_RETURN_ON_ERROR(esp_wifi_get_mac(WIFI_IF_STA, mac), TAG, "esp_wifi_get_mac failed");

    ESP_LOGI(TAG, "ESP-NOW ready, channel %u, receiver STA MAC " MACSTR, channel, MAC2STR(mac));
    ESP_LOGI(TAG, "use this MAC in button_node: menuconfig -> Button Node (ESP32-C3) "
                  "-> Receiver MAC address, then rebuild/reflash the node");
    return ESP_OK;
}

void espnow_rx_get_mac(uint8_t mac[6])
{
    esp_wifi_get_mac(WIFI_IF_STA, mac);
}

uint8_t espnow_rx_get_channel(void)
{
    return s_channel;
}
