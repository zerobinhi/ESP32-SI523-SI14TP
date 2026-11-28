/**
 * @file svc_storage.c
 * @brief Non-Volatile Storage service implementation.
 */

#include "svc_storage.h"
#include <esp_check.h>
#include <esp_log.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <string.h>

static const char *TAG = "svc_storage";

esp_err_t svc_storage_init(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND)
    {
        ESP_LOGW(TAG, "NVS requires erase (%s), formatting...", esp_err_to_name(ret));
        ESP_RETURN_ON_ERROR(nvs_flash_erase(), TAG, "NVS erase failed");
        ret = nvs_flash_init();
    }

    if (ret == ESP_OK)
    {
        ESP_LOGI(TAG, "NVS initialized (partition: %s)", NVS_DEFAULT_PART_NAME);
    }
    else
    {
        ESP_LOGE(TAG, "NVS init failed: %s", esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t svc_storage_deinit(void)
{
    esp_err_t ret = nvs_flash_deinit();
    if (ret != ESP_OK)
    {
        ESP_LOGE(TAG, "NVS deinit failed: %s", esp_err_to_name(ret));
    }
    return ret;
}

static esp_err_t open_ns(const char *part_name, const char *ns_name,
                       nvs_open_mode_t mode, nvs_handle_t *out_handle)
{
    ESP_RETURN_ON_FALSE(ns_name != NULL && out_handle != NULL, ESP_ERR_INVALID_ARG, TAG, "Invalid NVS open arg");

    const char *actual_part = (part_name == NULL) ? NVS_DEFAULT_PART_NAME : part_name;
    esp_err_t ret = nvs_open_from_partition(actual_part, ns_name, mode, out_handle);
    if (ret != ESP_OK)
    {
        if (mode == NVS_READONLY && ret == ESP_ERR_NVS_NOT_FOUND)
        {
            ESP_LOGD(TAG, "Namespace '%s' not created yet in '%s'", ns_name, actual_part);
        }
        else
        {
            ESP_LOGE(TAG, "Open namespace failed [part=%s, ns=%s]: %s",
                     actual_part, ns_name, esp_err_to_name(ret));
        }
    }
    return ret;
}

esp_err_t svc_storage_set_str(const char *part_name, const char *ns_name, const char *key, const char *value)
{
    ESP_RETURN_ON_FALSE(key != NULL && value != NULL, ESP_ERR_INVALID_ARG, TAG, "Invalid str arg");
    nvs_handle_t handle = 0;
    ESP_RETURN_ON_ERROR(open_ns(part_name, ns_name, NVS_READWRITE, &handle), TAG, "open_ns failed");

    esp_err_t ret = nvs_set_str(handle, key, value);
    if (ret == ESP_OK)
    {
        ret = nvs_commit(handle);
    }
    if (ret == ESP_OK)
    {
        ESP_LOGI(TAG, "Saved str [%s/%s] (len=%zu)", ns_name, key, strlen(value));
    }
    else
    {
        ESP_LOGE(TAG, "Save str [%s/%s] failed: %s", ns_name, key, esp_err_to_name(ret));
    }
    nvs_close(handle);
    return ret;
}

esp_err_t svc_storage_get_str(const char *part_name, const char *ns_name, const char *key, char *out_buf, size_t *buf_len)
{
    ESP_RETURN_ON_FALSE(key != NULL && out_buf != NULL && buf_len != NULL,
                        ESP_ERR_INVALID_ARG, TAG, "Invalid get_str arg");
    nvs_handle_t handle = 0;
    esp_err_t ret = open_ns(part_name, ns_name, NVS_READONLY, &handle);
    if (ret != ESP_OK)
    {
        return ret;
    }

    ret = nvs_get_str(handle, key, out_buf, buf_len);
    if (ret == ESP_OK)
    {
        ESP_LOGD(TAG, "Read str [%s/%s] (len=%zu)", ns_name, key, *buf_len);
    }
    else if (ret == ESP_ERR_NVS_NOT_FOUND)
    {
        ESP_LOGD(TAG, "Str [%s/%s] not found", ns_name, key);
    }
    else
    {
        ESP_LOGE(TAG, "Read str [%s/%s] failed: %s", ns_name, key, esp_err_to_name(ret));
    }
    nvs_close(handle);
    return ret;
}

esp_err_t svc_storage_set_blob(const char *part_name, const char *ns_name, const char *key, const void *value, size_t value_size)
{
    ESP_RETURN_ON_FALSE(key != NULL && value != NULL && value_size > 0U,
                        ESP_ERR_INVALID_ARG, TAG, "Invalid blob arg");
    nvs_handle_t handle = 0;
    ESP_RETURN_ON_ERROR(open_ns(part_name, ns_name, NVS_READWRITE, &handle), TAG, "open_ns failed");

    esp_err_t ret = nvs_set_blob(handle, key, value, value_size);
    if (ret == ESP_OK)
    {
        ret = nvs_commit(handle);
    }
    if (ret == ESP_OK)
    {
        ESP_LOGI(TAG, "Saved blob [%s/%s] (%zu bytes)", ns_name, key, value_size);
    }
    else
    {
        ESP_LOGE(TAG, "Save blob [%s/%s] failed: %s", ns_name, key, esp_err_to_name(ret));
    }
    nvs_close(handle);
    return ret;
}

esp_err_t svc_storage_get_blob(const char *part_name, const char *ns_name, const char *key, void *out_buf, size_t *buf_size)
{
    ESP_RETURN_ON_FALSE(key != NULL && out_buf != NULL && buf_size != NULL && *buf_size > 0U,
                        ESP_ERR_INVALID_ARG, TAG, "Invalid get_blob arg");
    nvs_handle_t handle = 0;
    esp_err_t ret = open_ns(part_name, ns_name, NVS_READONLY, &handle);
    if (ret != ESP_OK)
    {
        return ret;
    }

    ret = nvs_get_blob(handle, key, out_buf, buf_size);
    if (ret == ESP_OK)
    {
        ESP_LOGD(TAG, "Read blob [%s/%s] (%zu bytes)", ns_name, key, *buf_size);
    }
    else if (ret == ESP_ERR_NVS_NOT_FOUND)
    {
        ESP_LOGD(TAG, "Blob [%s/%s] not found", ns_name, key);
    }
    else
    {
        ESP_LOGE(TAG, "Read blob [%s/%s] failed: %s", ns_name, key, esp_err_to_name(ret));
    }
    nvs_close(handle);
    return ret;
}
