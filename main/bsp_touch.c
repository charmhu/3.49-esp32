/**
 * @file    bsp_touch.c
 * @brief   AXS15231B 触摸读取
 *
 * 协议与微雪例程完全一致（同一颗屏内触摸 IC）：
 *   写 0xB5 0xAB 0xA5 0x5A 0x00 0x00 0x00 0x0E 0x00 0x00 0x00
 *   读 32 字节 → buf[1] = 手指数(1~4)
 *                X = ((buf[2] & 0x0F) << 8) | buf[3]
 *                Y = ((buf[4] & 0x0F) << 8) | buf[5]
 *
 * 本板差异：
 *   · 触摸 I²C 与 TCA9538 共用 18/17（微雪是独立一路给触摸、另一路 48/47 给扩展器）
 *   · TP_INT 直连 IO16（微雪经 TCA9554 读）。本工程不依赖 INT，只打印电平：
 *     INT 一旦配错会导致"完全摸不动"，而 20ms 轮询一次的成本可以忽略。
 */
#include <string.h>
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "bsp_i2c.h"
#include "bsp_touch.h"
#include "user_config.h"

static const char *TAG = "bsp_touch";

static i2c_master_dev_handle_t s_tp_dev = NULL;
static uint32_t s_fail_cnt   = 0;
static bool     s_offline    = false;

#if BSP_TP_DEBUG_LOG
static int64_t  s_last_log_us = 0;   /* 仅在开日志时用于限流 */
#endif

static bool        s_last_pressed = false;
static lv_point_t  s_last_point   = {0, 0};

/* 最近一次成功读取的原始值 / 映射值，供 UI 显示 */
static uint16_t s_raw_x = 0, s_raw_y = 0;
static int32_t  s_scr_x = 0, s_scr_y = 0;
static bool     s_pressed = false;

#define TP_FAIL_LIMIT   30      /* 连续 30 次（约 0.6 s）读失败判离线，避免拖慢 LVGL */

static bool tp_transfer(uint8_t *rx, size_t rx_len)
{
    static const uint8_t cmd[11] = {0xB5, 0xAB, 0xA5, 0x5A, 0x00, 0x00, 0x00, 0x0E, 0x00, 0x00, 0x00};
    if (!s_tp_dev) {
        return false;
    }
    esp_err_t err = i2c_master_transmit_receive(s_tp_dev, cmd, sizeof(cmd), rx, rx_len, 20);
    if (err != ESP_OK) {
        if (s_fail_cnt < 0xFFFFFFFFu) {
            s_fail_cnt++;
        }
        if (s_fail_cnt == TP_FAIL_LIMIT) {
            s_offline = true;
            ESP_LOGE(TAG, "触摸连续 %u 次无应答，判定离线（查 0x3B 是否在线、FPC 是否插到位）",
                     (unsigned)s_fail_cnt);
        }
        return false;
    }
    s_fail_cnt = 0;
    s_offline  = false;
    return true;
}

bool bsp_touch_read_raw(uint16_t *raw_x, uint16_t *raw_y, bool *pressed)
{
    uint8_t buf[32] = {0};
    if (!tp_transfer(buf, sizeof(buf))) {
        if (raw_x) *raw_x = 0;
        if (raw_y) *raw_y = 0;
        if (pressed) *pressed = false;
        return false;
    }

    uint16_t x = (((uint16_t)buf[2] & 0x0F) << 8) | (uint16_t)buf[3];
    uint16_t y = (((uint16_t)buf[4] & 0x0F) << 8) | (uint16_t)buf[5];
    bool down  = (buf[1] > 0 && buf[1] < 5);

    if (raw_x) *raw_x = x;
    if (raw_y) *raw_y = y;
    if (pressed) *pressed = down;
    return true;
}

/** 原生坐标 → 屏幕坐标（竖屏 172x640） */
static void tp_map(uint16_t raw_x, uint16_t raw_y, int32_t *out_x, int32_t *out_y)
{
#if BSP_TP_SWAP_XY
    int32_t sx = (int32_t)raw_y;
    int32_t sy = (BSP_LCD_V_RES - 1) - (int32_t)raw_x;
#else
    int32_t sx = (int32_t)raw_x;
    int32_t sy = (int32_t)raw_y;
#endif

#if BSP_TP_FLIP_X
    sx = (BSP_LCD_H_RES - 1) - sx;
#endif
#if BSP_TP_FLIP_Y
    sy = (BSP_LCD_V_RES - 1) - sy;
#endif

    if (sx < 0) sx = 0;
    if (sy < 0) sy = 0;
    if (sx > BSP_LCD_H_RES - 1) sx = BSP_LCD_H_RES - 1;
    if (sy > BSP_LCD_V_RES - 1) sy = BSP_LCD_V_RES - 1;

    *out_x = sx;
    *out_y = sy;
}

void bsp_touch_get_last(uint16_t *raw_x, uint16_t *raw_y,
                        int32_t *scr_x, int32_t *scr_y, bool *pressed)
{
    if (raw_x) *raw_x = s_raw_x;
    if (raw_y) *raw_y = s_raw_y;
    if (scr_x) *scr_x = s_scr_x;
    if (scr_y) *scr_y = s_scr_y;
    if (pressed) *pressed = s_pressed;
}

static void touch_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    if (s_offline) {
        data->state = LV_INDEV_STATE_RELEASED;
        s_pressed = false;
        return;
    }

    uint16_t rx = 0, ry = 0;
    bool pressed = false;
    if (!bsp_touch_read_raw(&rx, &ry, &pressed)) {
        /* 单次读失败不要立刻报"抬起"，否则一次总线抖动会被 LVGL 当成一次点击，
         * 表现为"点一下触发两次"。沿用上一次状态即可。 */
        data->state = s_last_pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
        data->point = s_last_point;
        return;
    }

    if (pressed) {
        int32_t sx = 0, sy = 0;
        tp_map(rx, ry, &sx, &sy);

        s_raw_x = rx;
        s_raw_y = ry;
        s_scr_x = sx;
        s_scr_y = sy;
        s_pressed = true;

        data->point.x = (lv_coord_t)sx;
        data->point.y = (lv_coord_t)sy;
        data->state   = LV_INDEV_STATE_PRESSED;
        s_last_point   = data->point;
        s_last_pressed = true;

#if BSP_TP_DEBUG_LOG
        int64_t now = esp_timer_get_time();
        if (now - s_last_log_us > 200000) {
            s_last_log_us = now;
            ESP_LOGI(TAG, "TP raw=(%u,%u) -> screen=(%d,%d)  INT=%d",
                     (unsigned)rx, (unsigned)ry, (int)sx, (int)sy, gpio_get_level(BSP_PIN_TP_INT));
        }
#endif
    } else {
        data->state = LV_INDEV_STATE_RELEASED;
        s_last_pressed = false;
        s_pressed = false;
    }
}

esp_err_t bsp_touch_init(lv_display_t *disp)
{
    s_tp_dev = bsp_touch_i2c_dev();
    if (!s_tp_dev) {
        ESP_LOGE(TAG, "触摸设备句柄为空，请先调用 bsp_i2c_init()");
        return ESP_ERR_INVALID_STATE;
    }

    /* TP_INT：开漏输入、板上 R21 10k 上拉；这里只做诊断读取 */
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << BSP_PIN_TP_INT),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&io), TAG, "TP_INT gpio config failed");

    uint16_t rx = 0, ry = 0;
    bool pressed = false;
    if (bsp_touch_read_raw(&rx, &ry, &pressed)) {
        ESP_LOGI(TAG, "触摸在线：0x%02X 首帧 raw=(%u,%u) pressed=%d  TP_INT(IO%d)=%d",
                 (unsigned)BSP_TP_ADDR, (unsigned)rx, (unsigned)ry, pressed,
                 BSP_PIN_TP_INT, gpio_get_level(BSP_PIN_TP_INT));
    } else {
        ESP_LOGW(TAG, "触摸 0x%02X 首帧无应答（不影响屏自检，先看 I²C 扫描结果）", (unsigned)BSP_TP_ADDR);
    }

    lv_indev_t *indev = lv_indev_create();
    if (!indev) {
        return ESP_ERR_NO_MEM;
    }
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(indev, touch_read_cb);
    if (disp) {
        lv_indev_set_display(indev, disp);
    }
    return ESP_OK;
}

bool bsp_touch_offline(void)
{
    return s_offline;
}

uint32_t bsp_touch_fail_count(void)
{
    return s_fail_cnt;
}
