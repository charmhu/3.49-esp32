/**
 * @file    selftest.h
 * @brief   屏幕硬件自检：进 LVGL 之前先用最原始的方式把像素怼上去
 */
#pragma once

#include <stdint.h>

/** 跑完整自检流程（纯色 → 灰阶 → 棋盘格 → 四角十字 → 行扫描） */
void selftest_run(void);

/** 只填一屏纯色，供安全模式/循环使用 */
void selftest_fill_color(uint16_t rgb565);
