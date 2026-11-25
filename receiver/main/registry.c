/**
 * @file registry.c
 * @brief Реестр MAC -> клавиша с сохранением в NVS.
 */

#include "registry.h"

#include <string.h>

#include "class/hid/hid.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "registry";

/** Очередь назначения клавиш (порядок из ТЗ). */
static const uint8_t s_key_queue[] = {
    HID_KEY_Q, HID_KEY_W, HID_KEY_E, HID_KEY_R, HID_KEY_T, HID_KEY_Y, HID_KEY_U, HID_KEY_I,
    HID_KEY_O, HID_KEY_P,
    HID_KEY_A, HID_KEY_S, HID_KEY_D, HID_KEY_F, HID_KEY_G, HID_KEY_H, HID_KEY_J, HID_KEY_K,
    HID_KEY_L,
    HID_KEY_Z, HID_KEY_X, HID_KEY_C, HID_KEY_V, HID_KEY_B, HID_KEY_N, HID_KEY_M,
    HID_KEY_1, HID_KEY_2, HID_KEY_3, HID_KEY_4, HID_KEY_5, HID_KEY_6, HID_KEY_7, HID_KEY_8,
    HID_KEY_9, HID_KEY_0,
};

#define KEY_QUEUE_LEN (sizeof(s_key_queue) / sizeof(s_key_queue[0]))
_Static_assert(KEY_QUEUE_LEN >= NVS_STORE_MAX_DEVICES,
               "очередь клавиш должна покрывать максимальное число устройств");

static nvs_store_entry_t s_entries[NVS_STORE_MAX_DEVICES];
static size_t s_count;
static SemaphoreHandle_t s_lock;

static inline void registry_lock(void)
{
    if (s_lock != NULL) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
}

static inline void registry_unlock(void)
{
    if (s_lock != NULL) {
        xSemaphoreGive(s_lock);
    }
}

static int registry_find(const uint8_t mac[6])
{
    for (size_t i = 0; i < s_count; i++) {
        if (memcmp(s_entries[i].mac, mac, sizeof(s_entries[i].mac)) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static bool key_is_used(uint8_t keycode)
{
    for (size_t i = 0; i < s_count; i++) {
        if (s_entries[i].keycode == keycode) {
            return true;
        }
    }
    return false;
}

esp_err_t registry_init(void)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    registry_lock();
    s_count = 0;
    memset(s_entries, 0, sizeof(s_entries));

    esp_err_t err = nvs_store_load(s_entries, NVS_STORE_MAX_DEVICES, &s_count);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "failed to load registry: %s", esp_err_to_name(err));
        s_count = 0;
    }
    registry_unlock();

    ESP_LOGI(TAG, "registry initialized: %u device(s)", (unsigned)s_count);
    return err;
}

bool registry_lookup(const uint8_t mac[6], uint8_t *keycode)
{
    bool found = false;

    registry_lock();
    int index = registry_find(mac);
    if (index >= 0) {
        found = true;
        if (keycode != NULL) {
            *keycode = s_entries[index].keycode;
        }
    }
    registry_unlock();

    return found;
}

uint8_t registry_get_or_assign(const uint8_t mac[6], bool *newly_assigned)
{
    if (newly_assigned != NULL) {
        *newly_assigned = false;
    }

    registry_lock();

    int index = registry_find(mac);
    if (index >= 0) {
        uint8_t keycode = s_entries[index].keycode;
        registry_unlock();
        return keycode;
    }

    if (s_count >= NVS_STORE_MAX_DEVICES) {
        registry_unlock();
        ESP_LOGW(TAG, "registry is full (%u devices), new device ignored", NVS_STORE_MAX_DEVICES);
        return REGISTRY_NO_KEY;
    }

    uint8_t keycode = REGISTRY_NO_KEY;
    for (size_t i = 0; i < KEY_QUEUE_LEN; i++) {
        if (!key_is_used(s_key_queue[i])) {
            keycode = s_key_queue[i];
            break;
        }
    }
    if (keycode == REGISTRY_NO_KEY) {
        registry_unlock();
        ESP_LOGW(TAG, "no free key in assignment queue");
        return REGISTRY_NO_KEY;
    }

    nvs_store_entry_t *entry = &s_entries[s_count];
    memcpy(entry->mac, mac, sizeof(entry->mac));
    entry->keycode = keycode;
    s_count++;

    esp_err_t err = nvs_store_save(s_entries, s_count);
    if (err != ESP_OK) {
        /* Реестр остаётся рабочим в RAM, но после перезагрузки назначение потеряется. */
        ESP_LOGE(TAG, "registry save failed: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "assigned key '%c' (0x%02X) to " MACSTR " [%u/%u]",
                 registry_key_char(keycode), keycode, MAC2STR(mac), (unsigned)s_count,
                 NVS_STORE_MAX_DEVICES);
    }

    registry_unlock();

    if (newly_assigned != NULL) {
        *newly_assigned = true;
    }
    return keycode;
}

size_t registry_count(void)
{
    registry_lock();
    size_t count = s_count;
    registry_unlock();
    return count;
}

size_t registry_snapshot(nvs_store_entry_t *out, size_t capacity)
{
    if (out == NULL) {
        return 0;
    }

    registry_lock();
    size_t count = s_count < capacity ? s_count : capacity;
    memcpy(out, s_entries, count * sizeof(nvs_store_entry_t));
    registry_unlock();
    return count;
}

esp_err_t registry_reset(void)
{
    registry_lock();
    s_count = 0;
    memset(s_entries, 0, sizeof(s_entries));
    esp_err_t err = nvs_store_erase();
    registry_unlock();

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "registry cleared (NVS + RAM)");
    }
    return err;
}

char registry_key_char(uint8_t keycode)
{
    if (keycode >= HID_KEY_A && keycode <= HID_KEY_Z) {
        return (char)('a' + (keycode - HID_KEY_A));
    }
    if (keycode >= HID_KEY_1 && keycode <= HID_KEY_9) {
        return (char)('1' + (keycode - HID_KEY_1));
    }
    if (keycode == HID_KEY_0) {
        return '0';
    }
    return '?';
}
