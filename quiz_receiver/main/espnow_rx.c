/**
 * @file espnow_rx.c
 * @brief Wi-Fi STA + ESP-NOW приёмник (квиз-приёмник, ESP32-C3).
 *
 * Приёмник работает в STA-режиме без подключения к точке доступа: канал
 * фиксируется вручную, ESP-NOW принимает пакеты от кнопок на этом канале.
 * Дополнительно можно подменить MAC STA, чтобы кнопки, уже прошитые под MAC
 * прежнего приёмника, продолжили работать без перепрошивки.
 */

#include "espnow_rx.h"

#include <stdio.h>
#include <string.h>

#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_now.h"
#include "esp_wifi.h"
#include "nvs_flash.h"

static const char *TAG = "espnow_rx";

static espnow_rx_cb_t s_callback;
static uint8_t s_channel;
static uint32_t s_invalid_packets;

/**
 * @brief Разобрать строку "AA:BB:CC:DD:EE:FF" (broadcast/нулевой MAC отвергаются).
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
 * @brief Callback ESP-NOW: проверка пакета.
 *
 * Вызывается из контекста задачи Wi-Fi, поэтому здесь нет блокирующих вызовов.
 */
static void espnow_recv_cb(const esp_now_recv_info_t *info, const uint8_t *data, int data_len)
{
    if ((info == NULL) || (info->src_addr == NULL) || (data == NULL)) {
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
    ESP_LOGI(TAG, "PRESS from " MACSTR " seq=%u battery=%u mV rssi=%d dBm",
             MAC2STR(info->src_addr), (unsigned)packet.seq, (unsigned)packet.battery_mv, rssi);

    if (s_callback != NULL) {
        s_callback(info->src_addr, &packet);
    }
}

esp_err_t espnow_rx_start(uint8_t channel, const char *sta_mac_override, espnow_rx_cb_t cb)
{
    s_callback = cb;
    s_channel = channel;

    /* NVS нужен Wi-Fi для хранения калибровочных данных PHY. */
    esp_err_t err = nvs_flash_init();
    if ((err == ESP_ERR_NVS_NO_FREE_PAGES) || (err == ESP_ERR_NVS_NEW_VERSION_FOUND)) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs_flash_init failed: %s (PHY calibration will not be cached)",
                 esp_err_to_name(err));
    }

    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "esp_netif_init failed");

    err = esp_event_loop_create_default();
    if ((err != ESP_OK) && (err != ESP_ERR_INVALID_STATE)) {
        ESP_LOGE(TAG, "esp_event_loop_create_default failed: %s", esp_err_to_name(err));
        return err;
    }

    if (esp_netif_create_default_wifi_sta() == NULL) {
        ESP_LOGE(TAG, "failed to create default Wi-Fi STA netif");
        return ESP_FAIL;
    }

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init_cfg), TAG, "esp_wifi_init failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG, "esp_wifi_set_storage failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "esp_wifi_set_mode failed");

    /* esp_wifi_set_mac разрешён только пока интерфейс выключен (до esp_wifi_start). */
    if ((sta_mac_override != NULL) && (sta_mac_override[0] != '\0')) {
        uint8_t override_mac[BUTTON_MAC_LEN];
        if (!parse_mac(sta_mac_override, override_mac)) {
            ESP_LOGE(TAG,
                     "CONFIG_QUIZ_STA_MAC_OVERRIDE=\"%s\" is invalid (expected AA:BB:CC:DD:EE:FF)",
                     sta_mac_override);
            return ESP_ERR_INVALID_ARG;
        }
        ESP_RETURN_ON_ERROR(esp_wifi_set_mac(WIFI_IF_STA, override_mac), TAG,
                            "esp_wifi_set_mac failed");
        ESP_LOGW(TAG, "STA MAC overridden to " MACSTR " (old nodes keep working, no reflash)",
                 MAC2STR(override_mac));
    }

    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "esp_wifi_start failed");

    /* Без энергосбережения: кнопка спит, пакет нужно услышать сразу. */
    ESP_RETURN_ON_ERROR(esp_wifi_set_ps(WIFI_PS_NONE), TAG, "esp_wifi_set_ps failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE), TAG,
                        "esp_wifi_set_channel(%u) failed", channel);

    ESP_RETURN_ON_ERROR(esp_now_init(), TAG, "esp_now_init failed");
    ESP_RETURN_ON_ERROR(esp_now_register_recv_cb(espnow_recv_cb), TAG,
                        "esp_now_register_recv_cb failed");

    uint8_t mac[6] = {0};
    ESP_RETURN_ON_ERROR(esp_wifi_get_mac(WIFI_IF_STA, mac), TAG, "esp_wifi_get_mac failed");

    ESP_LOGI(TAG, "ESP-NOW ready, channel %u, receiver STA MAC " MACSTR, channel, MAC2STR(mac));
    ESP_LOGI(TAG, "button nodes must use this MAC in CONFIG_BUTTON_NODE_RECEIVER_MAC");
    return ESP_OK;
}

void espnow_rx_get_mac(uint8_t mac[6])
{
    if (mac != NULL) {
        (void)esp_wifi_get_mac(WIFI_IF_STA, mac);
    }
}

uint8_t espnow_rx_get_channel(void)
{
    return s_channel;
}
