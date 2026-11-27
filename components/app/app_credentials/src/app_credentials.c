/**
 * @file app_credentials.c
 * @brief Atomic credential persistence and verification repository implementation.
 */

#include "app_credentials.h"
#include "svc_storage.h"
#include <esp_check.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <string.h>

static const char *TAG = "app_credentials";

#define APP_CRED_CARD_STORE_MAGIC   0x43524432UL /* 'CRD2' */
#define APP_CRED_CARD_STORE_VERSION 1U

typedef struct
{
    uint32_t magic;
    uint16_t version;
    uint16_t count;
    app_card_record_t items[LOCK_MAX_CARDS];
} app_card_store_t;

static SemaphoreHandle_t s_cred_mutex = NULL;
static char s_passcode[LOCK_PASSCODE_BUF_LEN] = {0};
static app_card_record_t s_cards[LOCK_MAX_CARDS] = {0};
static uint8_t s_card_count = 0;

static void secure_zero(void *ptr, size_t len)
{
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    while (len-- > 0U)
    {
        *p++ = 0U;
    }
}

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
    uint64_t val = 0ULL;
    for (uint8_t i = 0; i < rec->uid_len; i++)
    {
        val = (val << 8) | rec->uid[i];
    }
    return val;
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
    return 0U;
}

static esp_err_t persist_cards_locked(void)
{
    app_card_store_t store = {
        .magic = APP_CRED_CARD_STORE_MAGIC,
        .version = APP_CRED_CARD_STORE_VERSION,
        .count = s_card_count,
    };
    if (s_card_count > 0U)
    {
        memcpy(store.items, s_cards, (size_t)s_card_count * sizeof(app_card_record_t));
    }

    /* Single versioned blob write keeps count and UID entries atomic across power loss */
    ESP_RETURN_ON_ERROR(svc_storage_set_blob(NULL, LOCK_NVS_NS_AUTH, LOCK_NVS_KEY_CARDS,
                                             &store, sizeof(store)),
                        TAG, "Persist card store failed");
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

    char loaded_pwd[LOCK_PASSCODE_BUF_LEN] = {0};
    size_t pwd_len = sizeof(loaded_pwd);
    esp_err_t pwd_err = svc_storage_get_str(NULL, LOCK_NVS_NS_AUTH, LOCK_NVS_KEY_PIN,
                                            loaded_pwd, &pwd_len);

    app_card_store_t store = {0};
    size_t store_len = sizeof(store);
    esp_err_t store_err = svc_storage_get_blob(NULL, LOCK_NVS_NS_AUTH, LOCK_NVS_KEY_CARDS,
                                               &store, &store_len);

    cred_lock();
    if (pwd_err == ESP_OK && app_cred_is_valid_passcode(loaded_pwd))
    {
        memcpy(s_passcode, loaded_pwd, sizeof(s_passcode));
        ESP_LOGI(TAG, "Passcode loaded from NVS");
    }
    else
    {
        ESP_LOGW(TAG, "Passcode missing or invalid (%s), applying default", esp_err_to_name(pwd_err));
        strncpy(s_passcode, LOCK_DEFAULT_PASSCODE, LOCK_PASSCODE_LEN);
        s_passcode[LOCK_PASSCODE_LEN] = '\0';
        esp_err_t save_err = svc_storage_set_str(NULL, LOCK_NVS_NS_AUTH,
                                                 LOCK_NVS_KEY_PIN, s_passcode);
        if (save_err != ESP_OK)
        {
            ESP_LOGE(TAG, "Persist default passcode failed (%s)", esp_err_to_name(save_err));
        }
    }

    memset(s_cards, 0, sizeof(s_cards));
    s_card_count = 0U;

    if (store_err == ESP_OK &&
        store_len == sizeof(store) &&
        store.magic == APP_CRED_CARD_STORE_MAGIC &&
        store.version == APP_CRED_CARD_STORE_VERSION)
    {
        uint16_t raw_cnt = (store.count <= LOCK_MAX_CARDS) ? store.count : LOCK_MAX_CARDS;
        uint8_t valid_cnt = 0U;
        for (uint16_t i = 0; i < raw_cnt; i++)
        {
            if (app_cred_is_valid_card_uid(store.items[i].uid, store.items[i].uid_len))
            {
                make_normalized_record(store.items[i].uid, store.items[i].uid_len, &s_cards[valid_cnt++]);
            }
        }
        s_card_count = valid_cnt;
        ESP_LOGI(TAG, "Loaded %u RFID card records from NVS", s_card_count);
    }
    else
    {
        if (store_err != ESP_ERR_NVS_NOT_FOUND)
        {
            ESP_LOGW(TAG, "Card store invalid or missing (%s, len=%zu), resetting",
                     esp_err_to_name(store_err), store_len);
        }
        else
        {
            ESP_LOGI(TAG, "No saved RFID card store found, initializing empty store");
        }
        (void)persist_cards_locked();
    }
    cred_unlock();
    secure_zero(loaded_pwd, sizeof(loaded_pwd));

    return ESP_OK;
}

esp_err_t app_cred_deinit(void)
{
    SemaphoreHandle_t mtx = s_cred_mutex;
    if (mtx != NULL)
    {
        xSemaphoreTake(mtx, portMAX_DELAY);
    }
    secure_zero(s_passcode, sizeof(s_passcode));
    secure_zero(s_cards, sizeof(s_cards));
    s_card_count = 0U;
    s_cred_mutex = NULL;
    if (mtx != NULL)
    {
        xSemaphoreGive(mtx);
        vSemaphoreDelete(mtx);
    }
    return ESP_OK;
}

bool app_cred_verify_passcode(const char *candidate)
{
    if (!app_cred_is_valid_passcode(candidate))
    {
        return false;
    }
    cred_lock();
    uint8_t diff = 0U;
    for (size_t i = 0; i < LOCK_PASSCODE_LEN; i++)
    {
        diff |= (uint8_t)(candidate[i] ^ s_passcode[i]);
    }
    cred_unlock();
    return (diff == 0U);
}

esp_err_t app_cred_get_passcode(char *out_buf, size_t buf_size)
{
    ESP_RETURN_ON_FALSE(out_buf != NULL && buf_size > 0U, ESP_ERR_INVALID_ARG, TAG, "Invalid buffer");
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

    ESP_RETURN_ON_ERROR(svc_storage_set_str(NULL, LOCK_NVS_NS_AUTH,
                                            LOCK_NVS_KEY_PIN, new_passcode),
                        TAG, "Persist new passcode failed");

    cred_lock();
    memcpy(s_passcode, new_passcode, LOCK_PASSCODE_BUF_LEN);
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
    if (c >= '0' && c <= '9')
    {
        return (int)(c - '0');
    }
    if (c >= 'A' && c <= 'F')
    {
        return (int)(c - 'A' + 10);
    }
    if (c >= 'a' && c <= 'f')
    {
        return (int)(c - 'a' + 10);
    }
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

static bool delete_card_locked(const uint8_t *uid, uint8_t uid_len, esp_err_t *out_err)
{
    bool deleted = false;
    esp_err_t err = ESP_ERR_NOT_FOUND;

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

    if (out_err != NULL)
    {
        *out_err = err;
    }
    return deleted;
}

bool app_cred_delete_card(const uint8_t *uid, uint8_t uid_len, esp_err_t *out_err)
{
    if (!app_cred_is_valid_card_uid(uid, uid_len))
    {
        if (out_err != NULL)
        {
            *out_err = ESP_ERR_INVALID_ARG;
        }
        return false;
    }

    cred_lock();
    bool deleted = delete_card_locked(uid, uid_len, out_err);
    cred_unlock();
    return deleted;
}

bool app_cred_delete_card_legacy_u64(uint64_t legacy_id, esp_err_t *out_err)
{
    bool deleted = false;

    cred_lock();
    int match_idx = -1;
    for (uint8_t i = 0; i < s_card_count; i++)
    {
        if (record_to_legacy_u64(&s_cards[i]) == legacy_id)
        {
            match_idx = (int)i;
            break;
        }
    }
    if (match_idx < 0)
    {
        if (out_err != NULL)
        {
            *out_err = ESP_ERR_NOT_FOUND;
        }
    }
    else
    {
        app_card_record_t matched = s_cards[match_idx];
        deleted = delete_card_locked(matched.uid, matched.uid_len, out_err);
    }
    cred_unlock();

    return deleted;
}

esp_err_t app_cred_clear_cards(void)
{
    cred_lock();
    app_card_record_t backup_cards[LOCK_MAX_CARDS];
    uint8_t backup_cnt = s_card_count;
    memcpy(backup_cards, s_cards, sizeof(backup_cards));

    memset(s_cards, 0, sizeof(s_cards));
    s_card_count = 0U;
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
        return 0U;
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
