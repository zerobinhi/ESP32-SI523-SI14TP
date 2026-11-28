/**
 * @file drv_si14tp.c
 * @brief Si14TP capacitive touch keypad hardware driver implementation.
 */

#include "drv_si14tp.h"
#include "bsp_board.h"
#include "lock_config.h"
#include <driver/gpio.h>
#include <driver/i2c_master.h>
#include <esp_check.h>
#include <esp_log.h>
#include <esp_rom_sys.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

static const char *TAG = "drv_si14tp";

/* Si14TP register map */
#define SI14_REG_SENSE1    0x02U
#define SI14_REG_SENSE6    0x07U
#define SI14_REG_CFIG      0x08U
#define SI14_REG_CTRL      0x09U
#define SI14_REG_REFRST1   0x0AU
#define SI14_REG_REFRST2   0x0BU
#define SI14_REG_CHHOLD1   0x0CU
#define SI14_REG_CHHOLD2   0x0DU
#define SI14_REG_CALHOLD1  0x0EU
#define SI14_REG_CALHOLD2  0x0FU
#define SI14_REG_OUT1      0x10U
#define SI14_REG_SENSE7    0x22U

/* Low-sensitivity anti-crosstalk threshold nibble (HL=0, M=111) matching Si14TCH_Init */
#define SI14_SENS_DEFAULT            0x77U
#define SI14_CTRL_ACTIVE_MODE        0x03U
#define SI14_CTRL_SOFT_RESET_AUTO    0x0FU
#define SI14_CTRL_AUTO_SLEEP_ENABLE  0x07U
#define SI14_CFIG_DEFAULT            0x1BU
#define SI14_SELF_TEST_PATTERN       0xAAU

#define SI14_RST_PULSE_LOW_US        1000U
#define SI14_RST_PULSE_HIGH_US       2000U
#define SI14_IIC_EN_SETTLE_US        1000U
#define SI14_IIC_WAKE_SETTLE_US      2000U
#define SI14_INIT_SETTLE_MS          140U /* TCAL typical 120ms @ 3.3V (Datasheet Sec 7.2) */
#define SI14_RESET_SETTLE_MS         10U
#define SI14_CHHOLD1_UNUSED_MASK     0x01U /* Ch1 unused -> disable sensing & calibration */
#define SI14_CHHOLD2_UNUSED_MASK     0x20U /* Ch14 unused -> disable sensing & calibration */
#define SI14_CALHOLD_ENABLE_ALL      0x00U
#define SI14_REFRST_NORMAL           0x00U
#define SI14_OUTPUT_BYTES            4U
#define SI14_TOUCH_ACTIVE_BITS       0x03U
#define SI14_KEY_CHAN_COUNT          14U
#define SI14_KEY_MAP_COUNT           15U
#define SI14_TASK_STOP_WAIT_MS       500U
#define SI14_I2C_REINIT_FAIL_LIMIT   3U

static SemaphoreHandle_t s_irq_sem = NULL;
static SemaphoreHandle_t s_done_sem = NULL;
static i2c_master_dev_handle_t s_i2c_dev = NULL;
static TaskHandle_t s_scan_task = NULL;
static bool s_isr_attached = false;
static volatile bool s_running = false;

static drv_si14tp_key_cb_t s_key_cb = NULL;
static void *s_key_ctx = NULL;

/* Channel index 1..14 -> keypad character (0 = unused channel) */
static const char k_chan_key_map[SI14_KEY_MAP_COUNT] = {
    0, 0, '5', '2', '8', '3', '6', '9', '#', '0', '*', '7', '4', '1', 0};

static void IRAM_ATTR si14tp_isr_handler(void *arg)
{
    (void)arg;
    BaseType_t higher_woken = pdFALSE;
    if (s_irq_sem != NULL)
    {
        xSemaphoreGiveFromISR(s_irq_sem, &higher_woken);
        portYIELD_FROM_ISR(higher_woken);
    }
}

static esp_err_t write_reg(uint8_t reg, uint8_t data)
{
    ESP_RETURN_ON_FALSE(s_i2c_dev != NULL, ESP_ERR_INVALID_STATE, TAG, "I2C dev NULL");
    uint8_t buf[2] = {reg, data};
    esp_err_t err = i2c_master_transmit(s_i2c_dev, buf, sizeof(buf), LOCK_I2C_TIMEOUT_MS);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Write reg 0x%02X failed (%s)", reg, esp_err_to_name(err));
    }
    return err;
}

static esp_err_t read_regs(uint8_t start_reg, uint8_t *out_buf, size_t len)
{
    ESP_RETURN_ON_FALSE(s_i2c_dev != NULL && out_buf != NULL && len > 0U,
                        ESP_ERR_INVALID_STATE, TAG, "Invalid read_regs args");
    esp_err_t err = i2c_master_transmit_receive(s_i2c_dev, &start_reg, 1, out_buf, len, LOCK_I2C_TIMEOUT_MS);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Read reg 0x%02X (%uB) failed (%s)", start_reg, (unsigned)len, esp_err_to_name(err));
    }
    return err;
}

static esp_err_t read_reg(uint8_t reg, uint8_t *data)
{
    return read_regs(reg, data, 1U);
}

static void hardware_reset(void)
{
    (void)bsp_board_gpio_set(LOCK_SI14TP_RST_PIN, false);
    esp_rom_delay_us(SI14_RST_PULSE_LOW_US);

    (void)bsp_board_gpio_set(LOCK_SI14TP_RST_PIN, true);
    esp_rom_delay_us(SI14_RST_PULSE_HIGH_US);

    (void)bsp_board_gpio_set(LOCK_SI14TP_RST_PIN, false);
    esp_rom_delay_us(SI14_RST_PULSE_LOW_US);
}

static bool probe_device(void)
{
    uint8_t temp = 0;
    (void)bsp_board_gpio_set(LOCK_SI14TP_IIC_EN_PIN, false);
    esp_rom_delay_us(SI14_IIC_EN_SETTLE_US);

    esp_err_t wr = write_reg(SI14_REG_SENSE1, SI14_SELF_TEST_PATTERN);
    esp_err_t rd = (wr == ESP_OK) ? read_reg(SI14_REG_SENSE1, &temp) : wr;
    bool ok = (wr == ESP_OK && rd == ESP_OK && temp == SI14_SELF_TEST_PATTERN);
    if (ok)
    {
        (void)write_reg(SI14_REG_SENSE1, SI14_SENS_DEFAULT);
    }

    (void)bsp_board_gpio_set(LOCK_SI14TP_IIC_EN_PIN, true);
    return ok;
}

static esp_err_t configure_chip_registers(void)
{
    esp_err_t ret = bsp_board_gpio_set(LOCK_SI14TP_IIC_EN_PIN, false);
    if (ret != ESP_OK)
    {
        return ret;
    }
    esp_rom_delay_us(SI14_IIC_EN_SETTLE_US);

    /* Keep sleep disabled while applying all channel & sensitivity registers, then enable auto-sleep */
    ESP_GOTO_ON_ERROR(write_reg(SI14_REG_CTRL, SI14_CTRL_SOFT_RESET_AUTO), disable_i2c, TAG, "CTRL reset failed");
    vTaskDelay(pdMS_TO_TICKS(SI14_RESET_SETTLE_MS));
    ESP_GOTO_ON_ERROR(write_reg(SI14_REG_CTRL, SI14_CTRL_ACTIVE_MODE), disable_i2c, TAG, "CTRL active mode failed");
    vTaskDelay(pdMS_TO_TICKS(SI14_RESET_SETTLE_MS));

    for (uint8_t reg = SI14_REG_SENSE1; reg <= SI14_REG_SENSE6; reg++)
    {
        ESP_GOTO_ON_ERROR(write_reg(reg, SI14_SENS_DEFAULT), disable_i2c, TAG, "SENSE reg failed");
    }
    ESP_GOTO_ON_ERROR(write_reg(SI14_REG_SENSE7, SI14_SENS_DEFAULT), disable_i2c, TAG, "SENSE7 failed");
    ESP_GOTO_ON_ERROR(write_reg(SI14_REG_CFIG, SI14_CFIG_DEFAULT), disable_i2c, TAG, "CFIG failed");

    ESP_GOTO_ON_ERROR(write_reg(SI14_REG_CHHOLD1, SI14_CHHOLD1_UNUSED_MASK), disable_i2c, TAG, "CHHOLD1 failed");
    ESP_GOTO_ON_ERROR(write_reg(SI14_REG_CHHOLD2, SI14_CHHOLD2_UNUSED_MASK), disable_i2c, TAG, "CHHOLD2 failed");
    ESP_GOTO_ON_ERROR(write_reg(SI14_REG_CALHOLD1, SI14_CALHOLD_ENABLE_ALL), disable_i2c, TAG, "CALHOLD1 failed");
    ESP_GOTO_ON_ERROR(write_reg(SI14_REG_CALHOLD2, SI14_CALHOLD_ENABLE_ALL), disable_i2c, TAG, "CALHOLD2 failed");
    ESP_GOTO_ON_ERROR(write_reg(SI14_REG_REFRST1, SI14_REFRST_NORMAL), disable_i2c, TAG, "REFRST1 failed");
    ESP_GOTO_ON_ERROR(write_reg(SI14_REG_REFRST2, SI14_REFRST_NORMAL), disable_i2c, TAG, "REFRST2 failed");

    ESP_GOTO_ON_ERROR(write_reg(SI14_REG_CTRL, SI14_CTRL_AUTO_SLEEP_ENABLE), disable_i2c, TAG, "CTRL sleep mode failed");
    vTaskDelay(pdMS_TO_TICKS(SI14_INIT_SETTLE_MS));

disable_i2c:
    (void)bsp_board_gpio_set(LOCK_SI14TP_IIC_EN_PIN, true);
    return ret;
}

static esp_err_t scan_active_channel(int *out_key)
{
    uint8_t buf[SI14_OUTPUT_BYTES] = {0};
    *out_key = 0;

    (void)bsp_board_gpio_set(LOCK_SI14TP_IIC_EN_PIN, false);
    /* Wait briefly after waking I2C interface to avoid reading stale output latch */
    esp_rom_delay_us(SI14_IIC_WAKE_SETTLE_US);

    /* Datasheet Sec 11.8.2: auto-increment reads OUT1..OUT4 (0x10..0x13) in one burst */
    esp_err_t rd_err = read_regs(SI14_REG_OUT1, buf, sizeof(buf));
    if (rd_err != ESP_OK)
    {
        /* Re-toggle IIC_EN once in case the wakeup edge raced a shared-bus transaction */
        (void)bsp_board_gpio_set(LOCK_SI14TP_IIC_EN_PIN, true);
        esp_rom_delay_us(SI14_IIC_EN_SETTLE_US);
        (void)bsp_board_gpio_set(LOCK_SI14TP_IIC_EN_PIN, false);
        esp_rom_delay_us(SI14_IIC_WAKE_SETTLE_US);
        rd_err = read_regs(SI14_REG_OUT1, buf, sizeof(buf));
    }

    (void)bsp_board_gpio_set(LOCK_SI14TP_IIC_EN_PIN, true);
    if (rd_err != ESP_OK)
    {
        return rd_err;
    }

    /* Reject multi-pad/palm touches across mapped channels; only report clean single-key presses */
    int first_key = 0;
    uint8_t active_cnt = 0U;
    for (uint8_t i = 0; i < SI14_OUTPUT_BYTES; i++)
    {
        for (uint8_t j = 0; j < 4U; j++)
        {
            int key = (int)i * 4 + (int)j + 1;
            if (key > (int)SI14_KEY_CHAN_COUNT)
            {
                break;
            }
            if (((buf[i] >> (j * 2U)) & SI14_TOUCH_ACTIVE_BITS) == SI14_TOUCH_ACTIVE_BITS &&
                k_chan_key_map[key] != 0)
            {
                if (active_cnt == 0U)
                {
                    first_key = key;
                }
                active_cnt++;
            }
        }
    }
    if (active_cnt == 1U)
    {
        *out_key = first_key;
    }
    else if (active_cnt > 1U)
    {
        ESP_LOGD(TAG, "Ignoring multi-channel touch (%u active pads)", active_cnt);
    }
    return ESP_OK;
}

static void si14tp_task(void *arg)
{
    (void)arg;
    int last_key_idx = 0;
    int64_t last_key_us = 0;
    uint8_t i2c_fail_cnt = 0U;
    esp_err_t err = gpio_intr_enable(LOCK_SI14TP_INT_PIN);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Enable INT pin failed (%s)", esp_err_to_name(err));
    }

    while (s_running)
    {
        if (xSemaphoreTake(s_irq_sem, portMAX_DELAY) != pdTRUE)
        {
            continue;
        }
        if (!s_running || s_i2c_dev == NULL)
        {
            break;
        }

        int key_idx = 0;
        if (scan_active_channel(&key_idx) != ESP_OK)
        {
            i2c_fail_cnt++;
            if (i2c_fail_cnt >= SI14_I2C_REINIT_FAIL_LIMIT)
            {
                ESP_LOGW(TAG, "Repeated Si14TP I2C failures (%u), reconfiguring registers", i2c_fail_cnt);
                (void)configure_chip_registers();
                i2c_fail_cnt = 0U;
            }
            continue;
        }
        i2c_fail_cnt = 0U;

        if (key_idx <= 0 || key_idx >= (int)SI14_KEY_MAP_COUNT)
        {
            continue;
        }

        int64_t now_us = esp_timer_get_time();
        /* Debounce duplicate INT edge bounces on the exact same channel inside 35ms without dropping other rapid keys */
        if (key_idx == last_key_idx && (now_us - last_key_us) < 35000LL)
        {
            continue;
        }
        last_key_idx = key_idx;
        last_key_us = now_us;

        char ch = k_chan_key_map[key_idx];
        if (ch == 0)
        {
            continue;
        }

        ESP_LOGD(TAG, "Touch key scanned (ch=%d)", key_idx);
        if (s_key_cb != NULL)
        {
            s_key_cb(ch, s_key_ctx);
        }
    }

    s_scan_task = NULL;
    if (s_done_sem != NULL)
    {
        xSemaphoreGive(s_done_sem);
    }
    vTaskDelete(NULL);
}

esp_err_t drv_si14tp_init(drv_si14tp_key_cb_t cb, void *user_ctx)
{
    if (s_scan_task != NULL)
    {
        return ESP_OK;
    }

    s_key_cb = cb;
    s_key_ctx = user_ctx;
    s_running = false;

    esp_err_t ret = ESP_OK;
    s_irq_sem = xSemaphoreCreateBinary();
    s_done_sem = xSemaphoreCreateBinary();
    if (s_irq_sem == NULL || s_done_sem == NULL)
    {
        ret = ESP_ERR_NO_MEM;
        goto cleanup;
    }

    i2c_master_bus_handle_t bus = NULL;
    ESP_GOTO_ON_ERROR(bsp_board_i2c_bus_get(&bus), cleanup, TAG, "I2C bus get failed");

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = LOCK_SI14TP_I2C_ADDR,
        .scl_speed_hz = LOCK_SI14TP_I2C_FREQ_HZ,
    };
    ESP_GOTO_ON_ERROR(i2c_master_bus_add_device(bus, &dev_cfg, &s_i2c_dev),
                      cleanup, TAG, "Add I2C device failed");

    ESP_GOTO_ON_ERROR(bsp_board_gpio_config_output(LOCK_SI14TP_RST_PIN, false, false),
                      cleanup, TAG, "RST GPIO config failed");
    ESP_GOTO_ON_ERROR(bsp_board_gpio_config_output(LOCK_SI14TP_IIC_EN_PIN, false, true),
                      cleanup, TAG, "IIC_EN GPIO config failed");
    ESP_GOTO_ON_ERROR(bsp_board_gpio_config_input(LOCK_SI14TP_INT_PIN, true, false, GPIO_INTR_NEGEDGE),
                      cleanup, TAG, "INT GPIO config failed");

    ESP_GOTO_ON_ERROR(bsp_board_gpio_isr_ensure(), cleanup, TAG, "GPIO ISR install failed");
    ESP_GOTO_ON_ERROR(gpio_isr_handler_add(LOCK_SI14TP_INT_PIN, si14tp_isr_handler, NULL),
                      cleanup, TAG, "Add ISR handler failed");
    s_isr_attached = true;
    ESP_GOTO_ON_ERROR(gpio_intr_disable(LOCK_SI14TP_INT_PIN), cleanup, TAG, "Disable INT failed");

    hardware_reset();
    vTaskDelay(pdMS_TO_TICKS(SI14_RESET_SETTLE_MS));

    if (!probe_device())
    {
        ESP_LOGW(TAG, "Si14TP probe check failed, continuing register configuration");
    }
    ESP_GOTO_ON_ERROR(configure_chip_registers(), cleanup, TAG, "Si14TP register config failed");

    s_running = true;
    if (xTaskCreate(si14tp_task, "drv_si14tp", LOCK_TASK_STACK_SI14TP,
                    NULL, LOCK_TASK_PRIO_SI14TP, &s_scan_task) != pdPASS)
    {
        ESP_LOGE(TAG, "Failed to create drv_si14tp task");
        s_running = false;
        ret = ESP_ERR_NO_MEM;
        goto cleanup;
    }

    ESP_LOGI(TAG, "Si14TP touch driver initialized");
    return ESP_OK;

cleanup:
    (void)drv_si14tp_deinit();
    return ret;
}

esp_err_t drv_si14tp_deinit(void)
{
    s_running = false;
    if (s_isr_attached)
    {
        (void)gpio_intr_disable(LOCK_SI14TP_INT_PIN);
        (void)gpio_isr_handler_remove(LOCK_SI14TP_INT_PIN);
        s_isr_attached = false;
    }
    if (s_scan_task != NULL)
    {
        if (s_irq_sem != NULL)
        {
            xSemaphoreGive(s_irq_sem);
        }
        if (s_done_sem != NULL &&
            xSemaphoreTake(s_done_sem, pdMS_TO_TICKS(SI14_TASK_STOP_WAIT_MS)) != pdTRUE &&
            s_scan_task != NULL)
        {
            vTaskDelete(s_scan_task);
            s_scan_task = NULL;
        }
    }
    if (s_i2c_dev != NULL)
    {
        (void)i2c_master_bus_rm_device(s_i2c_dev);
        s_i2c_dev = NULL;
    }
    if (s_done_sem != NULL)
    {
        vSemaphoreDelete(s_done_sem);
        s_done_sem = NULL;
    }
    if (s_irq_sem != NULL)
    {
        vSemaphoreDelete(s_irq_sem);
        s_irq_sem = NULL;
    }
    s_key_cb = NULL;
    s_key_ctx = NULL;
    return ESP_OK;
}

void drv_si14tp_notify_wakeup(void)
{
    if (s_irq_sem != NULL)
    {
        xSemaphoreGive(s_irq_sem);
    }
}
