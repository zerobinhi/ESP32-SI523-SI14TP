/**
 * @file drv_si523.c
 * @brief Pure Si523 RFID reader and adaptive ACD card-detection driver.
 */

#include "drv_si523.h"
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
#include <inttypes.h>
#include <string.h>

static const char *TAG = "drv_si523";

/* ---------------- Si523 Register Map ---------------- */
#define SI523_REG_COMMAND       0x01U
#define SI523_REG_COM_IEN       0x02U
#define SI523_REG_DIV_IEN       0x03U
#define SI523_REG_COM_IRQ       0x04U
#define SI523_REG_DIV_IRQ       0x05U
#define SI523_REG_ERROR         0x06U
#define SI523_REG_STATUS2       0x08U
#define SI523_REG_FIFO_DATA     0x09U
#define SI523_REG_FIFO_LEVEL    0x0AU
#define SI523_REG_CONTROL       0x0CU
#define SI523_REG_BIT_FRAMING   0x0DU
#define SI523_REG_COLL          0x0EU
#define SI523_REG_ACD_CFG       0x0FU
#define SI523_REG_MODE          0x11U
#define SI523_REG_TX_MODE       0x12U
#define SI523_REG_RX_MODE       0x13U
#define SI523_REG_TX_CONTROL    0x14U
#define SI523_REG_TX_AUTO       0x15U
#define SI523_REG_RX_SEL        0x17U
#define SI523_REG_RX_THRESHOLD  0x18U
#define SI523_REG_PAGE2         0x20U
#define SI523_REG_CRC_RESULT_H  0x21U
#define SI523_REG_CRC_RESULT_L  0x22U
#define SI523_REG_MOD_WIDTH     0x24U
#define SI523_REG_RF_CFG        0x26U
#define SI523_REG_GS_N_ON       0x27U
#define SI523_REG_CW_GS_P       0x28U
#define SI523_REG_T_MODE        0x2AU
#define SI523_REG_T_PRESCALER   0x2BU
#define SI523_REG_T_RELOAD_H    0x2CU
#define SI523_REG_T_RELOAD_L    0x2DU
#define SI523_REG_VERSION       0x37U

/* ACD Sub-Registers */
#define SI523_ACD_REG_RCCFG1     0x00U
#define SI523_ACD_REG_ACRDCFG    0x01U
#define SI523_ACD_REG_MAN_REF    0x02U
#define SI523_ACD_REG_VAL_DELTA  0x03U
#define SI523_ACD_REG_ADC_VAL    0x06U
#define SI523_ACD_REG_WDT_CNT    0x07U
#define SI523_ACD_REG_ARI_CFG    0x08U
#define SI523_ACD_REG_ACC_CFG    0x09U
#define SI523_ACD_REG_LPD_CFG1   0x0AU
#define SI523_ACD_REG_RF_LOW_DET 0x0CU
#define SI523_ACD_REG_IRQ_EN     0x0EU
#define SI523_ACD_REG_IRQ_FLAG   0x0FU

/* Si523 Commands */
#define SI523_CMD_IDLE          0x00U
#define SI523_CMD_CALC_CRC      0x03U
#define SI523_CMD_ADC_EXCUTE    0x06U
#define SI523_CMD_TRANSCEIVE    0x0CU
#define SI523_CMD_AUTHENT       0x0EU
#define SI523_CMD_SOFT_RESET    0x0FU
#define SI523_CMD_ACD_ENTER     0xB0U

/* ISO14443A Constants */
#define SI523_PICC_REQ_IDL      0x26U
#define SI523_PICC_HALT         0x50U
#define SI523_PICC_ANTICOLL1    0x93U
#define SI523_PICC_ANTICOLL2    0x95U
#define SI523_PICC_ANTICOLL3    0x97U

#define SI523_MAX_RLEN               18U
#define SI523_RX_GAIN_33DB           0x48U
#define SI523_RX_GAIN_38DB           0x58U
#define SI523_RX_GAIN_43DB           0x68U
#define SI523_TX_CTRL_ANTENNA_MASK   0x03U
#define SI523_COM_IRQ_CLEAR_ALL      0x7FU
#define SI523_COM_IRQ_TIMER_BIT      0x01U
#define SI523_DIV_IRQ_CRC_BIT        0x04U
#define SI523_FIFO_FLUSH_BIT         0x80U
#define SI523_BIT_FRAMING_START      0x80U
#define SI523_STATUS2_CRYPTO1_ON     0x08U
#define SI523_COLL_VALUES_AFTER      0x80U
#define SI523_ERR_FLAG_MASK          0x1BU
#define SI523_CONTROL_STOP_TIMER     0x80U
#define SI523_CMD_POWERDOWN_BIT      0x10U
#define SI523_CMD_RCV_OFF_BIT        0x20U
#define SI523_RF_GAIN_MASK           0x70U
#define SI523_RF_CFG_DEFAULT         0x68U
#define SI523_COM_IEN_DEFAULT        0x80U
#define SI523_DIV_IEN_DEFAULT        0xC0U

/* Stable ACD configuration resisting Wi-Fi beacons & adjacent touch-panel capacitance */
#define SI523_ACD_RCCFG1_DEFAULT      0x03U /* 400ms poll interval (balanced power & beacon immunity) */
#define SI523_ACD_ACRDCFG_DEFAULT     0xAEU /* Relative mode + falling-edge + CardOnly + 5-poll warmup mask */
#define SI523_ACD_DELTA_MIN_1X        0x0AU /* Floor @ TR=1x */
#define SI523_ACD_DELTA_MAX_1X        0x1CU /* Ceiling @ TR=1x */
#define SI523_ACD_DELTA_MIN_3X        0x16U /* Floor @ TR=3x */
#define SI523_ACD_DELTA_MAX_3X        0x2EU /* Ceiling @ TR=3x */
#define SI523_ACD_MARGIN_1X           0x06U
#define SI523_ACD_MARGIN_3X           0x0AU
#define SI523_ACD_TARGET_MID          0x40U /* Midpoint of 7-bit ACD ADC [0..127] */
#define SI523_ACD_NOISE_BACKOFF_STEP  2U
#define SI523_ACD_NOISE_BACKOFF_MAX   8U
#define SI523_ACD_RETRY_DELTA_STEP    4U
#define SI523_ACD_WDT_CNT_DEFAULT     0xFFU
#define SI523_ACD_ARI_CFG_DEFAULT     0x00U
#define SI523_ACD_ACC_CFG_DEFAULT     0x40U /* ACCEn=1 (!=0x55) with reserved bits [5:0]=0 */
#define SI523_ACD_ACC_CLEAR_VAL       0x55U
#define SI523_ACD_RF_LOW_DET_DEFAULT  0x01U
#define SI523_ACD_IRQ_EN_DEFAULT      0x00U /* Mask OSCMon/RFLow/RFEx IRQs on IRQ pin */
#define SI523_ACD_IRQ_FLAG_CLEAR      0x0BU /* Clear OSCMonIrq|RFLowIrq|RFExIrq flags */

#define SI523_RAW_CMD_TIMEOUT_US      35000LL
#define SI523_FAST_POLL_SETTLE_US     1200U
#define SI523_ANTENNA_SETTLE_US       1500U
#define SI523_CARD_REPEAT_COOLDOWN_US 1200000LL
#define SI523_CARD_REMOVAL_GRACE_US   2500000LL
#define SI523_CRC_POLL_LIMIT          32U
#define SI523_READ_RETRY_PER_IRQ      2U
#define SI523_RECALIB_FAIL_THRESHOLD  3U
#define SI523_RUNTIME_FAIL_LIMIT      3U
#define SI523_RUNTIME_RETRY_MS        20U
#define SI523_RUNTIME_BACKOFF_MS      200U
#define SI523_GSN_NOMINAL             8U
#define SI523_TASK_STOP_WAIT_MS       500U

static SemaphoreHandle_t s_irq_sem = NULL;
static SemaphoreHandle_t s_done_sem = NULL;
static i2c_master_dev_handle_t s_i2c_dev = NULL;
static TaskHandle_t s_reader_task = NULL;
static bool s_isr_attached = false;
static volatile bool s_running = false;
static volatile bool s_rf_busy = false;
static volatile bool s_recalib_pending = false;

static drv_si523_card_cb_t s_card_cb = NULL;
static void *s_card_ctx = NULL;

static uint8_t s_acd_lpd_cfg = 0x0AU;
static uint8_t s_acd_ref_val = 0x40U;
static uint8_t s_acd_delta = SI523_ACD_DELTA_MIN_1X;
static uint8_t s_noise_backoff = 0U;
static uint8_t s_gsn_value = SI523_GSN_NOMINAL;
static uint8_t s_last_rx_gain_idx = 0U;
static uint8_t s_consec_fails = 0U;
static uint8_t s_last_uid[DRV_SI523_UID_MAX_LEN] = {0};
static uint8_t s_last_uid_len = 0U;
static int64_t s_last_card_us = 0;

static void IRAM_ATTR si523_isr_handler(void *arg)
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

static esp_err_t read_reg_checked(uint8_t reg, uint8_t *out_val)
{
    if (s_i2c_dev == NULL || out_val == NULL)
    {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t data = 0;
    esp_err_t err = i2c_master_transmit_receive(s_i2c_dev, &reg, 1, &data, 1, LOCK_I2C_TIMEOUT_MS);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Read reg 0x%02X failed (%s)", reg, esp_err_to_name(err));
        return err;
    }
    *out_val = data;
    return ESP_OK;
}

static esp_err_t set_bit_mask(uint8_t reg, uint8_t mask)
{
    uint8_t tmp = 0;
    ESP_RETURN_ON_ERROR(read_reg_checked(reg, &tmp), TAG, "Read before set bits failed");
    return write_reg(reg, (uint8_t)(tmp | mask));
}

static esp_err_t clear_bit_mask(uint8_t reg, uint8_t mask)
{
    uint8_t tmp = 0;
    ESP_RETURN_ON_ERROR(read_reg_checked(reg, &tmp), TAG, "Read before clear bits failed");
    return write_reg(reg, (uint8_t)(tmp & (uint8_t)(~mask)));
}

static void hard_reset(void)
{
    (void)bsp_board_gpio_set(LOCK_SI523_RST_PIN, false);
    esp_rom_delay_us(2000);
    (void)bsp_board_gpio_set(LOCK_SI523_RST_PIN, true);
    vTaskDelay(1);
}

static esp_err_t probe_chip(void)
{
    uint8_t ver = 0;
    ESP_RETURN_ON_ERROR(read_reg_checked(SI523_REG_VERSION, &ver), TAG, "Version probe failed");
    ESP_LOGI(TAG, "Si523 chip version=0x%02X", ver);
    ESP_RETURN_ON_FALSE(ver != 0x00U && ver != 0xFFU, ESP_ERR_NOT_FOUND,
                        TAG, "Invalid Si523 chip version");
    return ESP_OK;
}

static esp_err_t soft_reset(void)
{
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_COMMAND, SI523_CMD_SOFT_RESET), TAG, "Soft reset failed");

    bool power_down_cleared = false;
    for (uint8_t i = 0; i < 20U; i++)
    {
        uint8_t cmd_reg = 0;
        ESP_RETURN_ON_ERROR(read_reg_checked(SI523_REG_COMMAND, &cmd_reg), TAG, "Soft reset poll failed");
        if ((cmd_reg & SI523_CMD_POWERDOWN_BIT) == 0U)
        {
            power_down_cleared = true;
            break;
        }
        esp_rom_delay_us(500);
    }
    ESP_RETURN_ON_FALSE(power_down_cleared, ESP_ERR_TIMEOUT, TAG, "Soft reset PowerDown clear timed out");

    /* Keep nominal conductance with bit7=1 for both TX margin and ACD soft power-down compliance */
    if (s_gsn_value < SI523_GSN_NOMINAL)
    {
        s_gsn_value = SI523_GSN_NOMINAL;
    }
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_GS_N_ON, (uint8_t)((s_gsn_value << 4) | 0x08U)),
                        TAG, "GS_N_ON config failed");
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_CW_GS_P, 0x20U), TAG, "CW_GS_P config failed");
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_CONTROL, 0x10U), TAG, "CONTROL config failed");
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_RX_THRESHOLD, (6U << 4) | 4U),
                        TAG, "RX_THRESHOLD config failed");
    return write_reg(SI523_REG_RF_CFG, SI523_RF_CFG_DEFAULT);
}

static esp_err_t antenna_on_fast(void)
{
    uint8_t tx_ctrl = 0;
    ESP_RETURN_ON_ERROR(read_reg_checked(SI523_REG_TX_CONTROL, &tx_ctrl), TAG, "TX_CONTROL read failed");
    if ((tx_ctrl & SI523_TX_CTRL_ANTENNA_MASK) != SI523_TX_CTRL_ANTENNA_MASK)
    {
        ESP_RETURN_ON_ERROR(set_bit_mask(SI523_REG_TX_CONTROL, SI523_TX_CTRL_ANTENNA_MASK),
                            TAG, "Antenna enable failed");
        esp_rom_delay_us(SI523_ANTENNA_SETTLE_US);
    }
    return ESP_OK;
}

static esp_err_t antenna_off(void)
{
    return clear_bit_mask(SI523_REG_TX_CONTROL, SI523_TX_CTRL_ANTENNA_MASK);
}

static esp_err_t set_rx_gain(uint8_t gain)
{
    uint8_t reg_val = 0;
    ESP_RETURN_ON_ERROR(read_reg_checked(SI523_REG_RF_CFG, &reg_val), TAG, "RX gain read failed");
    reg_val = (uint8_t)((reg_val & (uint8_t)(~SI523_RF_GAIN_MASK)) | (gain & SI523_RF_GAIN_MASK));
    return write_reg(SI523_REG_RF_CFG, reg_val);
}

static esp_err_t calculate_crc(const uint8_t *in_buf, uint8_t data_len, uint8_t *out_buf)
{
    if (in_buf == NULL || out_buf == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }

    uint32_t timeout = SI523_CRC_POLL_LIMIT;

    /* DivIrqReg uses W1C clearing; write bit 0x04 directly instead of RMW */
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_DIV_IRQ, SI523_DIV_IRQ_CRC_BIT), TAG, "CRC IRQ clear failed");
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_COMMAND, SI523_CMD_IDLE), TAG, "CRC idle failed");
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_FIFO_LEVEL, SI523_FIFO_FLUSH_BIT), TAG, "CRC FIFO flush failed");

    for (uint8_t i = 0; i < data_len; i++)
    {
        ESP_RETURN_ON_ERROR(write_reg(SI523_REG_FIFO_DATA, in_buf[i]), TAG, "CRC FIFO write failed");
    }
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_COMMAND, SI523_CMD_CALC_CRC), TAG, "CRC start failed");

    uint8_t irq_reg = 0;
    do
    {
        ESP_RETURN_ON_ERROR(read_reg_checked(SI523_REG_DIV_IRQ, &irq_reg), TAG, "CRC IRQ poll failed");
        timeout--;
    } while ((timeout != 0U) && ((irq_reg & SI523_DIV_IRQ_CRC_BIT) == 0U));

    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_COMMAND, SI523_CMD_IDLE), TAG, "CRC stop failed");
    if ((irq_reg & SI523_DIV_IRQ_CRC_BIT) == 0U)
    {
        ESP_LOGW(TAG, "CRC calculation timed out");
        return ESP_ERR_TIMEOUT;
    }

    ESP_RETURN_ON_ERROR(read_reg_checked(SI523_REG_CRC_RESULT_L, &out_buf[0]), TAG, "CRC low read failed");
    return read_reg_checked(SI523_REG_CRC_RESULT_H, &out_buf[1]);
}

static esp_err_t transceive_cmd(uint8_t cmd, const uint8_t *in_buf, uint8_t in_len,
                                uint8_t *out_buf, uint32_t *out_bits)
{
    uint8_t irq_en = 0x00U;
    uint8_t wait_for = 0x00U;
    uint8_t reg_val = 0U;

    *out_bits = 0;

    if (cmd == SI523_CMD_AUTHENT)
    {
        irq_en = 0x12U;
        wait_for = 0x10U;
    }
    else if (cmd == SI523_CMD_TRANSCEIVE)
    {
        irq_en = 0x77U;
        wait_for = 0x30U;
    }

    /* ComIrqReg uses Set1=0 W1C clearing; clear all pending IRQ flags explicitly */
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_COM_IRQ, SI523_COM_IRQ_CLEAR_ALL), TAG, "Transceive IRQ clear failed");
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_COMMAND, SI523_CMD_IDLE), TAG, "Transceive idle failed");
    esp_rom_delay_us(50);
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_FIFO_LEVEL, SI523_FIFO_FLUSH_BIT), TAG, "Transceive FIFO flush failed");

    for (uint8_t i = 0; i < in_len; i++)
    {
        ESP_RETURN_ON_ERROR(write_reg(SI523_REG_FIFO_DATA, in_buf[i]), TAG, "Transceive FIFO write failed");
    }
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_COMMAND, cmd), TAG, "Transceive start failed");

    if (cmd == SI523_CMD_TRANSCEIVE)
    {
        ESP_RETURN_ON_ERROR(set_bit_mask(SI523_REG_BIT_FRAMING, SI523_BIT_FRAMING_START),
                            TAG, "Transceive start-bit set failed");
    }

    /* Most ISO14443A replies complete within ~1.2ms; sample early before yielding RTOS ticks */
    int64_t deadline_us = esp_timer_get_time() + SI523_RAW_CMD_TIMEOUT_US;
    esp_rom_delay_us(SI523_FAST_POLL_SETTLE_US);

    esp_err_t poll_err = ESP_OK;
    bool timed_out = false;
    while (true)
    {
        poll_err = read_reg_checked(SI523_REG_COM_IRQ, &reg_val);
        if (poll_err != ESP_OK)
        {
            break;
        }
        if ((reg_val & (SI523_COM_IRQ_TIMER_BIT | wait_for)) != 0U)
        {
            break;
        }
        if (esp_timer_get_time() >= deadline_us)
        {
            timed_out = true;
            break;
        }
        vTaskDelay(1);
    }

    esp_err_t stop_err = clear_bit_mask(SI523_REG_BIT_FRAMING, SI523_BIT_FRAMING_START);
    esp_err_t result = ESP_ERR_NOT_FOUND;

    if (poll_err != ESP_OK)
    {
        result = poll_err;
    }
    else if (stop_err != ESP_OK)
    {
        result = stop_err;
    }
    else if (!timed_out && ((reg_val & (wait_for | SI523_COM_IRQ_TIMER_BIT)) != 0U))
    {
        uint8_t err_reg = 0;
        ESP_RETURN_ON_ERROR(read_reg_checked(SI523_REG_ERROR, &err_reg), TAG, "Transceive error read failed");
        if ((err_reg & SI523_ERR_FLAG_MASK) == 0U &&
            (reg_val & irq_en & SI523_COM_IRQ_TIMER_BIT) == 0U &&
            (reg_val & wait_for) != 0U)
        {
            if (cmd == SI523_CMD_TRANSCEIVE)
            {
                uint8_t fifo_cnt = 0;
                uint8_t ctrl_reg = 0;
                ESP_RETURN_ON_ERROR(read_reg_checked(SI523_REG_FIFO_LEVEL, &fifo_cnt), TAG, "FIFO level read failed");
                ESP_RETURN_ON_ERROR(read_reg_checked(SI523_REG_CONTROL, &ctrl_reg), TAG, "FIFO control read failed");

                uint8_t last_bits = ctrl_reg & 0x07U;
                uint32_t recv_bits = (last_bits != 0U && fifo_cnt > 0U)
                                         ? ((uint32_t)(fifo_cnt - 1U) * 8U + last_bits)
                                         : ((uint32_t)fifo_cnt * 8U);
                if (fifo_cnt > SI523_MAX_RLEN)
                {
                    fifo_cnt = SI523_MAX_RLEN;
                }
                for (uint8_t i = 0; i < fifo_cnt; i++)
                {
                    ESP_RETURN_ON_ERROR(read_reg_checked(SI523_REG_FIFO_DATA, &out_buf[i]), TAG, "FIFO data read failed");
                }
                *out_bits = recv_bits;
            }
            result = ESP_OK;
        }
    }

    ESP_RETURN_ON_ERROR(set_bit_mask(SI523_REG_CONTROL, SI523_CONTROL_STOP_TIMER), TAG, "Timer stop failed");
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_COMMAND, SI523_CMD_IDLE), TAG, "Transceive stop failed");
    return result;
}

static esp_err_t picc_request(uint8_t req_code, uint8_t *tag_type)
{
    uint32_t recv_bits = 0;
    uint8_t fifo_buf[SI523_MAX_RLEN] = {0};

    ESP_RETURN_ON_ERROR(clear_bit_mask(SI523_REG_STATUS2, SI523_STATUS2_CRYPTO1_ON), TAG, "REQ crypto clr failed");
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_BIT_FRAMING, 0x07U), TAG, "REQ framing failed");
    ESP_RETURN_ON_ERROR(antenna_on_fast(), TAG, "REQ antenna enable failed");

    fifo_buf[0] = req_code;
    esp_err_t status = transceive_cmd(SI523_CMD_TRANSCEIVE, fifo_buf, 1, fifo_buf, &recv_bits);
    if (status != ESP_OK)
    {
        return status;
    }
    if (recv_bits != 0x10U)
    {
        return ESP_ERR_NOT_FOUND;
    }
    tag_type[0] = fifo_buf[0];
    tag_type[1] = fifo_buf[1];
    return ESP_OK;
}

static esp_err_t picc_anticoll(uint8_t *uid, uint8_t level)
{
    uint8_t xor_chk = 0;
    uint32_t recv_bits = 0;
    uint8_t fifo_buf[SI523_MAX_RLEN] = {0};

    ESP_RETURN_ON_ERROR(clear_bit_mask(SI523_REG_STATUS2, SI523_STATUS2_CRYPTO1_ON), TAG, "ANTICOLL crypto clr failed");
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_BIT_FRAMING, 0x00U), TAG, "ANTICOLL framing failed");
    ESP_RETURN_ON_ERROR(clear_bit_mask(SI523_REG_COLL, SI523_COLL_VALUES_AFTER), TAG, "ANTICOLL coll clr failed");

    fifo_buf[0] = level;
    fifo_buf[1] = 0x20U;
    esp_err_t status = transceive_cmd(SI523_CMD_TRANSCEIVE, fifo_buf, 2, fifo_buf, &recv_bits);
    if (status == ESP_OK)
    {
        if (recv_bits < 40U)
        {
            status = ESP_ERR_NOT_FOUND;
        }
        else
        {
            for (uint8_t i = 0; i < 4U; i++)
            {
                xor_chk ^= fifo_buf[i];
            }
            if (xor_chk != fifo_buf[4])
            {
                status = ESP_ERR_NOT_FOUND;
            }
            else
            {
                memcpy(uid, fifo_buf, 4U);
            }
        }
    }

    esp_err_t restore_err = set_bit_mask(SI523_REG_COLL, SI523_COLL_VALUES_AFTER);
    return (restore_err != ESP_OK) ? restore_err : status;
}

static esp_err_t picc_select(const uint8_t *uid, uint8_t level, uint8_t *sak)
{
    uint32_t recv_bits = 0;
    uint8_t fifo_buf[SI523_MAX_RLEN] = {0};

    fifo_buf[0] = level;
    fifo_buf[1] = 0x70U;
    fifo_buf[6] = 0U;
    for (uint8_t i = 0; i < 4U; i++)
    {
        fifo_buf[i + 2U] = uid[i];
        fifo_buf[6] ^= uid[i];
    }

    ESP_RETURN_ON_ERROR(calculate_crc(fifo_buf, 7, &fifo_buf[7]), TAG, "SELECT CRC failed");
    ESP_RETURN_ON_ERROR(clear_bit_mask(SI523_REG_STATUS2, SI523_STATUS2_CRYPTO1_ON), TAG, "SELECT crypto clr failed");

    esp_err_t status = transceive_cmd(SI523_CMD_TRANSCEIVE, fifo_buf, 9, fifo_buf, &recv_bits);
    if (status != ESP_OK)
    {
        return status;
    }
    if (recv_bits != 0x18U)
    {
        return ESP_ERR_NOT_FOUND;
    }

    uint8_t sak_crc[2] = {0};
    ESP_RETURN_ON_ERROR(calculate_crc(fifo_buf, 1, sak_crc), TAG, "SAK CRC failed");
    if (sak_crc[0] != fifo_buf[1] || sak_crc[1] != fifo_buf[2])
    {
        ESP_LOGW(TAG, "SELECT SAK CRC-A mismatch");
        return ESP_ERR_NOT_FOUND;
    }
    *sak = fifo_buf[0];
    return ESP_OK;
}

static void picc_halt(void)
{
    uint8_t fifo_buf[4] = {SI523_PICC_HALT, 0x00U, 0x00U, 0x00U};
    if (calculate_crc(fifo_buf, 2U, &fifo_buf[2]) == ESP_OK)
    {
        uint32_t recv_bits = 0;
        (void)transceive_cmd(SI523_CMD_TRANSCEIVE, fifo_buf, 4U, fifo_buf, &recv_bits);
    }
}

static esp_err_t type_a_init(bool enable_tx)
{
    ESP_RETURN_ON_ERROR(antenna_off(), TAG, "Type-A antenna off failed");
    ESP_RETURN_ON_ERROR(clear_bit_mask(SI523_REG_STATUS2, SI523_STATUS2_CRYPTO1_ON), TAG, "Type-A crypto clr failed");
    ESP_RETURN_ON_ERROR(set_bit_mask(SI523_REG_COM_IEN, SI523_COM_IEN_DEFAULT), TAG, "Type-A IRQ cfg failed");

    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_MODE, 0x3DU), TAG, "Type-A MODE failed");
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_MOD_WIDTH, 0x26U), TAG, "Type-A MOD_WIDTH failed");
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_RX_SEL, 0x86U), TAG, "Type-A RX_SEL failed");
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_RF_CFG, SI523_RF_CFG_DEFAULT), TAG, "Type-A RF_CFG failed");
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_TX_AUTO, 0x40U), TAG, "Type-A TX_AUTO failed");
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_TX_MODE, 0x00U), TAG, "Type-A TX_MODE failed");
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_RX_MODE, 0x00U), TAG, "Type-A RX_MODE failed");
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_CONTROL, 0x10U), TAG, "Type-A CONTROL failed");

    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_T_MODE, 0x80U), TAG, "Type-A T_MODE failed");
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_T_PRESCALER, 0xA9U), TAG, "Type-A T_PRESCALER failed");
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_T_RELOAD_H, 0x03U), TAG, "Type-A T_RELOAD_H failed");
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_T_RELOAD_L, 0xE8U), TAG, "Type-A T_RELOAD_L failed");

    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_COMMAND, SI523_CMD_IDLE), TAG, "Type-A IDLE failed");
    ESP_RETURN_ON_ERROR(clear_bit_mask(SI523_REG_COMMAND, SI523_CMD_RCV_OFF_BIT), TAG, "Type-A RX enable failed");

    if (enable_tx)
    {
        return antenna_on_fast();
    }
    return ESP_OK;
}

static esp_err_t type_a_get_uid(uint8_t *uid, uint8_t *uid_len)
{
    static const uint8_t anticoll_levels[3] = {
        SI523_PICC_ANTICOLL1,
        SI523_PICC_ANTICOLL2,
        SI523_PICC_ANTICOLL3,
    };
    static const uint8_t rx_gains[3] = {
        SI523_RX_GAIN_43DB,
        SI523_RX_GAIN_33DB,
        SI523_RX_GAIN_38DB,
    };

    if (uid == NULL || uid_len == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t atqa[2] = {0};
    uint8_t uid_buf[12] = {0};
    uint8_t sak = 0;
    uint8_t offset = 0;
    bool req_ok = false;
    uint8_t matched_gain_idx = s_last_rx_gain_idx;

    for (uint8_t g = 0; g < 3U; g++)
    {
        uint8_t idx = (uint8_t)((s_last_rx_gain_idx + g) % 3U);
        ESP_RETURN_ON_ERROR(set_rx_gain(rx_gains[idx]), TAG, "Type-A RX gain failed");
        esp_err_t status = picc_request(SI523_PICC_REQ_IDL, atqa);
        if (status == ESP_OK)
        {
            req_ok = true;
            matched_gain_idx = idx;
            break;
        }
        if (status != ESP_ERR_NOT_FOUND)
        {
            return status;
        }
    }
    if (!req_ok)
    {
        ESP_LOGD(TAG, "Type-A request found no card");
        return ESP_ERR_NOT_FOUND;
    }

    for (uint8_t level = 0; level < 3U; level++)
    {
        uint8_t *seg = &uid_buf[level * 4U];
        esp_err_t status = picc_anticoll(seg, anticoll_levels[level]);
        if (status != ESP_OK)
        {
            ESP_LOGW(TAG, "Anticoll L%u failed (%s)", (unsigned)(level + 1U), esp_err_to_name(status));
            return status;
        }
        status = picc_select(seg, anticoll_levels[level], &sak);
        if (status != ESP_OK)
        {
            ESP_LOGW(TAG, "Select L%u failed (%s)", (unsigned)(level + 1U), esp_err_to_name(status));
            return status;
        }

        uint8_t seg_len = (level < 2U && seg[0] == 0x88U) ? 3U : 4U;
        const uint8_t *seg_src = (seg_len == 3U) ? &seg[1] : seg;
        if ((uint16_t)offset + seg_len > DRV_SI523_UID_MAX_LEN)
        {
            ESP_LOGW(TAG, "UID overflow blocked (offset=%u, seg=%u)", offset, seg_len);
            return ESP_ERR_NOT_FOUND;
        }
        memcpy(uid + offset, seg_src, seg_len);
        offset += seg_len;

        if ((sak & 0x04U) == 0U)
        {
            break;
        }
        if (level == 2U)
        {
            ESP_LOGW(TAG, "Invalid cascade bit still set at L3");
            return ESP_ERR_NOT_FOUND;
        }
    }

    if (offset != 4U && offset != 7U && offset != 10U)
    {
        ESP_LOGW(TAG, "Invalid ISO14443A UID length: %u", offset);
        return ESP_ERR_NOT_FOUND;
    }

    s_last_rx_gain_idx = matched_gain_idx;
    *uid_len = offset;
    ESP_LOGI(TAG, "UID detected (len=%u)", *uid_len);
    return ESP_OK;
}

static inline esp_err_t write_acd_reg(uint8_t acd_reg, uint8_t value)
{
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_PAGE2, (uint8_t)((acd_reg << 2) | 0x40U)),
                        TAG, "ACD page select failed");
    return write_reg(SI523_REG_ACD_CFG, value);
}

static inline esp_err_t read_acd_reg(uint8_t acd_reg, uint8_t *out_val)
{
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_PAGE2, (uint8_t)((acd_reg << 2) | 0x40U)),
                        TAG, "ACD page select failed");
    return read_reg_checked(SI523_REG_ACD_CFG, out_val);
}

static esp_err_t trigger_single_acd_adc(uint8_t *out_val)
{
    /* Datasheet Sec 6.3.1: write ADC_EXCUTE twice, waiting >=100us after each write, then read 0x0F_G */
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_COMMAND, SI523_CMD_ADC_EXCUTE), TAG, "First ADC_EXCUTE failed");
    esp_rom_delay_us(150);
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_COMMAND, SI523_CMD_ADC_EXCUTE), TAG, "Second ADC_EXCUTE failed");
    esp_rom_delay_us(150);
    return read_acd_reg(SI523_ACD_REG_ADC_VAL, out_val);
}

static esp_err_t sample_acd_adc(uint8_t k_val, uint8_t *out_val, uint8_t *out_span)
{
    *out_val = 0U;
    if (out_span != NULL)
    {
        *out_span = 0x7FU;
    }

    ESP_RETURN_ON_ERROR(write_acd_reg(SI523_ACD_REG_LPD_CFG1, k_val), TAG, "ACD K config failed");
    esp_rom_delay_us(200);

    uint8_t min_v = 0x7FU;
    uint8_t max_v = 0U;
    uint16_t sum = 0;
    uint8_t valid = 0;

    for (uint8_t m = 0; m < 12U; m++)
    {
        uint8_t sample = 0;
        ESP_RETURN_ON_ERROR(trigger_single_acd_adc(&sample), TAG, "ACD ADC sample failed");
        if (sample == 0U || sample == 0x7FU)
        {
            return ESP_ERR_INVALID_RESPONSE;
        }
        if (sample < min_v)
        {
            min_v = sample;
        }
        if (sample > max_v)
        {
            max_v = sample;
        }
        sum += sample;
        valid++;
        esp_rom_delay_us(150);
    }

    if (out_span != NULL)
    {
        *out_span = (valid > 0U) ? (uint8_t)(max_v - min_v) : 0x7FU;
    }
    if (valid == 0U)
    {
        return ESP_ERR_INVALID_RESPONSE;
    }
    *out_val = (uint8_t)(sum / valid);
    return ESP_OK;
}

static uint8_t clamp_acd_delta(uint8_t k_val, uint8_t c_val, uint16_t raw_delta)
{
    uint8_t tr_bits = (uint8_t)((k_val >> 5) & 0x03U);
    uint8_t floor_v = (tr_bits == 0U) ? SI523_ACD_DELTA_MIN_1X : SI523_ACD_DELTA_MIN_3X;
    uint8_t cap_v = (tr_bits == 0U) ? SI523_ACD_DELTA_MAX_1X : SI523_ACD_DELTA_MAX_3X;

    uint16_t delta = raw_delta;
    if (delta < floor_v)
    {
        delta = floor_v;
    }
    if (delta > cap_v)
    {
        delta = cap_v;
    }
    if (c_val <= (uint8_t)delta + 4U)
    {
        delta = (c_val > 8U) ? (uint16_t)(c_val - 4U) : 4U;
    }
    return (uint8_t)delta;
}

static esp_err_t prepare_acd_rf(bool enable_tx)
{
    ESP_RETURN_ON_ERROR(soft_reset(), TAG, "ACD soft reset failed");
    ESP_RETURN_ON_ERROR(type_a_init(enable_tx), TAG, "ACD Type-A config failed");
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_TX_CONTROL, 0x83U), TAG, "ACD TX config failed");
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_GS_N_ON, (uint8_t)((s_gsn_value << 4) | 0x08U)),
                        TAG, "ACD GSN config failed");
    return ESP_OK;
}

static esp_err_t acd_auto_calc(void)
{
    static const uint8_t vcon_table[8] = {0x0FU, 0x0EU, 0x0DU, 0x0CU, 0x0BU, 0x0AU, 0x09U, 0x08U};

    hard_reset();
    s_gsn_value = SI523_GSN_NOMINAL;
    ESP_RETURN_ON_ERROR(prepare_acd_rf(true), TAG, "AutoCalc RF init failed");
    vTaskDelay(1); /* Let 13.56MHz antenna resonator & envelope capacitor settle before ADC sweeps */

    /* Prefer TR=1x (0x00) centered near SI523_ACD_TARGET_MID; avoid 7x/15x noise amplification */
    uint8_t best_k = 0;
    uint8_t best_c = 0;
    uint8_t best_span = 0x7FU;
    uint8_t best_dist = 0xFFU;

    for (uint8_t tr = 0; tr <= 1U; tr++)
    {
        for (uint8_t i = 0; i < 8U; i++)
        {
            uint8_t k_cand = (uint8_t)((tr << 5) | vcon_table[i]);
            uint8_t span = 0;
            uint8_t val = 0;
            esp_err_t sample_err = sample_acd_adc(k_cand, &val, &span);
            if (sample_err != ESP_ERR_INVALID_RESPONSE)
            {
                ESP_RETURN_ON_ERROR(sample_err, TAG, "AutoCalc ADC sweep I2C failed");
            }
            if (sample_err == ESP_OK && val >= 0x18U && val <= 0x6CU && span <= 0x14U)
            {
                uint8_t dist = (val > SI523_ACD_TARGET_MID)
                                   ? (uint8_t)(val - SI523_ACD_TARGET_MID)
                                   : (uint8_t)(SI523_ACD_TARGET_MID - val);
                if (best_k == 0U || dist < best_dist)
                {
                    best_k = k_cand;
                    best_c = val;
                    best_span = span;
                    best_dist = dist;
                }
            }
            if ((i & 1U) == 1U)
            {
                vTaskDelay(1);
            }
        }
        /* Keep TR=1x whenever a centered baseline was found; only try TR=3x if 1x was too weak */
        if (best_k != 0U && best_c >= 0x24U)
        {
            break;
        }
    }

    if (best_k != 0U)
    {
        s_acd_lpd_cfg = best_k;
        s_acd_ref_val = best_c;
    }
    else
    {
        ESP_LOGW(TAG, "ACD AutoCalc fallback to nominal K/C (1x)");
        s_acd_lpd_cfg = 0x0AU;
        s_acd_ref_val = 0x40U;
        best_span = 0x0AU;
    }

    /* Stage 2: re-initialize RF cleanly & sample across ~150ms (>1 Wi-Fi beacon) */
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_COMMAND, SI523_CMD_IDLE), TAG, "AutoCalc sweep stop failed");
    ESP_RETURN_ON_ERROR(prepare_acd_rf(true), TAG, "AutoCalc Stage2 RF init failed");
    ESP_RETURN_ON_ERROR(write_acd_reg(SI523_ACD_REG_LPD_CFG1, s_acd_lpd_cfg), TAG, "AutoCalc Stage2 K failed");
    vTaskDelay(1);

    uint8_t samples[15] = {0};
    uint8_t valid_cnt = 0;
    for (uint8_t j = 0; j < 15U; j++)
    {
        uint8_t s = 0;
        ESP_RETURN_ON_ERROR(trigger_single_acd_adc(&s), TAG, "AutoCalc Stage2 ADC failed");
        if (s != 0U && s != 0x7FU)
        {
            samples[valid_cnt++] = s;
        }
        vTaskDelay(1);
    }
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_COMMAND, SI523_CMD_IDLE), TAG, "AutoCalc Stage2 stop failed");

    if (valid_cnt >= 6U)
    {
        for (uint8_t i = 0; i + 1U < valid_cnt; i++)
        {
            for (uint8_t j = 0; j + 1U < (uint8_t)(valid_cnt - i); j++)
            {
                if (samples[j] > samples[j + 1U])
                {
                    uint8_t swap = samples[j];
                    samples[j] = samples[j + 1U];
                    samples[j + 1U] = swap;
                }
            }
        }

        /* Drop lowest & highest single outliers before computing steady baseline C */
        uint16_t sum = 0;
        for (uint8_t j = 1U; j < (uint8_t)(valid_cnt - 1U); j++)
        {
            sum += samples[j];
        }
        s_acd_ref_val = (uint8_t)(sum / (uint8_t)(valid_cnt - 2U));

        uint8_t long_span = (uint8_t)(samples[valid_cnt - 1U] - samples[0]);
        if (best_span == 0x7FU || long_span > best_span)
        {
            best_span = long_span;
        }
    }
    else
    {
        ESP_LOGW(TAG, "ACD Stage2 had only %u valid samples, keeping C=0x%02X", valid_cnt, s_acd_ref_val);
    }

    uint8_t tr_bits = (uint8_t)((s_acd_lpd_cfg >> 5) & 0x03U);
    uint8_t margin = (tr_bits == 0U) ? SI523_ACD_MARGIN_1X : SI523_ACD_MARGIN_3X;
    uint16_t raw_delta = (uint16_t)best_span + margin + s_noise_backoff;
    s_acd_delta = clamp_acd_delta(s_acd_lpd_cfg, s_acd_ref_val, raw_delta);

    ESP_LOGI(TAG, "ACD AutoCalc: K=0x%02X (TR=%ux), C=0x%02X, Delta=0x%02X (span=%u), GSN=%u",
             s_acd_lpd_cfg, (tr_bits == 0U) ? 1U : 3U, s_acd_ref_val,
             s_acd_delta, best_span, s_gsn_value);
    return ESP_OK;
}

static esp_err_t acd_arm(void)
{
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_COM_IRQ, 0x7FU), TAG, "ACD COM IRQ clear failed");
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_DIV_IRQ, 0x7FU), TAG, "ACD DIV IRQ clear failed");
    ESP_RETURN_ON_ERROR(write_acd_reg(SI523_ACD_REG_IRQ_FLAG, SI523_ACD_IRQ_FLAG_CLEAR), TAG, "ACD flag clear failed");
    ESP_RETURN_ON_ERROR(write_acd_reg(SI523_ACD_REG_ACC_CFG, SI523_ACD_ACC_CLEAR_VAL), TAG, "ACD ACC clear failed");

    ESP_RETURN_ON_ERROR(write_acd_reg(SI523_ACD_REG_RCCFG1, SI523_ACD_RCCFG1_DEFAULT), TAG, "ACD RCCFG1 failed");
    ESP_RETURN_ON_ERROR(write_acd_reg(SI523_ACD_REG_ACRDCFG, SI523_ACD_ACRDCFG_DEFAULT), TAG, "ACD ACRDCFG failed");
    ESP_RETURN_ON_ERROR(write_acd_reg(SI523_ACD_REG_MAN_REF, s_acd_ref_val), TAG, "ACD MAN_REF failed");
    ESP_RETURN_ON_ERROR(write_acd_reg(SI523_ACD_REG_VAL_DELTA, s_acd_delta), TAG, "ACD DELTA failed");
    ESP_RETURN_ON_ERROR(write_acd_reg(SI523_ACD_REG_WDT_CNT, SI523_ACD_WDT_CNT_DEFAULT), TAG, "ACD WDT failed");
    ESP_RETURN_ON_ERROR(write_acd_reg(SI523_ACD_REG_ARI_CFG, SI523_ACD_ARI_CFG_DEFAULT), TAG, "ACD ARI failed");
    ESP_RETURN_ON_ERROR(write_acd_reg(SI523_ACD_REG_LPD_CFG1, s_acd_lpd_cfg), TAG, "ACD K failed");
    ESP_RETURN_ON_ERROR(write_acd_reg(SI523_ACD_REG_RF_LOW_DET, SI523_ACD_RF_LOW_DET_DEFAULT), TAG, "ACD RF_LOW failed");
    ESP_RETURN_ON_ERROR(write_acd_reg(SI523_ACD_REG_IRQ_EN, SI523_ACD_IRQ_EN_DEFAULT), TAG, "ACD IRQ_EN failed");

    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_COM_IEN, SI523_COM_IEN_DEFAULT), TAG, "ACD COM_IEN failed");
    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_DIV_IEN, SI523_DIV_IEN_DEFAULT), TAG, "ACD DIV_IEN failed");

    ESP_RETURN_ON_ERROR(write_acd_reg(SI523_ACD_REG_ACC_CFG, SI523_ACD_ACC_CFG_DEFAULT), TAG, "ACD ACC enable failed");
    return write_reg(SI523_REG_COMMAND, SI523_CMD_ACD_ENTER);
}

static esp_err_t enter_acd_mode(bool recalibrate)
{
    if (recalibrate)
    {
        ESP_RETURN_ON_ERROR(acd_auto_calc(), TAG, "ACD recalibration failed");
    }
    else
    {
        ESP_RETURN_ON_ERROR(prepare_acd_rf(false), TAG, "ACD entry RF init failed");
        ESP_RETURN_ON_ERROR(write_acd_reg(SI523_ACD_REG_LPD_CFG1, s_acd_lpd_cfg), TAG, "ACD entry K failed");
    }
    return acd_arm();
}

static esp_err_t process_acd_irq(uint8_t *out_event)
{
    *out_event = 0U;

    uint8_t div_irq = 0;
    ESP_RETURN_ON_ERROR(read_reg_checked(SI523_REG_DIV_IRQ, &div_irq), TAG, "ACD IRQ read failed");
    if ((div_irq & 0x40U) != 0U)
    {
        ESP_RETURN_ON_ERROR(write_reg(SI523_REG_DIV_IRQ, 0x40U), TAG, "ACD card IRQ clear failed");
        *out_event = 1U;
        return ESP_OK;
    }
    if ((div_irq & 0x20U) != 0U)
    {
        ESP_RETURN_ON_ERROR(write_reg(SI523_REG_DIV_IRQ, 0x20U), TAG, "ACD timer IRQ clear failed");
        *out_event = 2U;
        return ESP_OK;
    }

    ESP_RETURN_ON_ERROR(write_reg(SI523_REG_DIV_IRQ, 0x60U), TAG, "ACD other IRQ clear failed");
    ESP_RETURN_ON_ERROR(write_acd_reg(SI523_ACD_REG_IRQ_FLAG, SI523_ACD_IRQ_FLAG_CLEAR), TAG, "ACD sub-IRQ clear failed");
    return write_acd_reg(SI523_ACD_REG_ACC_CFG, SI523_ACD_ACC_CLEAR_VAL);
}

static esp_err_t handle_card_irq(void)
{
    uint8_t uid[DRV_SI523_UID_MAX_LEN] = {0};
    uint8_t uid_len = 0;
    bool read_ok = false;

    for (uint8_t i = 0; i < SI523_READ_RETRY_PER_IRQ; i++)
    {
        if (i == 0U)
        {
            /* Fast wake from ACD AutoPoll preserving Type-A configuration; full reset only on retry */
            ESP_RETURN_ON_ERROR(clear_bit_mask(SI523_REG_COMMAND, SI523_CMD_RCV_OFF_BIT), TAG, "Fast wake RCV failed");
            ESP_RETURN_ON_ERROR(clear_bit_mask(SI523_REG_STATUS2, SI523_STATUS2_CRYPTO1_ON), TAG, "Fast wake crypto failed");
            ESP_RETURN_ON_ERROR(antenna_on_fast(), TAG, "Fast wake antenna failed");
        }
        else
        {
            ESP_RETURN_ON_ERROR(soft_reset(), TAG, "Retry soft reset failed");
            ESP_RETURN_ON_ERROR(type_a_init(true), TAG, "Retry Type-A config failed");
        }

        esp_err_t status = type_a_get_uid(uid, &uid_len);
        if (status == ESP_OK)
        {
            read_ok = true;
            break;
        }
        if (status != ESP_ERR_NOT_FOUND)
        {
            return status;
        }
    }

    int64_t now_us = esp_timer_get_time();
    if (!read_ok)
    {
        /* Relative ACD (ACDMode=1) also fires when removing a card shortly after a valid scan; don't raise Delta */
        bool in_removal_grace = (s_last_card_us > 0) && ((now_us - s_last_card_us) < SI523_CARD_REMOVAL_GRACE_US);
        if (in_removal_grace)
        {
            ESP_LOGD(TAG, "Ignoring post-card removal ACD edge within grace window");
            return enter_acd_mode(false);
        }

        s_consec_fails++;
        bool recalibrate = (s_consec_fails >= SI523_RECALIB_FAIL_THRESHOLD);
        if (s_noise_backoff < SI523_ACD_NOISE_BACKOFF_MAX)
        {
            s_noise_backoff = (uint8_t)(s_noise_backoff + SI523_ACD_NOISE_BACKOFF_STEP);
            if (s_noise_backoff > SI523_ACD_NOISE_BACKOFF_MAX)
            {
                s_noise_backoff = SI523_ACD_NOISE_BACKOFF_MAX;
            }
        }

        if (recalibrate)
        {
            ESP_LOGW(TAG, "Read UID failed %u times, recalibrating ACD", s_consec_fails);
            s_consec_fails = 0;
        }
        else
        {
            /* Step Delta upward immediately instead of re-arming with the same false-triggering threshold */
            s_acd_delta = clamp_acd_delta(s_acd_lpd_cfg, s_acd_ref_val,
                                          (uint16_t)s_acd_delta + SI523_ACD_RETRY_DELTA_STEP);
            ESP_LOGW(TAG, "No card after retries (%u/%u), raising Delta=0x%02X",
                     s_consec_fails, SI523_RECALIB_FAIL_THRESHOLD, s_acd_delta);
        }
        return enter_acd_mode(recalibrate);
    }

    picc_halt();
    s_consec_fails = 0;
    if (s_noise_backoff > 0U)
    {
        s_noise_backoff--;
    }

    bool same_uid = (uid_len == s_last_uid_len && memcmp(uid, s_last_uid, uid_len) == 0);
    bool is_cooldown_dup = same_uid && (s_last_card_us > 0) &&
                           ((now_us - s_last_card_us) < SI523_CARD_REPEAT_COOLDOWN_US);
    memcpy(s_last_uid, uid, uid_len);
    s_last_uid_len = uid_len;
    s_last_card_us = now_us;

    /* Return Si523 to low-power ACD polling before invoking business callback */
    ESP_RETURN_ON_ERROR(enter_acd_mode(false), TAG, "Post-card ACD entry failed");

    if (!is_cooldown_dup && s_card_cb != NULL)
    {
        s_card_cb(uid, uid_len, s_card_ctx);
    }
    return ESP_OK;
}

static void si523_task(void *arg)
{
    (void)arg;
    uint8_t consecutive_errors = 0U;
    xSemaphoreTake(s_irq_sem, 0);
    (void)gpio_set_intr_type(LOCK_SI523_INT_PIN, GPIO_INTR_NEGEDGE);
    (void)gpio_intr_enable(LOCK_SI523_INT_PIN);

    while (s_running)
    {
        if (xSemaphoreTake(s_irq_sem, portMAX_DELAY) != pdTRUE)
        {
            continue;
        }
        if (!s_running)
        {
            break;
        }

        s_rf_busy = true;
        (void)gpio_intr_disable(LOCK_SI523_INT_PIN);
        (void)gpio_set_intr_type(LOCK_SI523_INT_PIN, GPIO_INTR_DISABLE);
        esp_err_t runtime_err = ESP_OK;

        if (s_recalib_pending)
        {
            ESP_LOGI(TAG, "Running deferred post-Wi-Fi ACD baseline calibration");
            vTaskDelay(pdMS_TO_TICKS(120));
            if (s_running)
            {
                runtime_err = enter_acd_mode(true);
            }
            if (runtime_err == ESP_OK)
            {
                s_recalib_pending = false;
            }
        }
        else
        {
            uint8_t irq_event = 0U;
            runtime_err = process_acd_irq(&irq_event);
            if (runtime_err == ESP_OK)
            {
                if (irq_event == 1U)
                {
                    ESP_LOGD(TAG, "ACD_IRQ triggered, probing Type-A");
                    runtime_err = handle_card_irq();
                }
                else
                {
                    ESP_LOGD(TAG, "ACD timer/other IRQ (%u): refreshing ACD", irq_event);
                    runtime_err = enter_acd_mode(false);
                }
            }
        }

        if (runtime_err == ESP_OK && s_running && gpio_get_level(LOCK_SI523_INT_PIN) == 0)
        {
            ESP_LOGW(TAG, "INT pin still low after ACD entry, re-arming");
            runtime_err = acd_arm();
        }

        if (runtime_err != ESP_OK)
        {
            consecutive_errors++;
            ESP_LOGE(TAG, "ACD runtime operation failed %u/%u (%s)",
                     consecutive_errors, SI523_RUNTIME_FAIL_LIMIT, esp_err_to_name(runtime_err));
            if (consecutive_errors >= SI523_RUNTIME_FAIL_LIMIT)
            {
                ESP_LOGW(TAG, "Backing off before Si523 ACD retry");
                consecutive_errors = 0U;
                vTaskDelay(pdMS_TO_TICKS(SI523_RUNTIME_BACKOFF_MS));
            }
            else
            {
                vTaskDelay(pdMS_TO_TICKS(SI523_RUNTIME_RETRY_MS));
            }
        }
        else
        {
            consecutive_errors = 0U;
        }

        xSemaphoreTake(s_irq_sem, 0);
        if (s_running)
        {
            if (runtime_err != ESP_OK)
            {
                xSemaphoreGive(s_irq_sem);
            }
            (void)gpio_set_intr_type(LOCK_SI523_INT_PIN, GPIO_INTR_NEGEDGE);
            (void)gpio_intr_enable(LOCK_SI523_INT_PIN);
        }
        s_rf_busy = false;
    }

    s_reader_task = NULL;
    if (s_done_sem != NULL)
    {
        xSemaphoreGive(s_done_sem);
    }
    vTaskDelete(NULL);
}

esp_err_t drv_si523_init(drv_si523_card_cb_t cb, void *user_ctx)
{
    if (s_reader_task != NULL)
    {
        return ESP_OK;
    }

    s_card_cb = cb;
    s_card_ctx = user_ctx;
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
        .device_address = LOCK_SI523_I2C_ADDR,
        .scl_speed_hz = LOCK_I2C_FREQ_HZ,
    };
    ESP_GOTO_ON_ERROR(i2c_master_bus_add_device(bus, &dev_cfg, &s_i2c_dev),
                      cleanup, TAG, "Add I2C device failed");

    ESP_GOTO_ON_ERROR(bsp_board_gpio_config_output(LOCK_SI523_RST_PIN, false, true),
                      cleanup, TAG, "RST GPIO config failed");
    ESP_GOTO_ON_ERROR(bsp_board_gpio_config_input(LOCK_SI523_INT_PIN, true, false, GPIO_INTR_DISABLE),
                      cleanup, TAG, "INT GPIO config failed");

    ESP_GOTO_ON_ERROR(bsp_board_gpio_isr_ensure(), cleanup, TAG, "GPIO ISR install failed");
    ESP_GOTO_ON_ERROR(gpio_isr_handler_add(LOCK_SI523_INT_PIN, si523_isr_handler, NULL),
                      cleanup, TAG, "Add ISR handler failed");
    s_isr_attached = true;
    ESP_GOTO_ON_ERROR(gpio_intr_disable(LOCK_SI523_INT_PIN), cleanup, TAG, "Disable INT failed");

    hard_reset();
    ESP_GOTO_ON_ERROR(probe_chip(), cleanup, TAG, "Si523 chip probe failed");
    ESP_GOTO_ON_ERROR(acd_auto_calc(), cleanup, TAG, "Si523 ACD calibration failed");
    ESP_GOTO_ON_ERROR(acd_arm(), cleanup, TAG, "Si523 ACD arm failed");

    s_running = true;
    if (xTaskCreate(si523_task, "drv_si523", LOCK_TASK_STACK_SI523,
                    NULL, LOCK_TASK_PRIO_SI523, &s_reader_task) != pdPASS)
    {
        ESP_LOGE(TAG, "Failed to create drv_si523 task");
        s_running = false;
        ret = ESP_ERR_NO_MEM;
        goto cleanup;
    }

    ESP_LOGI(TAG, "Si523 RFID driver initialized");
    return ESP_OK;

cleanup:
    (void)drv_si523_deinit();
    return ret;
}

esp_err_t drv_si523_deinit(void)
{
    s_running = false;
    if (s_isr_attached)
    {
        (void)gpio_intr_disable(LOCK_SI523_INT_PIN);
        (void)gpio_isr_handler_remove(LOCK_SI523_INT_PIN);
        s_isr_attached = false;
    }
    if (s_reader_task != NULL)
    {
        if (s_irq_sem != NULL)
        {
            xSemaphoreGive(s_irq_sem);
        }
        if (s_done_sem != NULL &&
            xSemaphoreTake(s_done_sem, pdMS_TO_TICKS(SI523_TASK_STOP_WAIT_MS)) != pdTRUE &&
            s_reader_task != NULL)
        {
            vTaskDelete(s_reader_task);
            s_reader_task = NULL;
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
    s_rf_busy = false;
    s_recalib_pending = false;
    s_noise_backoff = 0U;
    s_gsn_value = SI523_GSN_NOMINAL;
    s_last_rx_gain_idx = 0U;
    s_consec_fails = 0U;
    memset(s_last_uid, 0, sizeof(s_last_uid));
    s_last_uid_len = 0U;
    s_last_card_us = 0;
    s_card_cb = NULL;
    s_card_ctx = NULL;
    return ESP_OK;
}

bool drv_si523_is_busy(void)
{
    return s_rf_busy;
}

void drv_si523_notify_wakeup(void)
{
    if (s_irq_sem != NULL)
    {
        xSemaphoreGive(s_irq_sem);
    }
}

esp_err_t drv_si523_recalibrate(void)
{
    if (s_reader_task == NULL || s_irq_sem == NULL)
    {
        return ESP_ERR_INVALID_STATE;
    }
    s_recalib_pending = true;
    xSemaphoreGive(s_irq_sem);
    return ESP_OK;
}
