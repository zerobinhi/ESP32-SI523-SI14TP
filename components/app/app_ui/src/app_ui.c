/**
 * @file app_ui.c
 * @brief Smart lock animated UI state machine and offscreen scene compositor.
 */

#include "app_ui.h"
#include "drv_oled.h"
#include "lock_config.h"
#include <esp_check.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <stdio.h>
#include <string.h>

static const char *TAG = "app_ui";

#define APP_UI_FRAME_MS            33U
#define APP_UI_IDLE_FRAME_MS       70U
#define APP_UI_QUEUE_LEN           16U
#define APP_UI_TRANSITION_STEPS    6U
#define APP_UI_BOOT_DURATION_MS    1450
#define APP_UI_PIN_TIMEOUT_MS      8000
#define APP_UI_PIN_SHORT_MS        1500
#define APP_UI_ENROLL_FP_TIMEOUT   25000
#define APP_UI_ENROLL_CARD_TIMEOUT 30000
#define APP_UI_SLEEP_PRE_HOLD_MS   280U
#define APP_UI_FADE_OUT_MS         220U
#define APP_UI_FADE_IN_MS          180U
#define APP_UI_SLEEP_ACK_WAIT_MS   1000U
#define APP_UI_DEINIT_WAIT_MS      500U
#define APP_UI_STATUS_BAR_PAGES    2U

typedef enum
{
    SCENE_BOOT = 0,
    SCENE_IDLE,
    SCENE_PIN_INPUT,
    SCENE_FP_VERIFYING,
    SCENE_ENROLL,
    SCENE_RESULT,
    SCENE_SLEEPING,
} ui_scene_t;

typedef enum
{
    ICON_NONE = 0,
    ICON_FP_SCAN,
    ICON_CARD_WAVE,
    ICON_CHECK_OK,
    ICON_CROSS_FAIL,
    ICON_LOW_BAT,
} ui_icon_t;

typedef enum
{
    EVT_NONE = 0,
    EVT_IDLE,
    EVT_PIN_DIGIT,
    EVT_PIN_CLEARED,
    EVT_PIN_SHORT,
    EVT_FP_VERIFYING,
    EVT_FP_TIMEOUT,
    EVT_UNLOCK_RESULT,
    EVT_ENROLL,
    EVT_MANAGE,
    EVT_LOW_BAT,
    EVT_SLEEP_ENTER,
    EVT_WAKE_UP,
    EVT_REFRESH_BAR,
    EVT_DEINIT,
} ui_evt_type_t;

typedef struct
{
    ui_evt_type_t type;
    union
    {
        struct
        {
            uint8_t entered_len;
        } pin;
        struct
        {
            app_ui_auth_src_t src;
            bool success;
            int16_t detail_id;
        } unlock;
        struct
        {
            app_ui_enroll_kind_t kind;
            app_ui_enroll_stage_t stage;
            uint8_t step;
            uint8_t total_steps;
            int16_t detail_id;
        } enroll;
        struct
        {
            app_ui_manage_op_t op;
            bool success;
            int16_t detail_id;
        } manage;
    } data;
} ui_event_t;

typedef struct
{
    ui_scene_t scene;
    ui_icon_t icon;
    const char *line1;
    const char *line2;
    char badge[16];
    char status_tag[8];
    bool shake_on_enter;
    bool progress_bar;
    bool unlock_countdown;
    uint8_t enroll_step;
    uint8_t enroll_total;
    uint8_t pin_len;
    int64_t enter_ms;
    int64_t duration_ms;
    int64_t pin_digit_ms;
} ui_state_t;

static QueueHandle_t s_ui_queue = NULL;
static SemaphoreHandle_t s_state_mutex = NULL;
static SemaphoreHandle_t s_sleep_ack_sem = NULL;
static SemaphoreHandle_t s_ui_exit_sem = NULL;
static TaskHandle_t s_ui_task = NULL;
static volatile bool s_ui_running = false;

static int s_bat_mv = 0;
static uint8_t s_bat_level = 3;
static uint8_t s_wifi_sta = 0;
static uint8_t s_ws_clients = 0;

static ui_state_t s_ui = {0};
static uint8_t s_canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH];
static uint8_t s_prev_canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH];
static uint8_t s_next_canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH];

static bool s_transition_active = false;
static uint8_t s_transition_step = 0;
static int8_t s_transition_dir = 1;

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000LL;
}

static void state_lock(void)
{
    if (s_state_mutex != NULL)
    {
        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    }
}

static void state_unlock(void)
{
    if (s_state_mutex != NULL)
    {
        xSemaphoreGive(s_state_mutex);
    }
}

static void post_event(const ui_event_t *evt)
{
    if (!s_ui_running || s_ui_queue == NULL || evt == NULL)
    {
        return;
    }
    if (xQueueSend(s_ui_queue, evt, 0) != pdTRUE)
    {
        ESP_LOGD(TAG, "UI queue full, dropped evt=%d", (int)evt->type);
    }
}

static void format_id_badge(char *buf, size_t buf_sz, int16_t id)
{
    if (id < 0 || buf_sz == 0)
    {
        return;
    }
    uint16_t safe_id = (id > 999) ? 999U : (uint16_t)id;
    snprintf(buf, buf_sz, "ID:%02u", (unsigned)safe_id);
}

static void draw_wifi_icon(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x, int16_t y, bool connected, uint8_t phase)
{
    drv_oled_canvas_fill_rect(canvas, x + 4, y + 7, 2, 2, 1);

    if (connected)
    {
        drv_oled_canvas_draw_hline(canvas, x + 3, y + 5, 4, 1);
        drv_oled_canvas_draw_point(canvas, x + 2, y + 6, 1);
        drv_oled_canvas_draw_point(canvas, x + 7, y + 6, 1);

        if ((phase & 0x03U) != 0U)
        {
            drv_oled_canvas_draw_hline(canvas, x + 2, y + 3, 6, 1);
            drv_oled_canvas_draw_point(canvas, x + 1, y + 4, 1);
            drv_oled_canvas_draw_point(canvas, x + 8, y + 4, 1);
        }

        drv_oled_canvas_draw_hline(canvas, x + 1, y + 1, 8, 1);
        drv_oled_canvas_draw_point(canvas, x, y + 2, 1);
        drv_oled_canvas_draw_point(canvas, x + 9, y + 2, 1);
    }
    else
    {
        drv_oled_canvas_draw_hline(canvas, x + 3, y + 5, 4, 1);
        drv_oled_canvas_draw_point(canvas, x + 1, y + 2, 1);
        drv_oled_canvas_draw_point(canvas, x + 8, y + 2, 1);
        drv_oled_canvas_draw_hline(canvas, x + 2, y + 1, 6, 1);
    }
}

static void draw_mini_lock_icon(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x, int16_t y, bool unlocked)
{
    int16_t shackle_offset = unlocked ? -2 : 0;
    drv_oled_canvas_draw_hline(canvas, x + 2, y + shackle_offset, 5, 1);
    drv_oled_canvas_draw_vline(canvas, x + 1, y + 1 + shackle_offset, 3, 1);
    if (!unlocked)
    {
        drv_oled_canvas_draw_vline(canvas, x + 7, y + 1, 3, 1);
    }
    drv_oled_canvas_fill_round_rect(canvas, x, y + 4, 9, 6, 1, 1);
    drv_oled_canvas_draw_vline(canvas, x + 4, y + 6, 2, 0);
}

static void draw_status_bar(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], uint32_t frame)
{
    state_lock();
    int bat_mv = s_bat_mv;
    uint8_t bat_level = s_bat_level;
    uint8_t sta = s_wifi_sta;
    uint8_t ws = s_ws_clients;
    state_unlock();

    draw_wifi_icon(canvas, 2, 2, sta > 0, (uint8_t)(frame / 8));
    if (ws > 0)
    {
        drv_oled_canvas_show_string(canvas, 14, 1, "WEB", 12, 1);
    }
    else if (sta > 0)
    {
        char sta_buf[12];
        snprintf(sta_buf, sizeof(sta_buf), "%uC", (unsigned)sta);
        drv_oled_canvas_show_string(canvas, 14, 1, sta_buf, 12, 1);
    }
    else
    {
        drv_oled_canvas_show_string(canvas, 14, 1, "AP", 12, 1);
    }

    bool unlocked = (s_ui.scene == SCENE_RESULT && s_ui.icon == ICON_CHECK_OK && s_ui.unlock_countdown);
    draw_mini_lock_icon(canvas, 36, 2, unlocked);
    if (s_ui.status_tag[0] != '\0')
    {
        drv_oled_canvas_show_string(canvas, 47, 1, s_ui.status_tag, 12, 1);
    }

    if (bat_mv > 0)
    {
        char v_buf[16];
        int dv = (bat_mv + 50) / 100;
        if (dv < 0)
        {
            dv = 0;
        }
        if (dv > 99)
        {
            dv = 99;
        }
        snprintf(v_buf, sizeof(v_buf), "%u.%uV", (unsigned)(dv / 10), (unsigned)(dv % 10));
        drv_oled_canvas_show_string(canvas, 83, 1, v_buf, 12, 1);
    }

    bool show_bat = !(bat_level == 0 && ((frame / 10) & 1U));
    if (show_bat)
    {
        uint8_t icon_idx = (bat_level < DRV_OLED_BAT_ICON_COUNT) ? bat_level : 0U;
        drv_oled_canvas_draw_bitmap(canvas, 111, 2, k_oled_bat_icons[icon_idx], 16, 8, 1);
    }

    drv_oled_canvas_draw_hline(canvas, 0, 14, DRV_OLED_WIDTH, 1);
    if (s_ui.scene == SCENE_IDLE)
    {
        int16_t glint_x = (int16_t)((frame * 4) % (DRV_OLED_WIDTH + 20)) - 10;
        drv_oled_canvas_draw_hline(canvas, glint_x, 14, 6, 0);
        drv_oled_canvas_draw_hline(canvas, glint_x + 2, 13, 2, 1);
    }
}

static void draw_fingerprint_scan_icon(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x, int16_t y, uint32_t frame)
{
    int16_t cx = x + 16;
    int16_t cy = y + 17;

    drv_oled_canvas_draw_round_rect(canvas, x + 1, y + 1, 30, 30, 6, 1);
    drv_oled_canvas_draw_circle(canvas, cx, cy, 10, 1);
    drv_oled_canvas_draw_circle(canvas, cx, cy, 6, 1);
    drv_oled_canvas_draw_circle(canvas, cx, cy, 2, 1);
    drv_oled_canvas_fill_rect(canvas, cx - 10, cy + 7, 21, 5, 0);
    drv_oled_canvas_draw_round_rect(canvas, x + 1, y + 1, 30, 30, 6, 1);

    int16_t period = 24;
    int16_t t = (int16_t)(frame % period);
    int16_t scan_offset = (t < 12) ? (t * 2) : ((period - t) * 2);
    int16_t scan_y = y + 4 + scan_offset;
    drv_oled_canvas_draw_hline(canvas, x + 4, scan_y, 24, 1);
    drv_oled_canvas_draw_hline(canvas, x + 6, scan_y + 1, 20, 1);
}

static void draw_card_wave_icon(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x, int16_t y, uint32_t frame)
{
    drv_oled_canvas_draw_round_rect(canvas, x + 1, y + 5, 20, 22, 3, 1);
    drv_oled_canvas_fill_rect(canvas, x + 5, y + 5, 3, 22, 1);
    drv_oled_canvas_draw_rect(canvas, x + 11, y + 10, 6, 5, 1);

    uint8_t phase = (uint8_t)((frame / 5) % 4);
    for (uint8_t w = 0; w < 3; w++)
    {
        if (w < phase)
        {
            int16_t wx = x + 23 + (w * 3);
            int16_t h = 8 + (w * 4);
            int16_t wy = y + 16 - (h / 2);
            drv_oled_canvas_draw_vline(canvas, wx, wy + 1, h - 2, 1);
            drv_oled_canvas_draw_point(canvas, wx - 1, wy, 1);
            drv_oled_canvas_draw_point(canvas, wx - 1, wy + h - 1, 1);
        }
    }
}

static void draw_check_ok_icon(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x, int16_t y, uint32_t anim_step)
{
    int16_t cx = x + 16;
    int16_t cy = y + 16;
    drv_oled_canvas_draw_circle(canvas, cx, cy, 14, 1);
    if (anim_step >= 2U)
    {
        drv_oled_canvas_draw_circle(canvas, cx, cy, 13, 1);
    }

    uint8_t leg1 = (anim_step > 3U) ? 3U : (uint8_t)anim_step;
    if (leg1 > 0U)
    {
        int16_t ex = cx - 6 + (int16_t)(leg1 * 4 / 3);
        int16_t ey = cy + (int16_t)(leg1 * 5 / 3);
        drv_oled_canvas_draw_line(canvas, cx - 6, cy, ex, ey, 1);
        drv_oled_canvas_draw_line(canvas, cx - 6, cy + 1, ex, ey + 1, 1);
    }
    if (anim_step > 3U)
    {
        uint8_t leg2 = (uint8_t)(anim_step - 3U);
        if (leg2 > 5U)
        {
            leg2 = 5U;
        }
        int16_t ex = cx - 2 + (int16_t)(leg2 * 10 / 5);
        int16_t ey = cy + 5 - (int16_t)(leg2 * 10 / 5);
        drv_oled_canvas_draw_line(canvas, cx - 2, cy + 5, ex, ey, 1);
        drv_oled_canvas_draw_line(canvas, cx - 2, cy + 6, ex, ey + 1, 1);
    }
}

static void draw_cross_fail_icon(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x, int16_t y, uint32_t anim_step)
{
    int16_t cx = x + 16;
    int16_t cy = y + 16;
    drv_oled_canvas_draw_circle(canvas, cx, cy, 14, 1);
    drv_oled_canvas_draw_line(canvas, cx - 5, cy - 5, cx + 5, cy + 5, 1);
    drv_oled_canvas_draw_line(canvas, cx - 4, cy - 5, cx + 6, cy + 5, 1);
    drv_oled_canvas_draw_line(canvas, cx + 5, cy - 5, cx - 5, cy + 5, 1);
    drv_oled_canvas_draw_line(canvas, cx + 4, cy - 5, cx - 6, cy + 5, 1);
    if (anim_step < 2U)
    {
        drv_oled_canvas_draw_circle(canvas, cx, cy, 13, 1);
    }
}

static void draw_low_bat_icon(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int16_t x, int16_t y, uint32_t frame)
{
    drv_oled_canvas_draw_round_rect(canvas, x + 4, y + 7, 22, 18, 2, 1);
    drv_oled_canvas_fill_rect(canvas, x + 26, y + 12, 3, 8, 1);
    if ((frame / 6) & 1U)
    {
        drv_oled_canvas_fill_rect(canvas, x + 7, y + 10, 4, 12, 1);
        drv_oled_canvas_show_char(canvas, x + 14, y + 8, '!', 16, 1);
    }
}

static int8_t shake_offset_for_frame(uint32_t step)
{
    static const int8_t table[] = {4, -4, 3, -3, 2, -1, 1, 0};
    return (step < sizeof(table)) ? table[step] : 0;
}

static void render_boot_scene(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int64_t elapsed_ms)
{
    int32_t pct = (int32_t)(elapsed_ms * 100 / APP_UI_BOOT_DURATION_MS);
    if (pct < 0)
    {
        pct = 0;
    }
    if (pct > 100)
    {
        pct = 100;
    }

    int16_t split = (int16_t)((100 - pct) * 28 / 100);
    drv_oled_canvas_draw_text_centered(canvas, 0, DRV_OLED_WIDTH, 18 - (split / 3), "智能门锁", 16, 4, 1);
    drv_oled_canvas_draw_text_centered(canvas, 0, DRV_OLED_WIDTH, 38 + (split / 4), "系统启动中", 16, 1, 1);

    drv_oled_canvas_draw_round_rect(canvas, 14, 56, 100, 6, 2, 1);
    int16_t fill_w = (int16_t)(96 * pct / 100);
    if (fill_w > 0)
    {
        drv_oled_canvas_fill_rect(canvas, 16, 58, fill_w, 2, 1);
    }
}

static void render_idle_scene(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int64_t elapsed_ms, uint32_t frame)
{
    int16_t breath = (int16_t)((frame / 6) % 6);
    int16_t offset = (breath <= 3) ? breath : (6 - breath);

    drv_oled_canvas_draw_hline(canvas, 8 + offset, 28, 12, 1);
    drv_oled_canvas_draw_point(canvas, 6 + offset, 28, 1);
    drv_oled_canvas_draw_hline(canvas, 108 - offset, 28, 12, 1);
    drv_oled_canvas_draw_point(canvas, 121 - offset, 28, 1);

    drv_oled_canvas_draw_text_centered(canvas, 0, DRV_OLED_WIDTH, 20, "欢迎回家", 16, 2, 1);

    int64_t cycle = elapsed_ms % 7000LL;
    const char *sub1 = "请验证解锁";
    const char *sub2 = "指纹 刷卡 密码";
    if (cycle < 3200)
    {
        drv_oled_canvas_draw_text_centered(canvas, 0, DRV_OLED_WIDTH, 44, sub1, 16, 1, 1);
    }
    else if (cycle < 3500)
    {
        int16_t dy = (int16_t)((cycle - 3200) * 18 / 300);
        drv_oled_canvas_draw_text_centered(canvas, 0, DRV_OLED_WIDTH, 44 - dy, sub1, 16, 1, 1);
        drv_oled_canvas_draw_text_centered(canvas, 0, DRV_OLED_WIDTH, 62 - dy, sub2, 16, 0, 1);
    }
    else if (cycle < 6700)
    {
        drv_oled_canvas_draw_text_centered(canvas, 0, DRV_OLED_WIDTH, 44, sub2, 16, 0, 1);
    }
    else
    {
        int16_t dy = (int16_t)((cycle - 6700) * 18 / 300);
        drv_oled_canvas_draw_text_centered(canvas, 0, DRV_OLED_WIDTH, 44 - dy, sub2, 16, 0, 1);
        drv_oled_canvas_draw_text_centered(canvas, 0, DRV_OLED_WIDTH, 62 - dy, sub1, 16, 1, 1);
    }
}

static void render_pin_input_scene(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int64_t t_ms, uint32_t frame)
{
    int8_t dx = 0;
    if (s_ui.shake_on_enter)
    {
        uint32_t step = (uint32_t)((t_ms - s_ui.enter_ms) / 35);
        dx = shake_offset_for_frame(step);
    }

    const char *title = (s_ui.line1 != NULL) ? s_ui.line1 : "请输入密码";
    drv_oled_canvas_draw_text_centered(canvas, dx, DRV_OLED_WIDTH, 18, title, 16, 1, 1);

    const int16_t slot_w = 16;
    const int16_t slot_h = 20;
    const int16_t gap = 3;
    const int16_t start_x = 9 + dx;
    const int16_t start_y = 39;
    int64_t since_digit = t_ms - s_ui.pin_digit_ms;

    for (uint8_t i = 0; i < LOCK_PASSCODE_LEN; i++)
    {
        int16_t sx = start_x + (int16_t)i * (slot_w + gap);
        drv_oled_canvas_draw_round_rect(canvas, sx, start_y, slot_w, slot_h, 3, 1);

        if (i < s_ui.pin_len)
        {
            bool pop = ((uint8_t)(i + 1U) == s_ui.pin_len && since_digit >= 0 && since_digit < 120);
            drv_oled_canvas_fill_circle(canvas, sx + slot_w / 2, start_y + slot_h / 2, pop ? 4 : 3, 1);
        }
        else if (i == s_ui.pin_len && ((frame / 7) & 1U) == 0 && !s_ui.shake_on_enter)
        {
            drv_oled_canvas_draw_hline(canvas, sx + 4, start_y + slot_h - 4, slot_w - 8, 1);
        }
    }
}

static void render_card_info_scene(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int64_t elapsed_ms, uint32_t frame)
{
    uint32_t anim_step = (uint32_t)(elapsed_ms / 35);
    int8_t dx = s_ui.shake_on_enter ? shake_offset_for_frame(anim_step) : 0;

    int16_t icon_x = 4 + dx;
    int16_t icon_y = 18;
    switch (s_ui.icon)
    {
    case ICON_FP_SCAN:    draw_fingerprint_scan_icon(canvas, icon_x, icon_y, frame); break;
    case ICON_CARD_WAVE:  draw_card_wave_icon(canvas, icon_x, icon_y, frame);        break;
    case ICON_CHECK_OK:   draw_check_ok_icon(canvas, icon_x, icon_y, anim_step);     break;
    case ICON_CROSS_FAIL: draw_cross_fail_icon(canvas, icon_x, icon_y, anim_step);   break;
    case ICON_LOW_BAT:    draw_low_bat_icon(canvas, icon_x, icon_y, frame);          break;
    default:              break;
    }

    int16_t text_x = 42;
    int16_t text_w = DRV_OLED_WIDTH - text_x - 2;
    if (s_ui.line1 != NULL)
    {
        if (s_ui.badge[0] != '\0' && s_ui.scene == SCENE_ENROLL)
        {
            drv_oled_canvas_draw_text(canvas, text_x + dx, 18, s_ui.line1, 16, 0, 1);
            drv_oled_canvas_show_string(canvas, 108, 20, s_ui.badge, 12, 1);
        }
        else
        {
            drv_oled_canvas_draw_text_centered(canvas, text_x + dx, (uint16_t)text_w, 18, s_ui.line1, 16, 0, 1);
        }
    }

    if (s_ui.line2 != NULL)
    {
        drv_oled_canvas_draw_text_centered(canvas, text_x + dx, (uint16_t)text_w, 37, s_ui.line2, 16, 0, 1);
    }

    if (s_ui.unlock_countdown)
    {
        if (s_ui.badge[0] != '\0')
        {
            drv_oled_canvas_show_string(canvas, 42, 52, s_ui.badge, 12, 1);
        }
        int16_t bar_x = (s_ui.badge[0] != '\0') ? 76 : 42;
        int16_t bar_w = DRV_OLED_WIDTH - bar_x - 4;
        int32_t remain = (int32_t)LOCK_UNLOCK_HOLD_MS - (int32_t)elapsed_ms;
        if (remain < 0)
        {
            remain = 0;
        }
        drv_oled_canvas_draw_round_rect(canvas, bar_x, 56, bar_w, 6, 2, 1);
        int16_t fill_w = (int16_t)((bar_w - 4) * remain / (int32_t)LOCK_UNLOCK_HOLD_MS);
        if (fill_w > 0)
        {
            drv_oled_canvas_fill_rect(canvas, bar_x + 2, 58, fill_w, 2, 1);
        }
    }
    else if (s_ui.progress_bar && s_ui.enroll_total > 0U)
    {
        int16_t seg_total_w = DRV_OLED_WIDTH - 46;
        int16_t gap = 3;
        int16_t seg_w = (seg_total_w - (int16_t)(s_ui.enroll_total - 1U) * gap) / (int16_t)s_ui.enroll_total;
        for (uint8_t i = 0; i < s_ui.enroll_total; i++)
        {
            int16_t sx = 42 + (int16_t)i * (seg_w + gap);
            if (i < s_ui.enroll_step)
            {
                drv_oled_canvas_fill_round_rect(canvas, sx, 56, seg_w, 6, 1, 1);
            }
            else if (i == s_ui.enroll_step && ((frame / 6) & 1U) == 0)
            {
                drv_oled_canvas_draw_round_rect(canvas, sx, 56, seg_w, 6, 1, 1);
            }
            else
            {
                drv_oled_canvas_draw_hline(canvas, sx, 59, seg_w, 1);
            }
        }
    }
    else if (s_ui.badge[0] != '\0')
    {
        drv_oled_canvas_draw_text_centered(canvas, text_x, (uint16_t)text_w, 50, s_ui.badge, 12, 0, 1);
    }
    else if (s_ui.scene == SCENE_FP_VERIFYING || s_ui.scene == SCENE_ENROLL)
    {
        uint8_t dot_active = (uint8_t)((frame / 5) % 4);
        for (uint8_t d = 0; d < 4; d++)
        {
            int16_t cx = 64 + (int16_t)d * 10;
            if (d == dot_active)
            {
                drv_oled_canvas_fill_circle(canvas, cx, 58, 2, 1);
            }
            else
            {
                drv_oled_canvas_draw_point(canvas, cx, 58, 1);
            }
        }
    }
}

static void render_scene_frame(uint8_t canvas[DRV_OLED_PAGES][DRV_OLED_WIDTH], int64_t t_ms, uint32_t frame)
{
    drv_oled_canvas_clear(canvas, 0);
    draw_status_bar(canvas, frame);

    int64_t elapsed = t_ms - s_ui.enter_ms;
    switch (s_ui.scene)
    {
    case SCENE_BOOT:         render_boot_scene(canvas, elapsed);                break;
    case SCENE_IDLE:         render_idle_scene(canvas, elapsed, frame);         break;
    case SCENE_PIN_INPUT:    render_pin_input_scene(canvas, t_ms, frame);       break;
    case SCENE_FP_VERIFYING:
    case SCENE_ENROLL:
    case SCENE_RESULT:       render_card_info_scene(canvas, elapsed, frame);    break;
    case SCENE_SLEEPING:
        drv_oled_canvas_draw_text_centered(canvas, 0, DRV_OLED_WIDTH, 22, "即将休眠", 16, 1, 1);
        drv_oled_canvas_draw_text_centered(canvas, 0, DRV_OLED_WIDTH, 43, "轻触唤醒", 16, 1, 1);
        break;
    }
}

static void compose_slide_frame(uint8_t dst[DRV_OLED_PAGES][DRV_OLED_WIDTH],
                                const uint8_t prev_buf[DRV_OLED_PAGES][DRV_OLED_WIDTH],
                                const uint8_t next_buf[DRV_OLED_PAGES][DRV_OLED_WIDTH],
                                uint8_t step, uint8_t total_steps, int8_t dir)
{
    static const uint8_t ease_pct[APP_UI_TRANSITION_STEPS] = {20, 44, 66, 82, 94, 100};
    uint8_t pct = (step < total_steps && step < sizeof(ease_pct)) ? ease_pct[step] : 100U;
    uint16_t shift = (uint16_t)(DRV_OLED_WIDTH * pct / 100U);

    for (uint8_t p = APP_UI_STATUS_BAR_PAGES; p < DRV_OLED_PAGES; p++)
    {
        memset(dst[p], 0x00, DRV_OLED_WIDTH);
        for (uint16_t x = 0; x < DRV_OLED_WIDTH; x++)
        {
            if (dir >= 0)
            {
                if (x + shift < DRV_OLED_WIDTH)
                {
                    dst[p][x] = prev_buf[p][x + shift];
                }
                else
                {
                    uint16_t nx = x - (DRV_OLED_WIDTH - shift);
                    if (nx < DRV_OLED_WIDTH)
                    {
                        dst[p][x] = next_buf[p][nx];
                    }
                }
            }
            else
            {
                if (x >= shift)
                {
                    dst[p][x] = prev_buf[p][x - shift];
                }
                else
                {
                    uint16_t nx = DRV_OLED_WIDTH - shift + x;
                    if (nx < DRV_OLED_WIDTH)
                    {
                        dst[p][x] = next_buf[p][nx];
                    }
                }
            }
        }
    }
}

static void start_transition(ui_scene_t old_scene, const ui_state_t *new_state, int8_t dir, int64_t t_ms, uint32_t frame)
{
    if (old_scene != new_state->scene && old_scene != SCENE_SLEEPING)
    {
        memcpy(s_prev_canvas, s_canvas, sizeof(s_prev_canvas));
        s_ui = *new_state;
        render_scene_frame(s_next_canvas, t_ms, frame);
        s_transition_active = true;
        s_transition_step = 0;
        s_transition_dir = dir;
    }
    else
    {
        s_ui = *new_state;
        s_transition_active = false;
    }
}

static void handle_ui_event(const ui_event_t *evt, int64_t t_ms, uint32_t frame)
{
    ui_state_t next = s_ui;

    switch (evt->type)
    {
    case EVT_IDLE:
        next = (ui_state_t){.scene = SCENE_IDLE, .enter_ms = t_ms};
        strncpy(next.status_tag, "LOCK", sizeof(next.status_tag) - 1);
        start_transition(s_ui.scene, &next, -1, t_ms, frame);
        break;

    case EVT_PIN_DIGIT:
        if (s_ui.scene != SCENE_PIN_INPUT || s_ui.shake_on_enter)
        {
            next = (ui_state_t){
                .scene = SCENE_PIN_INPUT,
                .line1 = "请输入密码",
                .enter_ms = t_ms,
                .duration_ms = APP_UI_PIN_TIMEOUT_MS,
                .pin_len = evt->data.pin.entered_len,
                .pin_digit_ms = t_ms,
            };
            strncpy(next.status_tag, "PIN", sizeof(next.status_tag) - 1);
            start_transition(s_ui.scene, &next, 1, t_ms, frame);
        }
        else
        {
            s_ui.pin_len = evt->data.pin.entered_len;
            s_ui.pin_digit_ms = t_ms;
            s_ui.enter_ms = t_ms;
            s_ui.duration_ms = APP_UI_PIN_TIMEOUT_MS;
        }
        break;

    case EVT_PIN_CLEARED:
        next = (ui_state_t){
            .scene = SCENE_RESULT,
            .icon = ICON_CHECK_OK,
            .line1 = "密码已清空",
            .line2 = "请重新输入",
            .enter_ms = t_ms,
            .duration_ms = 1100,
        };
        strncpy(next.status_tag, "CLR", sizeof(next.status_tag) - 1);
        start_transition(s_ui.scene, &next, -1, t_ms, frame);
        break;

    case EVT_PIN_SHORT:
        next = (ui_state_t){
            .scene = SCENE_PIN_INPUT,
            .line1 = "密码需六位",
            .shake_on_enter = true,
            .pin_len = evt->data.pin.entered_len,
            .enter_ms = t_ms,
            .duration_ms = APP_UI_PIN_SHORT_MS,
            .pin_digit_ms = -1000,
        };
        strncpy(next.status_tag, "ERR", sizeof(next.status_tag) - 1);
        s_ui = next;
        s_transition_active = false;
        break;

    case EVT_FP_VERIFYING:
        next = (ui_state_t){
            .scene = SCENE_FP_VERIFYING,
            .icon = ICON_FP_SCAN,
            .line1 = "正在识别",
            .line2 = "请勿移开",
            .enter_ms = t_ms,
            .duration_ms = 6000,
        };
        strncpy(next.status_tag, "FP", sizeof(next.status_tag) - 1);
        start_transition(s_ui.scene, &next, 1, t_ms, frame);
        break;

    case EVT_FP_TIMEOUT:
        next = (ui_state_t){
            .scene = SCENE_RESULT,
            .icon = ICON_CROSS_FAIL,
            .line1 = "指纹超时",
            .line2 = "请重按手指",
            .shake_on_enter = true,
            .enter_ms = t_ms,
            .duration_ms = 1800,
        };
        strncpy(next.status_tag, "WAIT", sizeof(next.status_tag) - 1);
        start_transition(s_ui.scene, &next, 1, t_ms, frame);
        break;

    case EVT_UNLOCK_RESULT:
    {
        app_ui_auth_src_t src = evt->data.unlock.src;
        bool ok = evt->data.unlock.success;
        next = (ui_state_t){
            .scene = SCENE_RESULT,
            .icon = ok ? ICON_CHECK_OK : ICON_CROSS_FAIL,
            .shake_on_enter = !ok,
            .unlock_countdown = ok,
            .enter_ms = t_ms,
            .duration_ms = ok ? 2400 : 2000,
        };

        if (ok)
        {
            next.line2 = "门锁已开启";
            strncpy(next.status_tag, "OPEN", sizeof(next.status_tag) - 1);
            switch (src)
            {
            case APP_UI_AUTH_FINGERPRINT:
                next.line1 = "指纹解锁";
                format_id_badge(next.badge, sizeof(next.badge), evt->data.unlock.detail_id);
                break;
            case APP_UI_AUTH_CARD:     next.line1 = "刷卡解锁"; break;
            case APP_UI_AUTH_PASSWORD: next.line1 = "密码解锁"; break;
            case APP_UI_AUTH_APP:      next.line1 = "远程解锁"; break;
            }
        }
        else
        {
            next.line2 = "解锁失败";
            strncpy(next.status_tag, "ERR", sizeof(next.status_tag) - 1);
            switch (src)
            {
            case APP_UI_AUTH_FINGERPRINT: next.line1 = "指纹不匹配"; break;
            case APP_UI_AUTH_CARD:        next.line1 = "无效门禁卡"; break;
            case APP_UI_AUTH_PASSWORD:    next.line1 = "密码错误";   break;
            case APP_UI_AUTH_APP:         next.line1 = "远程解锁";   break;
            }
        }
        start_transition(s_ui.scene, &next, 1, t_ms, frame);
        break;
    }

    case EVT_ENROLL:
    {
        app_ui_enroll_kind_t kind = evt->data.enroll.kind;
        app_ui_enroll_stage_t stage = evt->data.enroll.stage;
        uint8_t step = evt->data.enroll.step;
        uint8_t total = (evt->data.enroll.total_steps > 0U) ? evt->data.enroll.total_steps : 5U;
        bool keep_live = false;

        next = (ui_state_t){.scene = SCENE_ENROLL, .enter_ms = t_ms};
        if (kind == APP_UI_ENROLL_FINGER)
        {
            strncpy(next.status_tag, "FP+", sizeof(next.status_tag) - 1);
            switch (stage)
            {
            case APP_UI_ENROLL_WAIT:
                next.icon = ICON_FP_SCAN;
                next.line1 = "录入指纹";
                next.line2 = "请按压手指";
                next.progress_bar = true;
                next.enroll_step = (s_ui.scene == SCENE_ENROLL) ? s_ui.enroll_step : 0U;
                next.enroll_total = total;
                next.duration_ms = APP_UI_ENROLL_FP_TIMEOUT;
                snprintf(next.badge, sizeof(next.badge), "%u/%u",
                         (unsigned)next.enroll_step, (unsigned)next.enroll_total);
                keep_live = (s_ui.scene == SCENE_ENROLL);
                break;
            case APP_UI_ENROLL_STEP:
                next.icon = ICON_FP_SCAN;
                next.line1 = "正在录入";
                next.line2 = "请重按手指";
                next.progress_bar = true;
                next.enroll_step = step;
                next.enroll_total = total;
                next.duration_ms = APP_UI_ENROLL_FP_TIMEOUT;
                snprintf(next.badge, sizeof(next.badge), "%u/%u",
                         (unsigned)step, (unsigned)total);
                keep_live = (s_ui.scene == SCENE_ENROLL);
                break;
            case APP_UI_ENROLL_SUCCESS:
                next.scene = SCENE_RESULT;
                next.icon = ICON_CHECK_OK;
                next.line1 = "指纹添加";
                next.line2 = "录入成功";
                next.duration_ms = 2200;
                format_id_badge(next.badge, sizeof(next.badge), evt->data.enroll.detail_id);
                break;
            case APP_UI_ENROLL_EXISTS:
                next.scene = SCENE_RESULT;
                next.icon = ICON_CROSS_FAIL;
                next.shake_on_enter = true;
                next.line1 = "指纹已存在";
                next.line2 = "请换指重试";
                next.duration_ms = 2200;
                break;
            case APP_UI_ENROLL_FULL:
                next.scene = SCENE_RESULT;
                next.icon = ICON_CROSS_FAIL;
                next.shake_on_enter = true;
                next.line1 = "指纹库已满";
                next.line2 = "无法添加";
                next.duration_ms = 2200;
                break;
            case APP_UI_ENROLL_CANCELED:
                next.scene = SCENE_RESULT;
                next.icon = ICON_CROSS_FAIL;
                next.line1 = "已取消";
                next.line2 = "录入指纹";
                next.duration_ms = 1500;
                break;
            default:
                next.scene = SCENE_RESULT;
                next.icon = ICON_CROSS_FAIL;
                next.shake_on_enter = true;
                next.line1 = "录入指纹";
                next.line2 = "添加失败";
                next.duration_ms = 2200;
                break;
            }
        }
        else
        {
            strncpy(next.status_tag, "NFC+", sizeof(next.status_tag) - 1);
            switch (stage)
            {
            case APP_UI_ENROLL_WAIT:
                next.icon = ICON_CARD_WAVE;
                next.line1 = "添加卡片";
                next.line2 = "请刷入新卡";
                next.duration_ms = APP_UI_ENROLL_CARD_TIMEOUT;
                break;
            case APP_UI_ENROLL_SUCCESS:
                next.scene = SCENE_RESULT;
                next.icon = ICON_CHECK_OK;
                next.line1 = "卡片添加";
                next.line2 = "录入成功";
                next.duration_ms = 2200;
                break;
            case APP_UI_ENROLL_EXISTS:
                next.scene = SCENE_RESULT;
                next.icon = ICON_CROSS_FAIL;
                next.shake_on_enter = true;
                next.line1 = "卡片已存在";
                next.line2 = "请换卡重试";
                next.duration_ms = 2200;
                break;
            case APP_UI_ENROLL_FULL:
                next.scene = SCENE_RESULT;
                next.icon = ICON_CROSS_FAIL;
                next.shake_on_enter = true;
                next.line1 = "卡片库已满";
                next.line2 = "无法添加";
                next.duration_ms = 2200;
                break;
            case APP_UI_ENROLL_CANCELED:
                next.scene = SCENE_RESULT;
                next.icon = ICON_CROSS_FAIL;
                next.line1 = "已取消";
                next.line2 = "添加卡片";
                next.duration_ms = 1500;
                break;
            default:
                next.scene = SCENE_RESULT;
                next.icon = ICON_CROSS_FAIL;
                next.line1 = "添加卡片";
                next.line2 = "添加失败";
                next.duration_ms = 2000;
                break;
            }
        }

        if (keep_live)
        {
            s_ui = next;
        }
        else
        {
            start_transition(s_ui.scene, &next, 1, t_ms, frame);
        }
        break;
    }

    case EVT_MANAGE:
    {
        app_ui_manage_op_t op = evt->data.manage.op;
        bool ok = evt->data.manage.success;
        next = (ui_state_t){
            .scene = SCENE_RESULT,
            .icon = ok ? ICON_CHECK_OK : ICON_CROSS_FAIL,
            .shake_on_enter = !ok,
            .enter_ms = t_ms,
            .duration_ms = 2000,
        };
        strncpy(next.status_tag, ok ? "DONE" : "ERR", sizeof(next.status_tag) - 1);

        switch (op)
        {
        case APP_UI_MANAGE_DEL_FINGER:
            next.line1 = "指纹删除";
            next.line2 = ok ? "删除成功" : "删除失败";
            format_id_badge(next.badge, sizeof(next.badge), evt->data.manage.detail_id);
            break;
        case APP_UI_MANAGE_CLEAR_FINGER:
            next.line1 = "清空指纹";
            next.line2 = ok ? "操作成功" : "操作失败";
            break;
        case APP_UI_MANAGE_DEL_CARD:
            next.line1 = "卡片删除";
            next.line2 = ok ? "删除成功" : "删除失败";
            break;
        case APP_UI_MANAGE_CLEAR_CARD:
            next.line1 = "清空卡片";
            next.line2 = ok ? "操作成功" : "操作失败";
            break;
        case APP_UI_MANAGE_SAVE_SETTINGS:
            next.line1 = "系统设置";
            next.line2 = ok ? "保存成功" : "保存失败";
            break;
        }
        start_transition(s_ui.scene, &next, 1, t_ms, frame);
        break;
    }

    case EVT_LOW_BAT:
        next = (ui_state_t){
            .scene = SCENE_RESULT,
            .icon = ICON_LOW_BAT,
            .line1 = "电量过低",
            .line2 = "请及时充电",
            .enter_ms = t_ms,
            .duration_ms = 2500,
        };
        strncpy(next.status_tag, "LOW", sizeof(next.status_tag) - 1);
        start_transition(s_ui.scene, &next, 1, t_ms, frame);
        break;

    case EVT_SLEEP_ENTER:
        s_ui = (ui_state_t){.scene = SCENE_SLEEPING, .enter_ms = t_ms};
        strncpy(s_ui.status_tag, "SLP", sizeof(s_ui.status_tag) - 1);
        s_transition_active = false;
        render_scene_frame(s_canvas, t_ms, frame);
        (void)drv_oled_present_buffer(s_canvas, true);
        vTaskDelay(pdMS_TO_TICKS(APP_UI_SLEEP_PRE_HOLD_MS));
        (void)drv_oled_fade_out(APP_UI_FADE_OUT_MS);
        if (s_sleep_ack_sem != NULL)
        {
            xSemaphoreGive(s_sleep_ack_sem);
        }
        break;

    case EVT_WAKE_UP:
        s_ui = (ui_state_t){.scene = SCENE_IDLE, .enter_ms = t_ms};
        strncpy(s_ui.status_tag, "LOCK", sizeof(s_ui.status_tag) - 1);
        s_transition_active = false;
        render_scene_frame(s_canvas, t_ms, frame);
        (void)drv_oled_present_buffer(s_canvas, true);
        (void)drv_oled_fade_in(DRV_OLED_DEFAULT_CONTRAST, APP_UI_FADE_IN_MS);
        break;

    case EVT_REFRESH_BAR:
    default:
        break;
    }
}

static void ui_task(void *arg)
{
    (void)arg;
    uint32_t frame = 0;

    s_ui = (ui_state_t){
        .scene = SCENE_BOOT,
        .enter_ms = now_ms(),
        .duration_ms = APP_UI_BOOT_DURATION_MS,
    };
    strncpy(s_ui.status_tag, "BOOT", sizeof(s_ui.status_tag) - 1);

    render_scene_frame(s_canvas, now_ms(), frame);
    (void)drv_oled_present_buffer(s_canvas, true);

    while (s_ui_running)
    {
        TickType_t wait_ticks = (s_ui.scene == SCENE_SLEEPING)
                                    ? portMAX_DELAY
                                    : pdMS_TO_TICKS((s_ui.scene == SCENE_IDLE && !s_transition_active)
                                                        ? APP_UI_IDLE_FRAME_MS
                                                        : APP_UI_FRAME_MS);

        ui_event_t evt;
        if (xQueueReceive(s_ui_queue, &evt, wait_ticks) == pdTRUE)
        {
            if (evt.type == EVT_DEINIT || !s_ui_running)
            {
                break;
            }
            handle_ui_event(&evt, now_ms(), frame);
            while (s_ui_running && xQueueReceive(s_ui_queue, &evt, 0) == pdTRUE)
            {
                if (evt.type == EVT_DEINIT)
                {
                    s_ui_running = false;
                    break;
                }
                handle_ui_event(&evt, now_ms(), frame);
            }
        }

        if (!s_ui_running)
        {
            break;
        }
        if (s_ui.scene == SCENE_SLEEPING)
        {
            continue;
        }

        int64_t t_ms = now_ms();
        if (s_ui.scene != SCENE_IDLE && s_ui.duration_ms > 0 && (t_ms - s_ui.enter_ms) >= s_ui.duration_ms)
        {
            ui_state_t idle = {.scene = SCENE_IDLE, .enter_ms = t_ms};
            strncpy(idle.status_tag, "LOCK", sizeof(idle.status_tag) - 1);
            start_transition(s_ui.scene, &idle, -1, t_ms, frame);
        }

        if (s_transition_active)
        {
            render_scene_frame(s_next_canvas, t_ms, frame);
            memcpy(s_canvas, s_next_canvas, DRV_OLED_WIDTH * APP_UI_STATUS_BAR_PAGES);
            compose_slide_frame(s_canvas, s_prev_canvas, s_next_canvas,
                                s_transition_step, APP_UI_TRANSITION_STEPS, s_transition_dir);
            s_transition_step++;
            if (s_transition_step >= APP_UI_TRANSITION_STEPS)
            {
                s_transition_active = false;
                memcpy(s_canvas, s_next_canvas, sizeof(s_canvas));
            }
        }
        else
        {
            render_scene_frame(s_canvas, t_ms, frame);
        }

        (void)drv_oled_present_buffer(s_canvas, false);
        frame++;
    }

    s_ui_task = NULL;
    if (s_ui_exit_sem != NULL)
    {
        xSemaphoreGive(s_ui_exit_sem);
    }
    vTaskDelete(NULL);
}

esp_err_t app_ui_init(void)
{
    if (s_ui_task != NULL)
    {
        return ESP_OK;
    }

    s_state_mutex = xSemaphoreCreateMutex();
    if (s_state_mutex == NULL)
    {
        return ESP_ERR_NO_MEM;
    }
    s_ui_queue = xQueueCreate(APP_UI_QUEUE_LEN, sizeof(ui_event_t));
    if (s_ui_queue == NULL)
    {
        goto cleanup;
    }
    s_sleep_ack_sem = xSemaphoreCreateBinary();
    if (s_sleep_ack_sem == NULL)
    {
        goto cleanup;
    }
    s_ui_exit_sem = xSemaphoreCreateBinary();
    if (s_ui_exit_sem == NULL)
    {
        goto cleanup;
    }

    s_ui_running = true;
    if (xTaskCreate(ui_task, "app_ui", LOCK_TASK_STACK_UI, NULL, LOCK_TASK_PRIO_UI, &s_ui_task) != pdPASS)
    {
        ESP_LOGE(TAG, "Failed to create app_ui task");
        s_ui_running = false;
        s_ui_task = NULL;
        goto cleanup;
    }

    ESP_LOGI(TAG, "UI engine started");
    return ESP_OK;

cleanup:
    (void)app_ui_deinit();
    return ESP_ERR_NO_MEM;
}

esp_err_t app_ui_deinit(void)
{
    s_ui_running = false;
    if (s_ui_task != NULL)
    {
        if (s_ui_queue != NULL)
        {
            ui_event_t evt = {.type = EVT_DEINIT};
            if (xQueueSendToFront(s_ui_queue, &evt, pdMS_TO_TICKS(50)) != pdTRUE)
            {
                (void)xQueueOverwrite(s_ui_queue, &evt);
            }
        }
        (void)xTaskAbortDelay(s_ui_task);
        if (s_ui_exit_sem != NULL &&
            xSemaphoreTake(s_ui_exit_sem, pdMS_TO_TICKS(APP_UI_DEINIT_WAIT_MS)) != pdTRUE &&
            s_ui_task != NULL)
        {
            vTaskDelete(s_ui_task);
            s_ui_task = NULL;
        }
    }
    if (s_ui_exit_sem != NULL)
    {
        vSemaphoreDelete(s_ui_exit_sem);
        s_ui_exit_sem = NULL;
    }
    if (s_sleep_ack_sem != NULL)
    {
        vSemaphoreDelete(s_sleep_ack_sem);
        s_sleep_ack_sem = NULL;
    }
    if (s_ui_queue != NULL)
    {
        vQueueDelete(s_ui_queue);
        s_ui_queue = NULL;
    }
    if (s_state_mutex != NULL)
    {
        SemaphoreHandle_t mtx = s_state_mutex;
        s_state_mutex = NULL;
        vSemaphoreDelete(mtx);
    }
    return ESP_OK;
}

void app_ui_update_battery(int voltage_mv, uint8_t level)
{
    state_lock();
    s_bat_mv = voltage_mv;
    s_bat_level = (level > 3U) ? 3U : level;
    state_unlock();

    ui_event_t evt = {.type = EVT_REFRESH_BAR};
    post_event(&evt);
}

void app_ui_update_wifi(uint8_t sta_count, uint8_t ws_clients)
{
    state_lock();
    s_wifi_sta = sta_count;
    s_ws_clients = ws_clients;
    state_unlock();

    ui_event_t evt = {.type = EVT_REFRESH_BAR};
    post_event(&evt);
}

void app_ui_show_idle(void)
{
    ui_event_t evt = {.type = EVT_IDLE};
    post_event(&evt);
}

void app_ui_show_pin_input(uint8_t entered_len)
{
    ui_event_t evt = {
        .type = EVT_PIN_DIGIT,
        .data.pin.entered_len = (entered_len > LOCK_PASSCODE_LEN) ? LOCK_PASSCODE_LEN : entered_len,
    };
    post_event(&evt);
}

void app_ui_show_pin_cleared(void)
{
    ui_event_t evt = {.type = EVT_PIN_CLEARED};
    post_event(&evt);
}

void app_ui_show_pin_too_short(uint8_t entered_len)
{
    ui_event_t evt = {
        .type = EVT_PIN_SHORT,
        .data.pin.entered_len = (entered_len > LOCK_PASSCODE_LEN) ? LOCK_PASSCODE_LEN : entered_len,
    };
    post_event(&evt);
}

void app_ui_show_fp_verifying(void)
{
    ui_event_t evt = {.type = EVT_FP_VERIFYING};
    post_event(&evt);
}

void app_ui_show_fp_timeout(void)
{
    ui_event_t evt = {.type = EVT_FP_TIMEOUT};
    post_event(&evt);
}

void app_ui_show_unlock_result(app_ui_auth_src_t src, bool success, int16_t detail_id)
{
    ui_event_t evt = {
        .type = EVT_UNLOCK_RESULT,
        .data.unlock = {
            .src = src,
            .success = success,
            .detail_id = detail_id,
        },
    };
    post_event(&evt);
}

void app_ui_show_enroll_state(app_ui_enroll_kind_t kind, app_ui_enroll_stage_t stage,
                              uint8_t step, uint8_t total_steps, int16_t detail_id)
{
    ui_event_t evt = {
        .type = EVT_ENROLL,
        .data.enroll = {
            .kind = kind,
            .stage = stage,
            .step = step,
            .total_steps = total_steps,
            .detail_id = detail_id,
        },
    };
    post_event(&evt);
}

void app_ui_show_manage_result(app_ui_manage_op_t op, bool success, int16_t detail_id)
{
    ui_event_t evt = {
        .type = EVT_MANAGE,
        .data.manage = {
            .op = op,
            .success = success,
            .detail_id = detail_id,
        },
    };
    post_event(&evt);
}

void app_ui_show_low_battery_warning(void)
{
    ui_event_t evt = {.type = EVT_LOW_BAT};
    post_event(&evt);
}

void app_ui_enter_sleep(void)
{
    if (s_ui_queue == NULL || s_sleep_ack_sem == NULL)
    {
        return;
    }
    xSemaphoreTake(s_sleep_ack_sem, 0);
    ui_event_t evt = {.type = EVT_SLEEP_ENTER};
    if (xQueueSend(s_ui_queue, &evt, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        if (xSemaphoreTake(s_sleep_ack_sem, pdMS_TO_TICKS(APP_UI_SLEEP_ACK_WAIT_MS)) != pdTRUE)
        {
            ESP_LOGW(TAG, "Timed out waiting for OLED sleep fade-out ack");
        }
    }
}

void app_ui_wake_up(void)
{
    ui_event_t evt = {.type = EVT_WAKE_UP};
    post_event(&evt);
}
