/**
 * @file    ui_test.h
 * @brief   LVGL v9 测试主页（板卡状态 + 触摸标定 + 背光滑块 + demo 入口）
 */
#pragma once

/**
 * 创建测试主页。必须在持有 LVGL 锁的情况下调用。
 * @param lcd_txt  屏状态，如 "OK 172x640"
 * @param i2c_txt  I²C 状态，如 "0x3B / 0x70"
 * @param tp_txt   触摸状态，如 "OK" / "NO ACK"
 */
void ui_test_create(const char *lcd_txt, const char *i2c_txt, const char *tp_txt);

/** 运行期更新某一项状态（内部会自己加锁，不要在已持锁时调用） */
void ui_test_set_touch(const char *tp_txt);
