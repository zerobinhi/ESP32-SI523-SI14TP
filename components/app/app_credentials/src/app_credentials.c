/**
 * @file app_credentials.c
 * @brief Credential persistence and verification repository implementation.
 */

#include "app_credentials.h"
#include "svc_storage.h"
#include <esp_check.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <string.h>

static const char *TAG = "app_credentials";

static SemaphoreHandle_t s_cred_mutex = NULL;
static char s_passcode[LOCK_PASSCODE_LEN + 1] = {0};
static app_card_record_t s_cards[LOCK_MAX_CARDS] = {0};
static uint8_t s_card_count = 0;

static void cred_lock(void)
{
    if (s_cred_mutex != NULL)
    {
        xSemaphoreTake(s_cred_mutex, portMAX_DELAY);
    }
}

static void cred_unlock(void)
{
    if (s_cred_mutex != NULL)
    {
        xSemaphoreGive(s_cred_mutex);
    }
}

bool app_cred_is_valid_card_uid(const uint8_t *uid, uint8_t uid_len)
{
    if (uid == NULL || (uid_len != 4U && uid_len != 7U && uid_len != 10U))
    {
        return false;
    }
    for (uint8_t i = 0; i < uid_len; i++)
    {
        if (uid[i] != 0U)
        {
            return true;
        }
    }
    return false;
}

static uint64_t record_to_legacy_u64(const app_card_record_t *rec)
{
    if (rec == NULL || (rec->uid_len != 4U && rec->uid_len != 7U))
    {
        return 0ULL;
    }
    uint64_t v = 0ULL;
    for (uint8_t i = 0; i < rec->uid_len; i++)
    {
        v = (v << 8) | rec->uid[i];
    }
    return v;
}

static void make_normalized_record(const uint8_t *uid, uint8_t uid_len, app_card_record_t *out)
{
    memset(out, 0, sizeof(*out));
    out->uid_len = uid_len;
    memcpy(out->uid, uid, uid_len);
}

static uint8_t find_card_locked(const uint8_t *uid, uint8_t uid_len)
{
    for (uint8_t i = 0; i < s_card_count; i++)
    {
        if (s_cards[i].uid_len == uid_len && memcmp(s_cards[i].uid, uid, uid_len) == 0)
        {
            return (uint8_t)(i + 1U);
        }
    }
    return 0;
}

static esp_err_t persist_cards_locked(void)
{
    ESP_RETURN_ON_ERROR(svc_storage_set_blob(NULL, LOCK_NVS_NS_CARD, LOCK_NVS_KEY_CARD_RECS,
                                             s_cards, sizeof(s_cards)),
                        TAG, "Persist card records failed");
    ESP_RETURN_ON_ERROR(svc_storage_set_u8(NULL, LOCK_NVS_NS_CARD, LOCK_NVS_KEY_CARD_COUNT,
                                           s_card_count),
                        TAG, "Persist card count failed");
    return ESP_OK;
}

bool app_cred_is_valid_passcode(const char *passcode)
{
    if (passcode == NULL || strlen(passcode) != LOCK_PASSCODE_LEN)
    {
        return false;
    }
    for (size_t i = 0; i < LOCK_PASSCODE_LEN; i++)
    {
        if (passcode[i] < '0' || passcode[i] > '9')
        {
            return false;
        }
    }
    return true;
}

esp_err_t app_cred_init(void)
{
    if (s_cred_mutex == NULL)
    {
        s_cred_mutex = xSemaphoreCreateMutex();
        ESP_RETURN_ON_FALSE(s_cred_mutex != NULL, ESP_ERR_NO_MEM, TAG, "Credential mutex alloc failed");
    }

    char loaded_pwd[LOCK_PASSCODE_LEN + 1] = {0};
    size_t pwd_len = sizeof(loaded_pwd);
    esp_err_t pwd_err = svc_storage_get_str(NULL, LOCK_NVS_NS_TOUCH, LOCK_NVS_KEY_TOUCH_PASSCODE,
                                            loaded_pwd, &pwd_len);

    uint8_t loaded_cnt = 0;
    esp_err_t cnt_err = svc_storage_get_u8(NULL, LOCK_NVS_NS_CARD, LOCK_NVS_KEY_CARD_COUNT, &loaded_cnt);

    cred_lock();
    if (pwd_err == ESP_OK && app_cred_is_valid_passcode(loaded_pwd))
    {
        memcpy(s_passcode, loaded_pwd, sizeof(s_passcode));
        ESP_LOGI(TAG, "Touch passcode loaded from NVS");
    }
    else
    {
        ESP_LOGW(TAG, "Passcode missing/invalid (%s), applying default", esp_err_to_name(pwd_err));
        strncpy(s_passcode, LOCK_DEFAULT_PASSCODE, LOCK_PASSCODE_LEN);
        s_passcode[LOCK_PASSCODE_LEN] = '\0';
        esp_err_t save_err = svc_storage_set_str(NULL, LOCK_NVS_NS_TOUCH,
                                                 LOCK_NVS_KEY_TOUCH_PASSCODE, s_passcode);
        if (save_err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to persist default passcode: %s", esp_err_to_name(save_err));
        }
    }

    memset(s_cards, 0, sizeof(s_cards));
    s_card_count = 0;
    if (cnt_err == ESP_OK)
    {
        if (loaded_cnt > LOCK_MAX_CARDS)
        {
            ESP_LOGW(TAG, "Clamping card count %u -> %u", loaded_cnt, LOCK_MAX_CARDS);
            loaded_cnt = LOCK_MAX_CARDS;
        }
        size_t rec_len = sizeof(s_cards);
        esp_err_t rec_err = svc_storage_get_blob(NULL, LOCK_NVS_NS_CARD, LOCK_NVS_KEY_CARD_RECS,
                                                 s_cards, &rec_len);
        if (rec_err == ESP_OK && rec_len == sizeof(s_cards))
        {
            uint8_t valid_cnt = 0;
            for (uint8_t i = 0; i < loaded_cnt; i++)
            {
                if (app_cred_is_valid_card_uid(s_cards[i].uid, s_cards[i].uid_len))
                {
                    if (valid_cnt != i)
                    {
                        s_cards[valid_cnt] = s_cards[i];
                    }
                    valid_cnt++;
                }
            }
            if (valid_cnt < LOCK_MAX_CARDS)
            {
                memset(&s_cards[valid_cnt], 0, (size_t)(LOCK_MAX_CARDS - valid_cnt) * sizeof(app_card_record_t));
            }
            s_card_count = valid_cnt;
            ESP_LOGI(TAG, "Loaded %u RFID card records from NVS", s_card_count);
        }
        else if (rec_err == ESP_ERR_NVS_NOT_FOUND)
        {
            /* One-time migration from legacy uint64 card_ids blob */
            uint64_t legacy_ids[LOCK_MAX_CARDS] = {0};
            size_t legacy_len = sizeof(legacy_ids);
            esp_err_t leg_err = svc_storage_get_blob(NULL, LOCK_NVS_NS_CARD, LOCK_NVS_KEY_CARD_IDS,
                                                     legacy_ids, &legacy_len);
            if (leg_err == ESP_OK)
            {
                for (uint8_t i = 0; i < loaded_cnt && s_card_count < LOCK_MAX_CARDS; i++)
                {
                    if (legacy_ids[i] == 0ULL)
                    {
                        continue;
                    }
                    uint8_t len = (legacy_ids[i] > 0xFFFFFFFFULL) ? 7U : 4U;
                    app_card_record_t *dst = &s_cards[s_card_count++];
                    dst->uid_len = len;
                    for (uint8_t b = 0; b < len; b++)
                    {
                        dst->uid[b] = (uint8_t)((legacy_ids[i] >> (8U * (len - 1U - b))) & 0xFFU);
                    }
                }
                (void)persist_cards_locked();
                ESP_LOGI(TAG, "Migrated %u legacy RFID cards to 10-byte UID format", s_card_count);
            }
            else
            {
                ESP_LOGW(TAG, "Legacy card blob load failed (%s), resetting count", esp_err_to_name(leg_err));
                memset(s_cards, 0, sizeof(s_cards));
                s_card_count = 0;
            }
        }
        else
        {
            ESP_LOGW(TAG, "Card record load failed (%s, len=%zu), resetting", esp_err_to_name(rec_err), rec_len);
            memset(s_cards, 0, sizeof(s_cards));
            s_card_count = 0;
        }
    }
    else
    {
        ESP_LOGI(TAG, "No saved RFID cards found (%s)", esp_err_to_name(cnt_err));
    }
    cred_unlock();

    return ESP_OK;
}

esp_err_t app_cred_deinit(void)
{
    if (s_cred_mutex != NULL)
    {
        vSemaphoreDelete(s_cred_mutex);
        s_cred_mutex = NULL;
    }
    memset(s_passcode, 0, sizeof(s_passcode));
    memset(s_cards, 0, sizeof(s_cards));
    s_card_count = 0;
    return ESP_OK;
}

bool app_cred_verify_passcode(const char *candidate)
{
    if (!app_cred_is_valid_passcode(candidate))
    {
        return false;
    }
    cred_lock();
    bool ok = (strcmp(candidate, s_passcode) == 0);
    cred_unlock();
    return ok;
}

esp_err_t app_cred_get_passcode(char *out_buf, size_t buf_size)
{
    ESP_RETURN_ON_FALSE(out_buf != NULL && buf_size > 0, ESP_ERR_INVALID_ARG, TAG, "Invalid buffer");
    cred_lock();
    strncpy(out_buf, s_passcode, buf_size - 1U);
    out_buf[buf_size - 1U] = '\0';
    cred_unlock();
    return ESP_OK;
}

esp_err_t app_cred_set_passcode(const char *new_passcode)
{
    ESP_RETURN_ON_FALSE(app_cred_is_valid_passcode(new_passcode),
                        ESP_ERR_INVALID_ARG, TAG, "Passcode format invalid");

    ESP_RETURN_ON_ERROR(svc_storage_set_str(NULL, LOCK_NVS_NS_TOUCH,
                                            LOCK_NVS_KEY_TOUCH_PASSCODE, new_passcode),
                        TAG, "Failed to persist new passcode");

    cred_lock();
    memcpy(s_passcode, new_passcode, LOCK_PASSCODE_LEN + 1U);
    cred_unlock();
    return ESP_OK;
}

esp_err_t app_cred_format_card_hex(const app_card_record_t *rec, char *out_hex, size_t out_size)
{
    static const char k_hex[] = "0123456789ABCDEF";
    ESP_RETURN_ON_FALSE(rec != NULL && out_hex != NULL &&
                        app_cred_is_valid_card_uid(rec->uid, rec->uid_len),
                        ESP_ERR_INVALID_ARG, TAG, "Invalid card record");
    size_t needed = (size_t)rec->uid_len * 2U + 1U;
    ESP_RETURN_ON_FALSE(out_size >= needed, ESP_ERR_INVALID_SIZE, TAG, "Hex buffer too small");

    for (uint8_t i = 0; i < rec->uid_len; i++)
    {
        out_hex[i * 2U] = k_hex[(rec->uid[i] >> 4) & 0x0FU];
        out_hex[i * 2U + 1U] = k_hex[rec->uid[i] & 0x0FU];
    }
    out_hex[rec->uid_len * 2U] = '\0';
    return ESP_OK;
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return (int)(c - '0');
    if (c >= 'A' && c <= 'F') return (int)(c - 'A' + 10);
    if (c >= 'a' && c <= 'f') return (int)(c - 'a' + 10);
    return -1;
}

esp_err_t app_cred_parse_card_hex(const char *hex_str, app_card_record_t *out_rec)
{
    ESP_RETURN_ON_FALSE(hex_str != NULL && out_rec != NULL, ESP_ERR_INVALID_ARG, TAG, "NULL arg");
    size_t len = strlen(hex_str);
    if (len != 8U && len != 14U && len != 20U)
    {
        return ESP_ERR_INVALID_ARG;
    }

    app_card_record_t tmp = {.uid_len = (uint8_t)(len / 2U)};
    for (uint8_t i = 0; i < tmp.uid_len; i++)
    {
        int hi = hex_nibble(hex_str[i * 2U]);
        int lo = hex_nibble(hex_str[i * 2U + 1U]);
        if (hi < 0 || lo < 0)
        {
            return ESP_ERR_INVALID_ARG;
        }
        tmp.uid[i] = (uint8_t)((hi << 4) | lo);
    }
    if (!app_cred_is_valid_card_uid(tmp.uid, tmp.uid_len))
    {
        return ESP_ERR_INVALID_ARG;
    }
    *out_rec = tmp;
    return ESP_OK;
}

bool app_cred_verify_card(const uint8_t *uid, uint8_t uid_len)
{
    if (!app_cred_is_valid_card_uid(uid, uid_len))
    {
        return false;
    }
    cred_lock();
    bool found = (find_card_locked(uid, uid_len) != 0U);
    cred_unlock();
    return found;
}

app_cred_add_res_t app_cred_add_card(const uint8_t *uid, uint8_t uid_len)
{
    if (!app_cred_is_valid_card_uid(uid, uid_len))
    {
        return APP_CRED_ADD_ERR;
    }
    app_cred_add_res_t res = APP_CRED_ADD_ERR;

    cred_lock();
    if (find_card_locked(uid, uid_len) != 0U)
    {
        res = APP_CRED_ADD_EXISTS;
    }
    else if (s_card_count >= LOCK_MAX_CARDS)
    {
        res = APP_CRED_ADD_FULL;
    }
    else
    {
        uint8_t idx = s_card_count;
        make_normalized_record(uid, uid_len, &s_cards[idx]);
        s_card_count = (uint8_t)(idx + 1U);
        if (persist_cards_locked() == ESP_OK)
        {
            res = APP_CRED_ADD_OK;
        }
        else
        {
            /* Roll back RAM state so it remains consistent with NVS */
            memset(&s_cards[idx], 0, sizeof(s_cards[idx]));
            s_card_count = idx;
            res = APP_CRED_ADD_ERR;
        }
    }
    cred_unlock();
    return res;
}

bool app_cred_delete_card(const uint8_t *uid, uint8_t uid_len, esp_err_t *out_err)
{
    bool deleted = false;
    esp_err_t err = ESP_ERR_NOT_FOUND;

    if (!app_cred_is_valid_card_uid(uid, uid_len))
    {
        if (out_err != NULL)
        {
            *out_err = ESP_ERR_INVALID_ARG;
        }
        return false;
    }

    cred_lock();
    uint8_t pos_1based = find_card_locked(uid, uid_len);
    if (pos_1based != 0U)
    {
        uint8_t idx = (uint8_t)(pos_1based - 1U);
        app_card_record_t backup_cards[LOCK_MAX_CARDS];
        uint8_t backup_cnt = s_card_count;
        memcpy(backup_cards, s_cards, sizeof(backup_cards));

        for (uint8_t i = idx; (i + 1U) < s_card_count; i++)
        {
            s_cards[i] = s_cards[i + 1U];
        }
        memset(&s_cards[--s_card_count], 0, sizeof(s_cards[0]));

        err = persist_cards_locked();
        if (err == ESP_OK)
        {
            deleted = true;
        }
        else
        {
            memcpy(s_cards, backup_cards, sizeof(s_cards));
            s_card_count = backup_cnt;
        }
    }
    cred_unlock();

    if (out_err != NULL)
    {
        *out_err = err;
    }
    return deleted;
}

bool app_cred_delete_card_legacy_u64(uint64_t legacy_id, esp_err_t *out_err)
{
    app_card_record_t matched = {0};
    bool found = false;

    cred_lock();
    for (uint8_t i = 0; i < s_card_count; i++)
    {
        if (record_to_legacy_u64(&s_cards[i]) == legacy_id)
        {
            matched = s_cards[i];
            found = true;
            break;
        }
    }
    cred_unlock();

    if (!found)
    {
        if (out_err != NULL)
        {
            *out_err = ESP_ERR_NOT_FOUND;
        }
        return false;
    }
    return app_cred_delete_card(matched.uid, matched.uid_len, out_err);
}

esp_err_t app_cred_clear_cards(void)
{
    cred_lock();
    app_card_record_t backup_cards[LOCK_MAX_CARDS];
    uint8_t backup_cnt = s_card_count;
    memcpy(backup_cards, s_cards, sizeof(backup_cards));

    memset(s_cards, 0, sizeof(s_cards));
    s_card_count = 0;
    esp_err_t err = persist_cards_locked();
    if (err != ESP_OK)
    {
        memcpy(s_cards, backup_cards, sizeof(s_cards));
        s_card_count = backup_cnt;
    }
    cred_unlock();
    return err;
}

uint8_t app_cred_get_card_count(void)
{
    cred_lock();
    uint8_t cnt = s_card_count;
    cred_unlock();
    return cnt;
}

size_t app_cred_get_cards_snapshot(app_card_record_t *out_records, size_t max_count)
{
    if (out_records == NULL || max_count == 0U)
    {
        return 0;
    }
    cred_lock();
    size_t count = (s_card_count < max_count) ? s_card_count : max_count;
    if (count > 0U)
    {
        memcpy(out_records, s_cards, count * sizeof(app_card_record_t));
    }
    cred_unlock();
    return count;
}
