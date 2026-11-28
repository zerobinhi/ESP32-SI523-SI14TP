/**
 * @file drv_zw111.c
 * @brief Pure ZW111 fingerprint module UART protocol driver.
 */

#include "drv_zw111.h"
#include "bsp_board.h"
#include "lock_config.h"
#include <driver/gpio.h>
#include <driver/uart.h>
#include <esp_check.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <string.h>

static const char *TAG = "drv_zw111";

/* ---------------- ZW111 Frame & Command Constants ---------------- */
static const uint8_t k_frame_header[2] = {0xEFU, 0x01U};

#define ZW111_CHECKSUM_LEN            2U
#define ZW111_CHECKSUM_START_INDEX    6U
#define ZW111_PACKET_CMD              0x01U
#define ZW111_PACKET_RESPONSE         0x07U

#define ZW111_CMD_DELET_CHAR          0x0CU
#define ZW111_CMD_EMPTY               0x0DU
#define ZW111_CMD_READ_INDEX_TABLE    0x1FU
#define ZW111_CMD_CANCEL              0x30U
#define ZW111_CMD_AUTO_ENROLL         0x31U
#define ZW111_CMD_AUTO_IDENTIFY       0x32U
#define ZW111_CMD_SLEEP               0x33U

#define ZW111_BOOT_READY_BYTE         0x55U
#define ZW111_BAUD_FALLBACK           57600
#define ZW111_BOOT_FALLBACK_US        180000LL
#define ZW111_BOOT_WAIT_MS            200U
#define ZW111_READ_INDEX_TIMEOUT_MS   1500U
#define ZW111_UART_IDLE_TIMEOUT_MS    25000U
#define ZW111_BUSY_WAIT_TIMEOUT_MS    2000U
#define ZW111_OFF_WAIT_TIMEOUT_MS     500U
#define ZW111_VERIFY_SLEEP_DELAY_US   (600ULL * 1000ULL)
#define ZW111_UART_BUF_SIZE           1024
#define ZW111_UART_QUEUE_LEN          8
#define ZW111_RX_BUF_SIZE             256U
#define ZW111_VERIFY_SCORE_LEVEL      2U
#define ZW111_VERIFY_ID_ALL           0xFFFFU
#define ZW111_INDEX_PKT_MIN_LEN       44U /* 9B header + 1B code + 32B index + 2B checksum */

/* Datasheet Sec 3.3.2.1 / 3.3.2.3 option bitmasks & confirmation codes */
#define ZW111_ENROLL_OPT_LED_OFF      (1U << 0) /* Turn LED off after capture */
#define ZW111_ENROLL_OPT_NO_DUP       (1U << 4) /* Reject duplicate template */
#define ZW111_IDENTIFY_OPT_LED_OFF    (1U << 0)

#define ZW111_ACK_OK                  0x00U
#define ZW111_ACK_LIB_FULL            0x1FU
#define ZW111_ACK_LIB_EMPTY           0x24U
#define ZW111_ACK_TIMEOUT             0x26U
#define ZW111_ACK_DUP_FINGER          0x27U

#define ZW111_STEP_CMD_ACK            0x00U
#define ZW111_STEP_CAPTURE            0x01U
#define ZW111_STEP_GEN_CHAR           0x02U
#define ZW111_STEP_LIFT_FINGER        0x03U
#define ZW111_STEP_IDENTIFY           0x05U
#define ZW111_STEP_REG_MODEL          0x06U

#define ZW111_NOTIFY_TOUCH_BIT        (1UL << 0)
#define ZW111_NOTIFY_SLEEP_TMR_BIT    (1UL << 1)
#define ZW111_NOTIFY_STOP_BIT         (1UL << 2)
#define ZW111_NOTIFY_ALL_BITS         (ZW111_NOTIFY_TOUCH_BIT | ZW111_NOTIFY_SLEEP_TMR_BIT | ZW111_NOTIFY_STOP_BIT)
#define ZW111_TASK_STOP_WAIT_MS       300U

typedef enum
{
    ZW111_STATE_INIT = 0,
    ZW111_STATE_READ_INDEX,
    ZW111_STATE_ENROLL,
    ZW111_STATE_DELETE,
    ZW111_STATE_VERIFY,
    ZW111_STATE_CANCEL,
    ZW111_STATE_SLEEP,
} zw111_state_t;

typedef enum
{
    ZW111_OP_NONE = 0,
    ZW111_OP_ENROLL,
    ZW111_OP_CANCEL_ENROLL,
    ZW111_OP_DELETE,
    ZW111_OP_CLEAR_ALL,
} zw111_pending_op_t;

typedef struct
{
    zw111_state_t state;
    bool power;
    bool busy;
    uint8_t device_addr[4];
    uint8_t finger_ids[DRV_ZW111_MAX_FINGERS];
    uint8_t finger_count;
} zw111_ctx_t;

typedef struct
{
    bool valid;
    drv_zw111_event_t evt;
} zw111_pending_evt_t;

static zw111_ctx_t s_dev = {0};
static SemaphoreHandle_t s_mutex = NULL;
static QueueHandle_t s_uart_queue = NULL;
static TaskHandle_t s_uart_task = NULL;
static TaskHandle_t s_main_task = NULL;
static SemaphoreHandle_t s_uart_exit_sem = NULL;
static SemaphoreHandle_t s_main_exit_sem = NULL;
static esp_timer_handle_t s_verify_sleep_timer = NULL;
static bool s_isr_attached = false;
static volatile bool s_deiniting = false;
static volatile bool s_uart_exiting = false;
static volatile bool s_uart_abort_req = false;

static drv_zw111_event_cb_t s_event_cb = NULL;
static void *s_event_ctx = NULL;

static uint32_t s_baud_rate = LOCK_ZW111_BAUD_RATE;
static bool s_baud_locked = false;
static bool s_baud_retry_used = false;
static bool s_boot_byte_seen = false;
static int64_t s_power_on_us = 0;
static zw111_pending_op_t s_pending_op = ZW111_OP_NONE;
static uint8_t s_delete_id = 0;
static uint8_t s_enroll_target_id = 0xFFU;

static void uart_task(void *arg);

static void zw111_lock(void)
{
    if (s_mutex != NULL)
    {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
    }
}

static void zw111_unlock(void)
{
    if (s_mutex != NULL)
    {
        xSemaphoreGive(s_mutex);
    }
}

static const char *state_name(zw111_state_t st)
{
    switch (st)
    {
    case ZW111_STATE_INIT:       return "Initial";
    case ZW111_STATE_READ_INDEX: return "ReadIndex";
    case ZW111_STATE_ENROLL:     return "Enroll";
    case ZW111_STATE_DELETE:     return "Delete";
    case ZW111_STATE_VERIFY:     return "Verify";
    case ZW111_STATE_CANCEL:     return "Cancel";
    case ZW111_STATE_SLEEP:      return "Sleep";
    default:                     return "Unknown";
    }
}

static void emit_event(const drv_zw111_event_t *evt)
{
    if (evt != NULL && s_event_cb != NULL)
    {
        s_event_cb(evt, s_event_ctx);
    }
}

static void set_enroll_done_evt(zw111_pending_evt_t *out, drv_zw111_enroll_status_t status, int16_t id)
{
    if (out == NULL)
    {
        return;
    }
    out->valid = true;
    out->evt.type = DRV_ZW111_EVT_ENROLL_DONE;
    out->evt.enroll.status = status;
    out->evt.enroll.step = 0;
    out->evt.enroll.total_steps = DRV_ZW111_ENROLL_STEPS;
    out->evt.enroll.finger_id = id;
}

static void clear_pending_op_locked(void)
{
    s_pending_op = ZW111_OP_NONE;
}

static void collect_abort_event_locked(zw111_pending_evt_t *out)
{
    if (out == NULL)
    {
        return;
    }
    out->valid = false;
    if (s_pending_op == ZW111_OP_ENROLL ||
        (s_dev.state == ZW111_STATE_ENROLL && s_pending_op != ZW111_OP_CANCEL_ENROLL))
    {
        set_enroll_done_evt(out, DRV_ZW111_ENROLL_FAIL, -1);
    }
    else if (s_pending_op == ZW111_OP_DELETE)
    {
        out->valid = true;
        out->evt.type = DRV_ZW111_EVT_DELETE_DONE;
        out->evt.manage.success = false;
        out->evt.manage.finger_id = (int16_t)s_delete_id;
    }
    else if (s_pending_op == ZW111_OP_CLEAR_ALL)
    {
        out->valid = true;
        out->evt.type = DRV_ZW111_EVT_CLEAR_DONE;
        out->evt.manage.success = false;
        out->evt.manage.finger_id = -1;
    }
}

static uint16_t calc_checksum(const uint8_t *frame, uint16_t frame_len)
{
    if (frame == NULL || frame_len < ZW111_CHECKSUM_START_INDEX + ZW111_CHECKSUM_LEN + 1U)
    {
        return 0;
    }
    uint16_t sum = 0;
    uint16_t end_idx = (uint16_t)(frame_len - ZW111_CHECKSUM_LEN - 1U);
    for (uint16_t i = ZW111_CHECKSUM_START_INDEX; i <= end_idx; i++)
    {
        sum += frame[i];
    }
    return sum;
}

static esp_err_t verify_packet(const uint8_t *data, uint16_t data_len)
{
    if (data == NULL || data_len < 12U)
    {
        return ESP_ERR_INVALID_SIZE;
    }
    uint16_t expected_data_len = (uint16_t)((data[7] << 8) | data[8]);
    if (expected_data_len + 9U != data_len)
    {
        ESP_LOGE(TAG, "Length mismatch (%u != %u)", expected_data_len + 9U, data_len);
        return ESP_FAIL;
    }
    if (data[0] != k_frame_header[0] || data[1] != k_frame_header[1])
    {
        return ESP_FAIL;
    }
    if (memcmp(&data[2], s_dev.device_addr, 4) != 0 || data[6] != ZW111_PACKET_RESPONSE)
    {
        return ESP_FAIL;
    }
    uint16_t expected_sum = calc_checksum(data, data_len);
    uint16_t actual_sum = (uint16_t)((data[data_len - 2U] << 8) | data[data_len - 1U]);
    if (expected_sum != actual_sum)
    {
        ESP_LOGE(TAG, "Checksum mismatch (0x%04X != 0x%04X)", expected_sum, actual_sum);
        return ESP_ERR_INVALID_CRC;
    }
    return ESP_OK;
}

static esp_err_t send_cmd(uint8_t cmd, const uint8_t *params, uint16_t param_len)
{
    if (!uart_is_driver_installed(LOCK_ZW111_UART_PORT))
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (param_len > 16U)
    {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t frame[32];
    uint16_t data_len = (uint16_t)(1U + param_len + ZW111_CHECKSUM_LEN);
    uint16_t total_len = (uint16_t)(9U + data_len);

    frame[0] = k_frame_header[0];
    frame[1] = k_frame_header[1];
    memcpy(&frame[2], s_dev.device_addr, 4);
    frame[6] = ZW111_PACKET_CMD;
    frame[7] = (uint8_t)(data_len >> 8);
    frame[8] = (uint8_t)(data_len & 0xFFU);
    frame[9] = cmd;
    if (param_len > 0U && params != NULL)
    {
        memcpy(&frame[10], params, param_len);
    }

    uint16_t sum = calc_checksum(frame, total_len);
    frame[total_len - 2U] = (uint8_t)(sum >> 8);
    frame[total_len - 1U] = (uint8_t)(sum & 0xFFU);

    int sent = uart_write_bytes(LOCK_ZW111_UART_PORT, (const char *)frame, total_len);
    if (sent == (int)total_len)
    {
        s_dev.busy = true;
        ESP_LOGD(TAG, "TX cmd=0x%02X (%u B)", cmd, total_len);
        return ESP_OK;
    }
    ESP_LOGE(TAG, "TX cmd=0x%02X failed (sent=%d/%u)", cmd, sent, total_len);
    return ESP_FAIL;
}

static esp_err_t cmd_auto_enroll(uint16_t id, uint8_t times)
{
    /* bit0=1 turn LED off after capture, bit4=1 forbid duplicates, bit5=0 require finger lift */
    uint16_t param = (uint16_t)(ZW111_ENROLL_OPT_LED_OFF | ZW111_ENROLL_OPT_NO_DUP);
    uint8_t payload[5] = {
        (uint8_t)(id >> 8), (uint8_t)(id & 0xFFU), times,
        (uint8_t)(param >> 8), (uint8_t)(param & 0xFFU),
    };
    return send_cmd(ZW111_CMD_AUTO_ENROLL, payload, sizeof(payload));
}

static esp_err_t cmd_auto_identify(uint16_t id, uint8_t score_level)
{
    uint16_t param = ZW111_IDENTIFY_OPT_LED_OFF;
    uint8_t payload[5] = {
        score_level, (uint8_t)(id >> 8), (uint8_t)(id & 0xFFU),
        (uint8_t)(param >> 8), (uint8_t)(param & 0xFFU),
    };
    return send_cmd(ZW111_CMD_AUTO_IDENTIFY, payload, sizeof(payload));
}

static esp_err_t cmd_delete_char(uint16_t id, uint16_t count)
{
    uint8_t payload[4] = {
        (uint8_t)(id >> 8), (uint8_t)(id & 0xFFU),
        (uint8_t)(count >> 8), (uint8_t)(count & 0xFFU),
    };
    return send_cmd(ZW111_CMD_DELET_CHAR, payload, sizeof(payload));
}

static void parse_index_table_locked(const uint8_t *pkt, uint16_t len)
{
    if (len < ZW111_INDEX_PKT_MIN_LEN)
    {
        return;
    }
    memset(s_dev.finger_ids, 0xFF, sizeof(s_dev.finger_ids));
    uint8_t count = 0;

    for (uint8_t i = 10U; i <= 22U && count < DRV_ZW111_MAX_FINGERS; i++)
    {
        uint8_t byte_val = pkt[i];
        if (byte_val == 0U)
        {
            continue;
        }
        for (uint8_t bit = 0; bit < 8U; bit++)
        {
            if (byte_val & (1U << bit))
            {
                uint8_t fid = (uint8_t)((i - 10U) * 8U + bit);
                if (fid < DRV_ZW111_MAX_FINGERS)
                {
                    s_dev.finger_ids[count++] = fid;
                    if (count >= DRV_ZW111_MAX_FINGERS)
                    {
                        break;
                    }
                }
            }
        }
    }
    s_dev.finger_count = count;
    ESP_LOGI(TAG, "Index table synced: %u enrolled fingers", s_dev.finger_count);
}

static uint8_t get_min_unused_id_locked(void)
{
    if (s_dev.finger_count == 0U || s_dev.finger_ids[0] > 0U)
    {
        return 0;
    }
    for (uint8_t i = 0; (i + 1U) < s_dev.finger_count; i++)
    {
        if (s_dev.finger_ids[i + 1U] > (s_dev.finger_ids[i] + 1U))
        {
            return (uint8_t)(s_dev.finger_ids[i] + 1U);
        }
    }
    uint8_t last = s_dev.finger_ids[s_dev.finger_count - 1U];
    return ((last + 1U) < DRV_ZW111_MAX_FINGERS) ? (uint8_t)(last + 1U) : 0xFFU;
}

static void insert_finger_id_locked(uint8_t new_id)
{
    if (new_id >= DRV_ZW111_MAX_FINGERS || s_dev.finger_count >= DRV_ZW111_MAX_FINGERS)
    {
        return;
    }
    uint8_t pos = 0;
    while (pos < s_dev.finger_count && s_dev.finger_ids[pos] < new_id)
    {
        pos++;
    }
    if (pos < s_dev.finger_count && s_dev.finger_ids[pos] == new_id)
    {
        return;
    }
    for (uint8_t i = s_dev.finger_count; i > pos; i--)
    {
        s_dev.finger_ids[i] = s_dev.finger_ids[i - 1U];
    }
    s_dev.finger_ids[pos] = new_id;
    s_dev.finger_count++;
}

static bool remove_finger_id_locked(uint8_t target_id)
{
    for (uint8_t i = 0; i < s_dev.finger_count; i++)
    {
        if (s_dev.finger_ids[i] == target_id)
        {
            for (uint8_t j = i; (j + 1U) < s_dev.finger_count; j++)
            {
                s_dev.finger_ids[j] = s_dev.finger_ids[j + 1U];
            }
            s_dev.finger_count--;
            s_dev.finger_ids[s_dev.finger_count] = 0xFFU;
            return true;
        }
    }
    return false;
}

static esp_err_t init_uart(void)
{
    if (uart_is_driver_installed(LOCK_ZW111_UART_PORT))
    {
        return ESP_OK;
    }

    ESP_RETURN_ON_ERROR(uart_driver_install(LOCK_ZW111_UART_PORT, ZW111_UART_BUF_SIZE,
                                            ZW111_UART_BUF_SIZE, ZW111_UART_QUEUE_LEN,
                                            &s_uart_queue, 0),
                        TAG, "UART install failed");

    uart_config_t cfg = {
        .baud_rate = (int)s_baud_rate,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    esp_err_t ret = uart_param_config(LOCK_ZW111_UART_PORT, &cfg);
    if (ret == ESP_OK)
    {
        ret = uart_set_pin(LOCK_ZW111_UART_PORT, LOCK_ZW111_UART_TX_PIN, LOCK_ZW111_UART_RX_PIN,
                           UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    }
    if (ret != ESP_OK)
    {
        (void)uart_driver_delete(LOCK_ZW111_UART_PORT);
        s_uart_queue = NULL;
        return ret;
    }

    ESP_LOGI(TAG, "UART initialized (port=%d, baud=%lu)", LOCK_ZW111_UART_PORT, (unsigned long)s_baud_rate);
    return ESP_OK;
}

static void deinit_uart(void)
{
    if (!uart_is_driver_installed(LOCK_ZW111_UART_PORT))
    {
        return;
    }
    if (uart_wait_tx_done(LOCK_ZW111_UART_PORT, pdMS_TO_TICKS(100)) == ESP_ERR_TIMEOUT)
    {
        ESP_LOGW(TAG, "UART TX drain timed out");
    }
    (void)uart_flush_input(LOCK_ZW111_UART_PORT);
    s_uart_queue = NULL;
    esp_err_t err = uart_driver_delete(LOCK_ZW111_UART_PORT);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "UART delete failed: %s", esp_err_to_name(err));
    }
}

static void power_off_hw_locked(void)
{
    if (s_verify_sleep_timer != NULL)
    {
        esp_err_t stop_err = esp_timer_stop(s_verify_sleep_timer);
        if (stop_err != ESP_OK && stop_err != ESP_ERR_INVALID_STATE)
        {
            ESP_LOGW(TAG, "Stop verify timer failed: %s", esp_err_to_name(stop_err));
        }
    }
    deinit_uart();
    /* Place UART TX/RX into Hi-Z input with pulls disabled so TX never back-powers the unpowered sensor */
    const gpio_config_t hiz_cfg = {
        .pin_bit_mask = (1ULL << (uint32_t)LOCK_ZW111_UART_TX_PIN) | (1ULL << (uint32_t)LOCK_ZW111_UART_RX_PIN),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    (void)gpio_config(&hiz_cfg);

    s_dev.power = false;
    s_dev.busy = false;
    s_dev.state = ZW111_STATE_INIT;
    s_boot_byte_seen = false;
    (void)bsp_board_gpio_set(LOCK_ZW111_CTL_PIN, false);
    if (!s_deiniting)
    {
        (void)gpio_intr_enable(LOCK_ZW111_INT_PIN);
    }
    ESP_LOGI(TAG, "Fingerprint module powered off");
}

static esp_err_t cancel_op_locked(void)
{
    if (!s_dev.power)
    {
        return ESP_OK;
    }
    s_dev.state = ZW111_STATE_CANCEL;
    esp_err_t err = send_cmd(ZW111_CMD_CANCEL, NULL, 0);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to transmit CANCEL cmd");
    }
    return err;
}

static void request_sleep_locked(void)
{
    if (!s_dev.power)
    {
        return;
    }
    s_dev.state = ZW111_STATE_SLEEP;
    if (send_cmd(ZW111_CMD_SLEEP, NULL, 0) != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to transmit SLEEP cmd, forcing hardware power-off");
        power_off_hw_locked();
    }
}

static void schedule_verify_sleep_locked(void)
{
    if (s_verify_sleep_timer == NULL)
    {
        request_sleep_locked();
        return;
    }
    esp_err_t stop_err = esp_timer_stop(s_verify_sleep_timer);
    if (stop_err != ESP_OK && stop_err != ESP_ERR_INVALID_STATE)
    {
        ESP_LOGW(TAG, "Stop sleep timer failed: %s", esp_err_to_name(stop_err));
    }
    if (esp_timer_start_once(s_verify_sleep_timer, ZW111_VERIFY_SLEEP_DELAY_US) != ESP_OK)
    {
        request_sleep_locked();
    }
}

static esp_err_t power_on_locked(void)
{
    if (s_deiniting)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_dev.power)
    {
        return ESP_OK;
    }

    /* Wait briefly if an exiting UART reader task is still unwinding vTaskDelete(NULL) */
    if (s_uart_exiting && s_uart_exit_sem != NULL)
    {
        zw111_unlock();
        BaseType_t exited = xSemaphoreTake(s_uart_exit_sem, pdMS_TO_TICKS(ZW111_TASK_STOP_WAIT_MS));
        zw111_lock();
        if (s_deiniting || s_dev.power)
        {
            return s_deiniting ? ESP_ERR_INVALID_STATE : ESP_OK;
        }
        if (exited != pdTRUE && s_uart_task != NULL)
        {
            return ESP_ERR_TIMEOUT;
        }
        s_uart_exiting = false;
    }

    s_boot_byte_seen = false;
    s_power_on_us = esp_timer_get_time();
    s_dev.busy = false;

    esp_err_t err = init_uart();
    if (err != ESP_OK)
    {
        power_off_hw_locked();
        return err;
    }

    (void)bsp_board_gpio_set(LOCK_ZW111_CTL_PIN, true);
    s_dev.power = true;

    if (s_uart_task == NULL)
    {
        if (s_uart_exit_sem != NULL)
        {
            (void)xSemaphoreTake(s_uart_exit_sem, 0);
        }
        s_uart_exiting = false;
        s_uart_abort_req = false;
        if (xTaskCreate(uart_task, "drv_zw111_uart", LOCK_TASK_STACK_ZW111_UART,
                        NULL, LOCK_TASK_PRIO_ZW111_UART, &s_uart_task) != pdPASS)
        {
            ESP_LOGE(TAG, "Failed to create drv_zw111_uart task");
            s_uart_task = NULL;
            power_off_hw_locked();
            return ESP_ERR_NO_MEM;
        }
    }
    ESP_LOGI(TAG, "Fingerprint module powered on (state=%s)", state_name(s_dev.state));
    return ESP_OK;
}

static void verify_sleep_timer_cb(void *arg)
{
    (void)arg;
    /* Defer mutex-protected sleep transition to drv_zw111 task so esp_timer never blocks */
    if (s_main_task != NULL)
    {
        (void)xTaskNotify(s_main_task, ZW111_NOTIFY_SLEEP_TMR_BIT, eSetBits);
    }
}

static void start_enroll_locked(zw111_pending_evt_t *out)
{
    s_enroll_target_id = get_min_unused_id_locked();
    if (s_enroll_target_id >= DRV_ZW111_MAX_FINGERS)
    {
        ESP_LOGW(TAG, "Fingerprint library full");
        clear_pending_op_locked();
        set_enroll_done_evt(out, DRV_ZW111_ENROLL_FULL, -1);
        request_sleep_locked();
        return;
    }

    s_dev.state = ZW111_STATE_ENROLL;
    ESP_LOGI(TAG, "Starting enrollment (slot=%u)", s_enroll_target_id);
    if (cmd_auto_enroll(s_enroll_target_id, DRV_ZW111_ENROLL_STEPS) != ESP_OK)
    {
        set_enroll_done_evt(out, DRV_ZW111_ENROLL_FAIL, -1);
        request_sleep_locked();
    }
    else if (out != NULL)
    {
        out->valid = true;
        out->evt.type = DRV_ZW111_EVT_ENROLL_WAIT;
        out->evt.enroll.step = 0;
        out->evt.enroll.total_steps = DRV_ZW111_ENROLL_STEPS;
        out->evt.enroll.finger_id = (int16_t)s_enroll_target_id;
    }
}

static void handle_packet_locked(const uint8_t *pkt, uint16_t len, bool *exit_task, zw111_pending_evt_t *out)
{
    *exit_task = false;
    out->valid = false;

    if (s_dev.state == ZW111_STATE_SLEEP && len == 12U)
    {
        if (pkt[9] != ZW111_ACK_OK)
        {
            ESP_LOGW(TAG, "Sleep cmd rejected (code=0x%02X), forcing power off", pkt[9]);
        }
        power_off_hw_locked();
        s_uart_exiting = true;
        s_uart_task = NULL;
        *exit_task = true;
        return;
    }

    if (s_dev.state == ZW111_STATE_CANCEL)
    {
        if (len != 12U)
        {
            return;
        }
        s_dev.busy = false;
        if (pkt[9] != ZW111_ACK_OK)
        {
            ESP_LOGW(TAG, "Cancel rejected (code=0x%02X)", pkt[9]);
            clear_pending_op_locked();
            request_sleep_locked();
            return;
        }

        zw111_pending_op_t op = s_pending_op;
        switch (op)
        {
        case ZW111_OP_ENROLL:
            clear_pending_op_locked();
            start_enroll_locked(out);
            break;
        case ZW111_OP_CANCEL_ENROLL:
            clear_pending_op_locked();
            request_sleep_locked();
            break;
        case ZW111_OP_DELETE:
            s_dev.state = ZW111_STATE_DELETE;
            if (cmd_delete_char(s_delete_id, 1) != ESP_OK)
            {
                clear_pending_op_locked();
                out->valid = true;
                out->evt.type = DRV_ZW111_EVT_DELETE_DONE;
                out->evt.manage.success = false;
                out->evt.manage.finger_id = (int16_t)s_delete_id;
                request_sleep_locked();
            }
            break;
        case ZW111_OP_CLEAR_ALL:
            s_dev.state = ZW111_STATE_DELETE;
            if (send_cmd(ZW111_CMD_EMPTY, NULL, 0) != ESP_OK)
            {
                clear_pending_op_locked();
                out->valid = true;
                out->evt.type = DRV_ZW111_EVT_CLEAR_DONE;
                out->evt.manage.success = false;
                out->evt.manage.finger_id = -1;
                request_sleep_locked();
            }
            break;
        default:
            request_sleep_locked();
            break;
        }
        return;
    }

    if (s_dev.state == ZW111_STATE_VERIFY && len == 17U)
    {
        if (pkt[10] == ZW111_STEP_CMD_ACK)
        {
            s_dev.busy = false;
            if (pkt[9] == ZW111_ACK_OK)
            {
                /* Instruction valid; capture & search running inside module */
            }
            else if (pkt[9] == ZW111_ACK_TIMEOUT)
            {
                out->valid = true;
                out->evt.type = DRV_ZW111_EVT_VERIFY_TIMEOUT;
                request_sleep_locked();
            }
            else if (pkt[9] == ZW111_ACK_LIB_EMPTY)
            {
                ESP_LOGW(TAG, "Verify failed: template library empty");
                out->valid = true;
                out->evt.type = DRV_ZW111_EVT_VERIFY_RESULT;
                out->evt.verify.matched = false;
                out->evt.verify.finger_id = -1;
                schedule_verify_sleep_locked();
            }
            else
            {
                out->valid = true;
                out->evt.type = DRV_ZW111_EVT_VERIFY_RESULT;
                out->evt.verify.matched = false;
                out->evt.verify.finger_id = -1;
                request_sleep_locked();
            }
        }
        else if (pkt[10] == ZW111_STEP_CAPTURE)
        {
            if (pkt[9] == ZW111_ACK_TIMEOUT)
            {
                s_dev.busy = false;
                out->valid = true;
                out->evt.type = DRV_ZW111_EVT_VERIFY_TIMEOUT;
                request_sleep_locked();
            }
            else if (pkt[9] != ZW111_ACK_OK)
            {
                /* Datasheet Sec 3.3.2.3 step 4: transient capture warnings wait for next sample */
                s_dev.busy = false;
                ESP_LOGD(TAG, "Verify capture warning (code=0x%02X), waiting retry", pkt[9]);
            }
        }
        else if (pkt[10] == ZW111_STEP_IDENTIFY)
        {
            s_dev.busy = false;
            bool matched = (pkt[9] == ZW111_ACK_OK);
            out->valid = true;
            out->evt.type = DRV_ZW111_EVT_VERIFY_RESULT;
            out->evt.verify.matched = matched;
            out->evt.verify.finger_id = matched ? (int16_t)((pkt[11] << 8) | pkt[12]) : -1;
            out->evt.verify.score = matched ? (uint16_t)((pkt[13] << 8) | pkt[14]) : 0U;
            schedule_verify_sleep_locked();
        }
        else
        {
            s_dev.busy = false;
            out->valid = true;
            out->evt.type = DRV_ZW111_EVT_VERIFY_RESULT;
            out->evt.verify.matched = false;
            out->evt.verify.finger_id = -1;
            request_sleep_locked();
        }
        return;
    }

    if (s_dev.state == ZW111_STATE_READ_INDEX && len >= ZW111_INDEX_PKT_MIN_LEN)
    {
        s_dev.busy = false;
        s_baud_locked = true;
        if (pkt[9] == ZW111_ACK_OK)
        {
            parse_index_table_locked(pkt, len);
            out->valid = true;
            out->evt.type = DRV_ZW111_EVT_INDEX_SYNCED;
            out->evt.index.count = s_dev.finger_count;
            memcpy(out->evt.index.ids, s_dev.finger_ids, s_dev.finger_count);
        }
        else
        {
            ESP_LOGE(TAG, "Read index failed (code=0x%02X)", pkt[9]);
        }
        request_sleep_locked();
        return;
    }

    if (s_dev.state == ZW111_STATE_ENROLL && len == 14U)
    {
        if (pkt[10] == ZW111_STEP_CMD_ACK && pkt[11] == 0x00U)
        {
            s_dev.busy = false;
            if (pkt[9] != ZW111_ACK_OK)
            {
                set_enroll_done_evt(out, (pkt[9] == ZW111_ACK_LIB_FULL) ? DRV_ZW111_ENROLL_FULL : DRV_ZW111_ENROLL_FAIL, -1);
                request_sleep_locked();
            }
            return;
        }
        if (pkt[10] == ZW111_STEP_IDENTIFY && pkt[9] == ZW111_ACK_DUP_FINGER)
        {
            s_dev.busy = false;
            set_enroll_done_evt(out, DRV_ZW111_ENROLL_EXISTS, -1);
            request_sleep_locked();
            return;
        }
        if (pkt[10] == ZW111_STEP_REG_MODEL && pkt[11] == 0xF2U)
        {
            s_dev.busy = false;
            if (pkt[9] == ZW111_ACK_OK)
            {
                insert_finger_id_locked(s_enroll_target_id);
                set_enroll_done_evt(out, DRV_ZW111_ENROLL_OK, (int16_t)s_enroll_target_id);
            }
            else
            {
                set_enroll_done_evt(out, DRV_ZW111_ENROLL_FAIL, -1);
            }
            request_sleep_locked();
            return;
        }

        /* Non-timeout intermediate retry warnings (pkt[10]=01/02/03) preserve finger-lift loop */
        if ((pkt[10] == ZW111_STEP_CAPTURE || pkt[10] == ZW111_STEP_GEN_CHAR || pkt[10] == ZW111_STEP_LIFT_FINGER) &&
            pkt[9] != ZW111_ACK_OK && pkt[9] != ZW111_ACK_TIMEOUT)
        {
            s_dev.busy = false;
            out->valid = true;
            out->evt.type = DRV_ZW111_EVT_ENROLL_STEP;
            out->evt.enroll.step = (pkt[11] >= 1U && pkt[11] <= DRV_ZW111_ENROLL_STEPS) ? (uint8_t)(pkt[11] - 1U) : 0U;
            out->evt.enroll.total_steps = DRV_ZW111_ENROLL_STEPS;
            out->evt.enroll.finger_id = (int16_t)s_enroll_target_id;
            return;
        }

        if (pkt[9] != ZW111_ACK_OK)
        {
            s_dev.busy = false;
            set_enroll_done_evt(out, DRV_ZW111_ENROLL_FAIL, -1);
            request_sleep_locked();
        }
        else if (pkt[10] == ZW111_STEP_GEN_CHAR && pkt[11] >= 1U && pkt[11] <= DRV_ZW111_ENROLL_STEPS)
        {
            s_dev.busy = false;
            out->valid = true;
            out->evt.type = DRV_ZW111_EVT_ENROLL_STEP;
            out->evt.enroll.step = pkt[11];
            out->evt.enroll.total_steps = DRV_ZW111_ENROLL_STEPS;
            out->evt.enroll.finger_id = (int16_t)s_enroll_target_id;
        }
        else if (pkt[10] == ZW111_STEP_LIFT_FINGER)
        {
            /* Datasheet Sec 3.3.2.1 step 4: finger lifted cleanly; wait for next capture */
            s_dev.busy = false;
            ESP_LOGD(TAG, "Enroll step %u finger lifted", pkt[11]);
        }
        return;
    }

    if (s_dev.state == ZW111_STATE_DELETE && len == 12U)
    {
        s_dev.busy = false;
        bool ok = (pkt[9] == ZW111_ACK_OK);
        zw111_pending_op_t op = s_pending_op;
        clear_pending_op_locked();
        if (op == ZW111_OP_CLEAR_ALL)
        {
            if (ok)
            {
                memset(s_dev.finger_ids, 0xFF, sizeof(s_dev.finger_ids));
                s_dev.finger_count = 0;
            }
            out->valid = true;
            out->evt.type = DRV_ZW111_EVT_CLEAR_DONE;
            out->evt.manage.success = ok;
            out->evt.manage.finger_id = -1;
        }
        else if (op == ZW111_OP_DELETE)
        {
            bool deleted = ok && remove_finger_id_locked(s_delete_id);
            out->valid = true;
            out->evt.type = DRV_ZW111_EVT_DELETE_DONE;
            out->evt.manage.success = deleted;
            out->evt.manage.finger_id = (int16_t)s_delete_id;
        }
        request_sleep_locked();
    }
}

static void on_boot_ready_locked(zw111_pending_evt_t *out)
{
    ESP_LOGI(TAG, "Boot handshake complete (state=%s)", state_name(s_dev.state));
    out->valid = false;

    if (s_pending_op == ZW111_OP_CANCEL_ENROLL)
    {
        clear_pending_op_locked();
        request_sleep_locked();
        return;
    }
    if (s_pending_op == ZW111_OP_ENROLL || s_dev.state == ZW111_STATE_ENROLL)
    {
        clear_pending_op_locked();
        start_enroll_locked(out);
        return;
    }
    if (s_pending_op == ZW111_OP_DELETE)
    {
        s_dev.state = ZW111_STATE_DELETE;
        if (cmd_delete_char(s_delete_id, 1) != ESP_OK)
        {
            clear_pending_op_locked();
            out->valid = true;
            out->evt.type = DRV_ZW111_EVT_DELETE_DONE;
            out->evt.manage.success = false;
            out->evt.manage.finger_id = (int16_t)s_delete_id;
            request_sleep_locked();
        }
        return;
    }
    if (s_pending_op == ZW111_OP_CLEAR_ALL)
    {
        s_dev.state = ZW111_STATE_DELETE;
        if (send_cmd(ZW111_CMD_EMPTY, NULL, 0) != ESP_OK)
        {
            clear_pending_op_locked();
            out->valid = true;
            out->evt.type = DRV_ZW111_EVT_CLEAR_DONE;
            out->evt.manage.success = false;
            out->evt.manage.finger_id = -1;
            request_sleep_locked();
        }
        return;
    }
    if (s_dev.state == ZW111_STATE_VERIFY)
    {
        if (cmd_auto_identify(ZW111_VERIFY_ID_ALL, ZW111_VERIFY_SCORE_LEVEL) != ESP_OK)
        {
            request_sleep_locked();
        }
        return;
    }
    if (s_dev.state == ZW111_STATE_INIT)
    {
        uint8_t page = 0;
        s_dev.state = ZW111_STATE_READ_INDEX;
        if (send_cmd(ZW111_CMD_READ_INDEX_TABLE, &page, 1) != ESP_OK)
        {
            request_sleep_locked();
        }
        return;
    }

    request_sleep_locked();
}

static bool retry_baud_inside_task_locked(zw111_state_t preserved_state)
{
    power_off_hw_locked();
    zw111_unlock();
    vTaskDelay(pdMS_TO_TICKS(100));
    zw111_lock();

    if (s_deiniting || s_dev.power)
    {
        return false;
    }
    s_dev.state = preserved_state;
    return (power_on_locked() == ESP_OK);
}

static bool try_baud_fallback_locked(const char *reason, bool *out_restarted)
{
    *out_restarted = false;
    if (s_baud_locked || s_baud_retry_used || s_baud_rate == ZW111_BAUD_FALLBACK ||
        s_deiniting || s_uart_abort_req)
    {
        return false;
    }
    s_baud_retry_used = true;
    s_baud_rate = ZW111_BAUD_FALLBACK;
    ESP_LOGW(TAG, "%s at %d bps, retrying at %d bps", reason, LOCK_ZW111_BAUD_RATE, ZW111_BAUD_FALLBACK);
    zw111_state_t prev_state = s_dev.state;
    *out_restarted = retry_baud_inside_task_locked(prev_state);
    return true;
}

static void uart_task(void *arg)
{
    (void)arg;
    uart_event_t event;
    uint8_t rx_buf[ZW111_RX_BUF_SIZE];
    size_t rx_len = 0;
    uint8_t invalid_cnt = 0;
    bool exit_task = false;

    while (!s_deiniting && !s_uart_abort_req && !exit_task)
    {
        zw111_lock();
        bool boot_seen = s_boot_byte_seen;
        bool baud_locked = s_baud_locked;
        zw111_state_t cur_state = s_dev.state;
        int64_t power_on_us = s_power_on_us;
        QueueHandle_t uq = s_uart_queue;
        zw111_unlock();

        if (uq == NULL || s_uart_abort_req)
        {
            break;
        }

        TickType_t wait_ticks = pdMS_TO_TICKS(ZW111_UART_IDLE_TIMEOUT_MS);
        if (!boot_seen)
        {
            wait_ticks = pdMS_TO_TICKS(ZW111_BOOT_WAIT_MS);
        }
        else if (!baud_locked && cur_state == ZW111_STATE_READ_INDEX)
        {
            wait_ticks = pdMS_TO_TICKS(ZW111_READ_INDEX_TIMEOUT_MS);
        }

        if (xQueueReceive(uq, &event, wait_ticks) != pdTRUE)
        {
            if (s_deiniting || s_uart_abort_req)
            {
                break;
            }
            if (!boot_seen && (esp_timer_get_time() - power_on_us) >= ZW111_BOOT_FALLBACK_US)
            {
                ESP_LOGW(TAG, "0x55 boot byte missed, proceeding via datasheet delay fallback");
                zw111_pending_evt_t boot_evt = {0};
                zw111_lock();
                if (!s_boot_byte_seen && s_dev.power)
                {
                    s_boot_byte_seen = true;
                    on_boot_ready_locked(&boot_evt);
                }
                zw111_unlock();
                if (boot_evt.valid)
                {
                    emit_event(&boot_evt.evt);
                }
                continue;
            }

            bool restarted = false;
            zw111_pending_evt_t abort_evt = {0};
            zw111_lock();
            bool retry_baud = try_baud_fallback_locked("No valid ZW111 response", &restarted);
            if (!retry_baud || !restarted)
            {
                collect_abort_event_locked(&abort_evt);
                clear_pending_op_locked();
                power_off_hw_locked();
                exit_task = true;
            }
            zw111_unlock();

            if (retry_baud && restarted)
            {
                rx_len = 0;
                invalid_cnt = 0;
                continue;
            }

            ESP_LOGW(TAG, "UART idle timeout, powering down module");
            if (abort_evt.valid)
            {
                emit_event(&abort_evt.evt);
            }
            break;
        }

        switch (event.type)
        {
        case UART_DATA:
        {
            size_t to_read = event.size;
            while (to_read > 0U && !s_deiniting && !s_uart_abort_req && !exit_task)
            {
                size_t space = sizeof(rx_buf) - rx_len;
                if (space == 0U)
                {
                    rx_len = 0;
                    space = sizeof(rx_buf);
                }
                size_t chunk = (to_read < space) ? to_read : space;
                int n = uart_read_bytes(LOCK_ZW111_UART_PORT, &rx_buf[rx_len], chunk, pdMS_TO_TICKS(50));
                if (n <= 0)
                {
                    break;
                }
                rx_len += (size_t)n;
                to_read -= (size_t)n;

                zw111_lock();
                bool need_boot = !s_boot_byte_seen;
                zw111_unlock();

                if (need_boot)
                {
                    size_t idx = 0;
                    while (idx < rx_len && rx_buf[idx] != ZW111_BOOT_READY_BYTE)
                    {
                        idx++;
                    }
                    if (idx < rx_len)
                    {
                        size_t rem = rx_len - (idx + 1U);
                        if (rem > 0U)
                        {
                            memmove(rx_buf, &rx_buf[idx + 1U], rem);
                        }
                        rx_len = rem;
                        zw111_pending_evt_t boot_evt = {0};
                        zw111_lock();
                        /* Confirm boot readiness on 0x55; lock baud only after a checksum-verified packet */
                        s_boot_byte_seen = true;
                        on_boot_ready_locked(&boot_evt);
                        zw111_unlock();
                        if (boot_evt.valid)
                        {
                            emit_event(&boot_evt.evt);
                        }
                    }
                    else
                    {
                        rx_len = 0;
                        continue;
                    }
                }

                bool baud_restarted = false;
                while (rx_len >= 9U && !s_deiniting && !s_uart_abort_req && !exit_task)
                {
                    size_t sync = 0;
                    while ((sync + 1U) < rx_len &&
                           !(rx_buf[sync] == k_frame_header[0] && rx_buf[sync + 1U] == k_frame_header[1]))
                    {
                        sync++;
                    }
                    if (sync > 0U)
                    {
                        memmove(rx_buf, &rx_buf[sync], rx_len - sync);
                        rx_len -= sync;
                    }
                    if (rx_len < 9U)
                    {
                        break;
                    }

                    uint16_t payload_len = (uint16_t)((rx_buf[7] << 8) | rx_buf[8]);
                    uint16_t frame_len = (uint16_t)(9U + payload_len);
                    if (frame_len < 12U || frame_len > sizeof(rx_buf))
                    {
                        memmove(rx_buf, &rx_buf[2], rx_len - 2U);
                        rx_len -= 2U;
                        continue;
                    }
                    if (rx_len < frame_len)
                    {
                        break;
                    }

                    bool valid = (verify_packet(rx_buf, frame_len) == ESP_OK);
                    zw111_pending_evt_t pkt_evt = {0};
                    zw111_lock();
                    if (!valid)
                    {
                        invalid_cnt++;
                        if (invalid_cnt >= 3U)
                        {
                            bool retry_baud = try_baud_fallback_locked("Frame check failed", &baud_restarted);
                            if (!retry_baud || !baud_restarted)
                            {
                                collect_abort_event_locked(&pkt_evt);
                                clear_pending_op_locked();
                                power_off_hw_locked();
                                exit_task = true;
                            }
                        }
                        else
                        {
                            (void)cancel_op_locked();
                        }
                    }
                    else
                    {
                        invalid_cnt = 0;
                        s_baud_locked = true;
                        handle_packet_locked(rx_buf, frame_len, &exit_task, &pkt_evt);
                    }
                    zw111_unlock();

                    if (pkt_evt.valid)
                    {
                        emit_event(&pkt_evt.evt);
                    }
                    if (baud_restarted)
                    {
                        rx_len = 0;
                        invalid_cnt = 0;
                        break;
                    }
                    if (exit_task || s_uart_abort_req)
                    {
                        break;
                    }
                    memmove(rx_buf, &rx_buf[frame_len], rx_len - frame_len);
                    rx_len -= frame_len;
                }
            }
            break;
        }

        case UART_FIFO_OVF:
        case UART_BUFFER_FULL:
            ESP_LOGW(TAG, "UART buffer overflow (%d), resetting stream", (int)event.type);
            (void)uart_flush_input(LOCK_ZW111_UART_PORT);
            if (s_uart_queue != NULL)
            {
                xQueueReset(s_uart_queue);
            }
            rx_len = 0;
            break;

        default:
            break;
        }
    }

    zw111_lock();
    if (s_uart_task == xTaskGetCurrentTaskHandle())
    {
        s_uart_exiting = true;
        s_uart_task = NULL;
    }
    zw111_unlock();
    if (s_uart_exit_sem != NULL)
    {
        xSemaphoreGive(s_uart_exit_sem);
    }
    vTaskDelete(NULL);
}

static void IRAM_ATTR zw111_isr_handler(void *arg)
{
    (void)arg;
    BaseType_t higher_woken = pdFALSE;
    if (s_main_task != NULL)
    {
        (void)xTaskNotifyFromISR(s_main_task, ZW111_NOTIFY_TOUCH_BIT, eSetBits, &higher_woken);
        portYIELD_FROM_ISR(higher_woken);
    }
}

static void fingerprint_task(void *arg)
{
    (void)arg;
    uint32_t bits = 0;

    while (!s_deiniting)
    {
        if (xTaskNotifyWait(0U, ZW111_NOTIFY_ALL_BITS, &bits, portMAX_DELAY) != pdTRUE)
        {
            continue;
        }
        if (s_deiniting || (bits & ZW111_NOTIFY_STOP_BIT) != 0U)
        {
            break;
        }

        if ((bits & ZW111_NOTIFY_SLEEP_TMR_BIT) != 0U)
        {
            zw111_lock();
            if (s_dev.power && s_dev.state == ZW111_STATE_VERIFY && !s_dev.busy)
            {
                request_sleep_locked();
            }
            zw111_unlock();
        }

        if ((bits & ZW111_NOTIFY_TOUCH_BIT) != 0U)
        {
            (void)gpio_intr_disable(LOCK_ZW111_INT_PIN);

            bool emit_wake = false;
            bool power_still_off = false;
            zw111_lock();
            if (s_dev.state != ZW111_STATE_ENROLL &&
                s_dev.state != ZW111_STATE_DELETE &&
                s_dev.state != ZW111_STATE_VERIFY &&
                s_dev.state != ZW111_STATE_SLEEP &&
                s_dev.state != ZW111_STATE_READ_INDEX)
            {
                ESP_LOGI(TAG, "Touch wakeup (power=%d, state=%s)", s_dev.power, state_name(s_dev.state));
                if (!s_dev.power)
                {
                    s_dev.state = ZW111_STATE_VERIFY;
                    if (power_on_locked() == ESP_OK)
                    {
                        emit_wake = true;
                    }
                    else
                    {
                        s_dev.state = ZW111_STATE_INIT;
                    }
                }
            }
            power_still_off = !s_dev.power;
            zw111_unlock();

            if (power_still_off && !s_deiniting)
            {
                (void)gpio_intr_enable(LOCK_ZW111_INT_PIN);
            }

            if (emit_wake)
            {
                drv_zw111_event_t evt = {.type = DRV_ZW111_EVT_TOUCH_WAKEUP};
                emit_event(&evt);
            }
        }
    }

    s_main_task = NULL;
    if (s_main_exit_sem != NULL)
    {
        xSemaphoreGive(s_main_exit_sem);
    }
    vTaskDelete(NULL);
}

static bool wait_not_busy_locked(uint32_t timeout_ms)
{
    TickType_t start = xTaskGetTickCount();
    TickType_t limit = pdMS_TO_TICKS(timeout_ms);
    while (s_dev.busy)
    {
        zw111_unlock();
        if ((xTaskGetTickCount() - start) >= limit)
        {
            zw111_lock();
            return false;
        }
        vTaskDelay(1);
        zw111_lock();
    }
    return true;
}

static void wait_powered_off_locked(uint32_t timeout_ms)
{
    TickType_t start = xTaskGetTickCount();
    TickType_t limit = pdMS_TO_TICKS(timeout_ms);
    while (s_dev.power && s_dev.state == ZW111_STATE_SLEEP)
    {
        zw111_unlock();
        if ((xTaskGetTickCount() - start) >= limit)
        {
            zw111_lock();
            return;
        }
        vTaskDelay(1);
        zw111_lock();
    }
}

static esp_err_t dispatch_cmd_locked(zw111_state_t active_state)
{
    if (s_dev.power && !s_boot_byte_seen)
    {
        s_dev.state = active_state;
        return ESP_OK;
    }
    if (s_dev.power)
    {
        return cancel_op_locked();
    }
    s_dev.state = active_state;
    esp_err_t err = power_on_locked();
    if (err != ESP_OK)
    {
        s_dev.state = ZW111_STATE_INIT;
    }
    return err;
}

esp_err_t drv_zw111_init(drv_zw111_event_cb_t cb, void *user_ctx)
{
    if (s_main_task != NULL)
    {
        return ESP_OK;
    }

    s_event_cb = cb;
    s_event_ctx = user_ctx;

    esp_err_t ret = ESP_OK;
    s_deiniting = false;
    s_uart_exiting = false;
    s_mutex = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_mutex != NULL, ESP_ERR_NO_MEM, TAG, "Mutex alloc failed");

    s_uart_exit_sem = xSemaphoreCreateBinary();
    s_main_exit_sem = xSemaphoreCreateBinary();
    if (s_uart_exit_sem == NULL || s_main_exit_sem == NULL)
    {
        ret = ESP_ERR_NO_MEM;
        goto cleanup;
    }

    const esp_timer_create_args_t timer_args = {
        .callback = verify_sleep_timer_cb,
        .name = "drv_zw111_slp",
    };
    ESP_GOTO_ON_ERROR(esp_timer_create(&timer_args, &s_verify_sleep_timer),
                      cleanup, TAG, "Verify timer create failed");

    memset(&s_dev, 0, sizeof(s_dev));
    memset(s_dev.finger_ids, 0xFF, sizeof(s_dev.finger_ids));
    memset(s_dev.device_addr, 0xFF, sizeof(s_dev.device_addr));
    s_dev.state = ZW111_STATE_INIT;
    s_baud_rate = LOCK_ZW111_BAUD_RATE;
    s_baud_locked = false;
    s_baud_retry_used = false;

    if (xTaskCreate(fingerprint_task, "drv_zw111", LOCK_TASK_STACK_ZW111_MAIN,
                    NULL, LOCK_TASK_PRIO_ZW111_MAIN, &s_main_task) != pdPASS)
    {
        ESP_LOGE(TAG, "Failed to create drv_zw111 task");
        ret = ESP_ERR_NO_MEM;
        goto cleanup;
    }

    ESP_GOTO_ON_ERROR(bsp_board_gpio_config_input(LOCK_ZW111_INT_PIN, false, true, GPIO_INTR_POSEDGE),
                      cleanup, TAG, "INT GPIO config failed");
    ESP_GOTO_ON_ERROR(bsp_board_gpio_config_output(LOCK_ZW111_CTL_PIN, true, false),
                      cleanup, TAG, "CTL GPIO config failed");
    ESP_GOTO_ON_ERROR(bsp_board_gpio_isr_ensure(), cleanup, TAG, "GPIO ISR install failed");
    ESP_GOTO_ON_ERROR(gpio_isr_handler_add(LOCK_ZW111_INT_PIN, zw111_isr_handler, NULL),
                      cleanup, TAG, "Add ISR handler failed");
    s_isr_attached = true;
    ESP_GOTO_ON_ERROR(gpio_intr_disable(LOCK_ZW111_INT_PIN), cleanup, TAG, "Disable INT failed");

    /* Power on once at boot to synchronize index table, then auto-sleep */
    zw111_lock();
    ret = power_on_locked();
    zw111_unlock();
    if (ret != ESP_OK)
    {
        ESP_LOGW(TAG, "Initial ZW111 power-on sync failed (%s)", esp_err_to_name(ret));
    }

    ESP_LOGI(TAG, "ZW111 fingerprint driver initialized");
    return ESP_OK;

cleanup:
    (void)drv_zw111_deinit();
    return ret;
}

esp_err_t drv_zw111_deinit(void)
{
    s_deiniting = true;
    if (s_isr_attached)
    {
        (void)gpio_intr_disable(LOCK_ZW111_INT_PIN);
        (void)gpio_isr_handler_remove(LOCK_ZW111_INT_PIN);
        s_isr_attached = false;
    }
    if (s_verify_sleep_timer != NULL)
    {
        (void)esp_timer_stop(s_verify_sleep_timer);
        (void)esp_timer_delete(s_verify_sleep_timer);
        s_verify_sleep_timer = NULL;
    }

    if (s_main_task != NULL)
    {
        (void)xTaskNotify(s_main_task, ZW111_NOTIFY_STOP_BIT, eSetBits);
        if (s_main_exit_sem != NULL &&
            xSemaphoreTake(s_main_exit_sem, pdMS_TO_TICKS(ZW111_TASK_STOP_WAIT_MS)) != pdTRUE &&
            s_main_task != NULL)
        {
            vTaskDelete(s_main_task);
            s_main_task = NULL;
        }
    }

    if (s_uart_task != NULL)
    {
        (void)xTaskAbortDelay(s_uart_task);
        if (s_uart_exit_sem != NULL &&
            xSemaphoreTake(s_uart_exit_sem, pdMS_TO_TICKS(ZW111_TASK_STOP_WAIT_MS)) != pdTRUE &&
            s_uart_task != NULL)
        {
            vTaskDelete(s_uart_task);
            s_uart_task = NULL;
        }
    }

    if (s_mutex != NULL)
    {
        zw111_lock();
        power_off_hw_locked();
        zw111_unlock();
    }
    else
    {
        deinit_uart();
        (void)bsp_board_gpio_set(LOCK_ZW111_CTL_PIN, false);
    }

    if (s_mutex != NULL)
    {
        SemaphoreHandle_t mtx = s_mutex;
        s_mutex = NULL;
        vSemaphoreDelete(mtx);
    }
    if (s_uart_exit_sem != NULL)
    {
        vSemaphoreDelete(s_uart_exit_sem);
        s_uart_exit_sem = NULL;
    }
    if (s_main_exit_sem != NULL)
    {
        vSemaphoreDelete(s_main_exit_sem);
        s_main_exit_sem = NULL;
    }
    s_event_cb = NULL;
    s_event_ctx = NULL;
    return ESP_OK;
}

bool drv_zw111_is_active(void)
{
    zw111_lock();
    bool active = s_dev.power;
    zw111_unlock();
    return active;
}

bool drv_zw111_is_enrolling(void)
{
    zw111_lock();
    bool enrolling = (s_pending_op == ZW111_OP_ENROLL) ||
                     (s_dev.power && s_dev.state == ZW111_STATE_ENROLL);
    zw111_unlock();
    return enrolling;
}

size_t drv_zw111_get_finger_ids_snapshot(uint8_t *out_ids, size_t max_count)
{
    if (out_ids == NULL || max_count == 0U)
    {
        return 0;
    }
    zw111_lock();
    size_t count = (s_dev.finger_count < max_count) ? s_dev.finger_count : max_count;
    if (count > 0U)
    {
        memcpy(out_ids, s_dev.finger_ids, count);
    }
    zw111_unlock();
    return count;
}

esp_err_t drv_zw111_request_enroll(void)
{
    zw111_lock();
    wait_powered_off_locked(ZW111_OFF_WAIT_TIMEOUT_MS);
    if (!wait_not_busy_locked(ZW111_BUSY_WAIT_TIMEOUT_MS))
    {
        zw111_unlock();
        return ESP_ERR_TIMEOUT;
    }
    if (s_dev.finger_count >= DRV_ZW111_MAX_FINGERS)
    {
        zw111_unlock();
        return ESP_ERR_NO_MEM;
    }

    bool was_powered = s_dev.power;
    s_pending_op = ZW111_OP_ENROLL;

    esp_err_t err = dispatch_cmd_locked(ZW111_STATE_ENROLL);
    if (err != ESP_OK)
    {
        clear_pending_op_locked();
        zw111_unlock();
        return err;
    }
    zw111_unlock();

    if (!was_powered)
    {
        drv_zw111_event_t evt = {
            .type = DRV_ZW111_EVT_ENROLL_WAIT,
            .enroll = {
                .step = 0,
                .total_steps = DRV_ZW111_ENROLL_STEPS,
                .finger_id = -1,
            },
        };
        emit_event(&evt);
    }
    return ESP_OK;
}

esp_err_t drv_zw111_request_cancel_enroll(void)
{
    zw111_lock();
    if (!wait_not_busy_locked(ZW111_BUSY_WAIT_TIMEOUT_MS))
    {
        zw111_unlock();
        return ESP_ERR_TIMEOUT;
    }
    bool was_enrolling = (s_pending_op == ZW111_OP_ENROLL) ||
                         (s_dev.power && s_dev.state == ZW111_STATE_ENROLL);
    if (s_dev.power && s_dev.state != ZW111_STATE_SLEEP)
    {
        s_pending_op = ZW111_OP_CANCEL_ENROLL;
        if (s_boot_byte_seen && s_dev.state != ZW111_STATE_INIT)
        {
            (void)cancel_op_locked();
        }
    }
    else
    {
        clear_pending_op_locked();
    }
    zw111_unlock();

    if (was_enrolling)
    {
        drv_zw111_event_t evt = {
            .type = DRV_ZW111_EVT_ENROLL_DONE,
            .enroll = {
                .status = DRV_ZW111_ENROLL_CANCELED,
                .step = 0,
                .total_steps = DRV_ZW111_ENROLL_STEPS,
                .finger_id = -1,
            },
        };
        emit_event(&evt);
    }
    return ESP_OK;
}

esp_err_t drv_zw111_request_delete(uint8_t finger_id)
{
    ESP_RETURN_ON_FALSE(finger_id < DRV_ZW111_MAX_FINGERS, ESP_ERR_INVALID_ARG, TAG, "Invalid finger ID");

    zw111_lock();
    wait_powered_off_locked(ZW111_OFF_WAIT_TIMEOUT_MS);
    if (!wait_not_busy_locked(ZW111_BUSY_WAIT_TIMEOUT_MS))
    {
        zw111_unlock();
        return ESP_ERR_TIMEOUT;
    }
    s_delete_id = finger_id;
    s_pending_op = ZW111_OP_DELETE;
    esp_err_t err = dispatch_cmd_locked(ZW111_STATE_DELETE);
    if (err != ESP_OK)
    {
        clear_pending_op_locked();
    }
    zw111_unlock();
    return err;
}

esp_err_t drv_zw111_request_clear_all(void)
{
    zw111_lock();
    wait_powered_off_locked(ZW111_OFF_WAIT_TIMEOUT_MS);
    if (!wait_not_busy_locked(ZW111_BUSY_WAIT_TIMEOUT_MS))
    {
        zw111_unlock();
        return ESP_ERR_TIMEOUT;
    }
    s_pending_op = ZW111_OP_CLEAR_ALL;
    esp_err_t err = dispatch_cmd_locked(ZW111_STATE_DELETE);
    if (err != ESP_OK)
    {
        clear_pending_op_locked();
    }
    zw111_unlock();
    return err;
}

void drv_zw111_force_shutdown_for_sleep(void)
{
    zw111_lock();
    if (s_dev.power)
    {
        clear_pending_op_locked();
        if (s_dev.busy)
        {
            (void)cancel_op_locked();
        }
        else
        {
            request_sleep_locked();
        }
    }
    zw111_unlock();
}

void drv_zw111_power_off_now(void)
{
    zw111_lock();
    clear_pending_op_locked();
    s_uart_abort_req = true;
    TaskHandle_t ut = s_uart_task;
    zw111_unlock();

    if (ut != NULL)
    {
        (void)xTaskAbortDelay(ut);
        if (s_uart_exit_sem != NULL)
        {
            (void)xSemaphoreTake(s_uart_exit_sem, pdMS_TO_TICKS(ZW111_TASK_STOP_WAIT_MS));
        }
    }

    zw111_lock();
    if (ut != NULL && s_uart_task == ut)
    {
        vTaskDelete(s_uart_task);
        s_uart_task = NULL;
    }
    s_uart_exiting = false;
    s_uart_abort_req = false;
    if (s_dev.power || uart_is_driver_installed(LOCK_ZW111_UART_PORT))
    {
        power_off_hw_locked();
    }
    zw111_unlock();
}

void drv_zw111_notify_wakeup(void)
{
    if (s_main_task != NULL)
    {
        (void)xTaskNotify(s_main_task, ZW111_NOTIFY_TOUCH_BIT, eSetBits);
    }
}
