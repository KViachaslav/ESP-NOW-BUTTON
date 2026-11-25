/**
 * @file nvs_store.c
 * @brief Низкоуровневое хранение реестра устройств в NVS (namespace "btn_reg").
 *
 * Вся таблица хранится одним blob-ом с заголовком (magic + version + count).
 * Это позволяет атомарно обновлять реестр и легко проверять его валидность
 * после перепрошивки/обновления формата.
 */

#include "nvs_store.h"

#include <string.h>

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "nvs_store";

#define NVS_NAMESPACE "btn_reg"
#define NVS_KEY_TABLE "table"

/** "BTN1" - маркер корректного blob-а. */
#define TABLE_MAGIC 0x42544E31u
#define TABLE_VERSION 1u

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint16_t version;
    uint16_t count;
    nvs_store_entry_t entries[NVS_STORE_MAX_DEVICES];
} registry_blob_t;

esp_err_t nvs_store_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS partition is invalid (%s), erasing", esp_err_to_name(err));
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_flash_init failed: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t nvs_store_load(nvs_store_entry_t *entries, size_t capacity, size_t *count)
{
    if (entries == NULL || count == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *count = 0;

    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "no saved registry yet");
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }

    registry_blob_t blob;
    size_t blob_size = sizeof(blob);
    err = nvs_get_blob(handle, NVS_KEY_TABLE, &blob, &blob_size);
    nvs_close(handle);

    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_get_blob failed: %s", esp_err_to_name(err));
        return err;
    }

    if (blob_size != sizeof(blob) || blob.magic != TABLE_MAGIC ||
        blob.version != TABLE_VERSION || blob.count > NVS_STORE_MAX_DEVICES ||
        blob.count > capacity) {
        ESP_LOGW(TAG, "registry blob is invalid (size=%u magic=0x%08lx version=%u count=%u)",
                 (unsigned)blob_size, (unsigned long)blob.magic, (unsigned)blob.version,
                 (unsigned)blob.count);
        return ESP_OK;
    }

    memcpy(entries, blob.entries, blob.count * sizeof(nvs_store_entry_t));
    *count = blob.count;
    return ESP_OK;
}

esp_err_t nvs_store_save(const nvs_store_entry_t *entries, size_t count)
{
    if (entries == NULL || count > NVS_STORE_MAX_DEVICES) {
        return ESP_ERR_INVALID_ARG;
    }

    registry_blob_t blob = {0};
    blob.magic = TABLE_MAGIC;
    blob.version = TABLE_VERSION;
    blob.count = (uint16_t)count;
    memcpy(blob.entries, entries, count * sizeof(nvs_store_entry_t));

    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open failed: %s", esp_err_to_name(err));
        return err;
    }

    err = nvs_set_blob(handle, NVS_KEY_TABLE, &blob, sizeof(blob));
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "failed to save registry: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t nvs_store_erase(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open failed: %s", esp_err_to_name(err));
        return err;
    }

    err = nvs_erase_key(handle, NVS_KEY_TABLE);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "failed to erase registry: %s", esp_err_to_name(err));
    }
    return err;
}
