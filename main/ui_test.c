/**
 * @file    ui_test.c
 * @brief   LVGL v9 测试主页
 *
 * 版面（172 x 640 竖屏，全部 ASCII —— 默认字体没有中文字形，
 *       中文只会显示成方块/空白，所以界面文字一律用英文，串口日志才用中文）：
 *
 *   y   8   标题  LCD 3.49 V2.0
 *   y  30   副标题 172x640 QSPI
 *   y  52   ─────────────
 *   y  60   LCD   : OK
 *   y  76   I2C   : 0x3B/0x70
 *   y  92   TOUCH : OK
 *   y 108   BL    : 60%
 *   y 130   raw   : 1234,567
 *   y 148   x,y   : 85,320        （大字号）
 *   y 200   触摸画板 160x300（白底），落点显示蓝点
 *   y 512   背光滑块
 *   y 566   [ LVGL DEMO ] 按钮
 */
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "lvgl.h"
#include "lv_demos.h"

#include "bsp_lcd.h"
#include "bsp_touch.h"
#include "ui_test.h"
#include "user_config.h"

static const char *TAG = "ui_test";

static lv_obj_t  *s_scr     = NULL;
static lv_obj_t  *s_pad     = NULL;
static lv_obj_t  *s_dot     = NULL;
static lv_obj_t  *s_lbl_pos = NULL;
static lv_obj_t  *s_lbl_raw = NULL;
static lv_obj_t  *s_lbl_bl  = NULL;
static lv_obj_t  *s_lbl_tp  = NULL;
static lv_timer_t *s_tick   = NULL;

#define PAD_X   6
#define PAD_Y   200
#define PAD_W   160
#define PAD_H   300

/* ------------------------------------------------------------------ */
static lv_obj_t *mk_label(lv_obj_t *parent, const char *txt, int x, int y, const lv_font_t *font, uint32_t color)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, txt);
    lv_obj_set_pos(l, x, y);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    if (font) {
        lv_obj_set_style_text_font(l, font, 0);
    }
    return l;
}

/* 触摸画板：落点换算到画板坐标后放蓝点 */
static void pad_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code != LV_EVENT_PRESSED && code != LV_EVENT_PRESSING) {
        return;
    }
    lv_indev_t *indev = lv_indev_active();
    if (!indev) {
        return;
    }
    lv_point_t p;
    lv_indev_get_point(indev, &p);

    lv_area_t pad_area;
    lv_obj_get_coords(s_pad, &pad_area);

    int32_t lx = (int32_t)p.x - pad_area.x1;
    int32_t ly = (int32_t)p.y - pad_area.y1;
    if (lx < 0) lx = 0;
    if (ly < 0) ly = 0;
    if (lx > PAD_W - 1) lx = PAD_W - 1;
    if (ly > PAD_H - 1) ly = PAD_H - 1;

    lv_obj_set_pos(s_dot, lx - 8, ly - 8);
}

static void slider_event_cb(lv_event_t *e)
{
    lv_obj_t *sl = lv_event_get_target(e);
    int32_t v = lv_slider_get_value(sl);
    bsp_lcd_backlight_set((uint8_t)v);
    lv_label_set_text_fmt(s_lbl_bl, "BL    : %d%%", (int)bsp_lcd_backlight_get());
}

static void btn_demo_cb(lv_event_t *e)
{
    (void)e;
    ESP_LOGI(TAG, "启动 lv_demo_widgets（复位后回到本页）");
    if (s_tick) {
        lv_timer_delete(s_tick);
        s_tick = NULL;
    }
    lv_demo_widgets();
}

/* 50ms 刷新：坐标 + 触摸状态 */
static void tick_cb(lv_timer_t *t)
{
    (void)t;
    uint16_t rx = 0, ry = 0;
    int32_t  sx = 0, sy = 0;
    bool     pressed = false;

    bsp_touch_get_last(&rx, &ry, &sx, &sy, &pressed);

    if (bsp_touch_offline()) {
        lv_label_set_text(s_lbl_tp, "TOUCH : OFFLINE");
    } else if (pressed) {
        lv_label_set_text(s_lbl_tp, "TOUCH : PRESS");
    } else {
        lv_label_set_text(s_lbl_tp, "TOUCH : IDLE");
    }

    lv_label_set_text_fmt(s_lbl_raw, "raw   : %u,%u", (unsigned)rx, (unsigned)ry);
    lv_label_set_text_fmt(s_lbl_pos, "%d,%d", (int)sx, (int)sy);
}

/* ------------------------------------------------------------------ */
void ui_test_create(const char *lcd_txt, const char *i2c_txt, const char *tp_txt)
{
    s_scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_scr, lv_color_hex(0x0D1117), 0);
    lv_obj_set_style_pad_all(s_scr, 0, 0);
    lv_obj_remove_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);

    mk_label(s_scr, "LCD 3.49 V2.0", 6, 6,  &lv_font_montserrat_16, 0xE6EDF3);
    mk_label(s_scr, "172x640 QSPI",  6, 28, &lv_font_montserrat_12, 0x7D8590);

    lv_obj_t *line = lv_obj_create(s_scr);
    lv_obj_set_pos(line, 6, 48);
    lv_obj_set_size(line, 160, 1);
    lv_obj_set_style_bg_color(line, lv_color_hex(0x30363D), 0);
    lv_obj_set_style_border_width(line, 0, 0);
    lv_obj_remove_flag(line, LV_OBJ_FLAG_SCROLLABLE);

    lv_label_set_text_fmt(mk_label(s_scr, "", 6, 54, &lv_font_montserrat_12, 0x7D8590), "LCD   : %s", lcd_txt);
    lv_label_set_text_fmt(mk_label(s_scr, "", 6, 70, &lv_font_montserrat_12, 0x7D8590), "I2C   : %s", i2c_txt);

    s_lbl_tp = mk_label(s_scr, "", 6, 86, &lv_font_montserrat_12, 0x58A6FF);
    lv_label_set_text_fmt(s_lbl_tp, "TOUCH : %s", tp_txt);

    s_lbl_bl = mk_label(s_scr, "", 6, 102, &lv_font_montserrat_12, 0x7D8590);
    lv_label_set_text_fmt(s_lbl_bl, "BL    : %d%%", (int)bsp_lcd_backlight_get());

    s_lbl_raw = mk_label(s_scr, "raw   : -, -", 6, 122, &lv_font_montserrat_12, 0x7D8590);

    mk_label(s_scr, "x,y", 6, 140, &lv_font_montserrat_12, 0x7D8590);
    s_lbl_pos = mk_label(s_scr, "-,-", 34, 136, &lv_font_montserrat_20, 0x3FB950);

    /* ---- 触摸画板 ---- */
    s_pad = lv_obj_create(s_scr);
    lv_obj_set_pos(s_pad, PAD_X, PAD_Y);
    lv_obj_set_size(s_pad, PAD_W, PAD_H);
    lv_obj_set_style_bg_color(s_pad, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_border_color(s_pad, lv_color_hex(0x30363D), 0);
    lv_obj_set_style_border_width(s_pad, 1, 0);
    lv_obj_set_style_radius(s_pad, 4, 0);
    lv_obj_set_style_pad_all(s_pad, 0, 0);
    lv_obj_remove_flag(s_pad, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_pad, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_pad, pad_event_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_pad, pad_event_cb, LV_EVENT_PRESSING, NULL);

    /* 画板四角标记，便于看坐标是否镜像 */
    mk_label(s_pad, "TL", 4, 2,    &lv_font_montserrat_12, 0xB0B0B0);
    mk_label(s_pad, "TR", PAD_W - 24, 2, &lv_font_montserrat_12, 0xB0B0B0);
    mk_label(s_pad, "BL", 4, PAD_H - 18, &lv_font_montserrat_12, 0xB0B0B0);
    mk_label(s_pad, "BR", PAD_W - 24, PAD_H - 18, &lv_font_montserrat_12, 0xB0B0B0);

    s_dot = lv_obj_create(s_pad);
    lv_obj_set_size(s_dot, 16, 16);
    lv_obj_set_pos(s_dot, PAD_W / 2 - 8, PAD_H / 2 - 8);
    lv_obj_set_style_radius(s_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_dot, lv_color_hex(0x1F6FEB), 0);
    lv_obj_set_style_border_width(s_dot, 0, 0);
    lv_obj_remove_flag(s_dot, LV_OBJ_FLAG_SCROLLABLE);
    /* 关键：lv_obj_create 出来的对象默认带 CLICKABLE，圆点会吃掉落在它身上的按压，
     * 表现为"手指正好按在圆点上时蓝点不动"。这里去掉，让事件始终落到画板上。 */
    lv_obj_remove_flag(s_dot, LV_OBJ_FLAG_CLICKABLE);

    /* ---- 背光滑块 ---- */
    mk_label(s_scr, "BL", 6, 514, &lv_font_montserrat_12, 0x7D8590);
    lv_obj_t *sl = lv_slider_create(s_scr);
    lv_obj_set_pos(sl, 30, 514);
    lv_obj_set_size(sl, 132, 12);
    lv_slider_set_range(sl, 0, 100);
    lv_slider_set_value(sl, bsp_lcd_backlight_get(), LV_ANIM_OFF);
    lv_obj_add_event_cb(sl, slider_event_cb, LV_EVENT_VALUE_CHANGED, NULL);

    /* ---- demo 按钮 ---- */
    lv_obj_t *btn = lv_button_create(s_scr);
    lv_obj_set_pos(btn, 6, 570);
    lv_obj_set_size(btn, 160, 48);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x238636), 0);
    lv_obj_add_event_cb(btn, btn_demo_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *bl = lv_label_create(btn);
    lv_label_set_text(bl, "LVGL DEMO");
    lv_obj_set_style_text_font(bl, &lv_font_montserrat_16, 0);
    lv_obj_center(bl);

    lv_screen_load(s_scr);

    s_tick = lv_timer_create(tick_cb, 50, NULL);

    ESP_LOGI(TAG, "测试主页已创建");
}

void ui_test_set_touch(const char *tp_txt)
{
    if (!s_lbl_tp || !tp_txt) {
        return;
    }
    if (bsp_lcd_lvgl_lock(50)) {
        lv_label_set_text_fmt(s_lbl_tp, "TOUCH : %s", tp_txt);
        bsp_lcd_lvgl_unlock();
    }
}
