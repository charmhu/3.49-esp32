/**
 * @file    bsp_lcd.h
 * @brief   AXS15231B QSPI 屏 + AP3032 背光 + LVGL v9 端口
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_lcd_panel_ops.h"
#include "lvgl.h"

/** 背光 PWM 初始化，占空比 0（灭）。必须在屏初始化之前调用。 */
void bsp_lcd_backlight_init(void);

/** 设置背光百分比 0~100（内部受 BSP_BL_MAX_PERCENT 限制） */
void bsp_lcd_backlight_set(uint8_t percent);

/** 百分比渐变，duration_ms 内从当前值过渡到 target */
void bsp_lcd_backlight_ramp(uint8_t target_percent, uint32_t duration_ms);

/** 当前背光百分比 */
uint8_t bsp_lcd_backlight_get(void);

/** 建 QSPI 总线 + panel_io + panel，并做 GPIO 复位 + init。 */
esp_err_t bsp_lcd_init(void);

/** 换 SPI 模式/时钟重建 panel_io + panel（总线保留），并重新复位+初始化。
 *  用于自检里轮询 mode 0/3 × 10/20 MHz。 */
esp_err_t bsp_lcd_rebuild(int spi_mode, uint32_t pclk_hz);

/** 发 0x28/0x29 关/开显示各两次，每次 0.5 s。屏幕跟着黑一下说明命令进得去面板。 */
void bsp_lcd_blink_probe(void);

/** 直接发一条 MIPI DCS 命令（诊断用，绕过 panel 封装）。 */
void bsp_lcd_raw_cmd(uint8_t cmd, const uint8_t *data, size_t len);

/**
 * QSPI 只读探针：用 GPIO 位翻转读面板的 RDDID/RDDST（手册 5.4.2，单线、首字节 0x03）。
 * 必须在 bsp_lcd_init() 之前调用（此时 SPI 总线还没占用那几个脚）。
 * 读回全 0x00/0xFF = 面板没在应答；读出有效字节 = 面板在听。
 */
void bsp_lcd_qspi_id_probe(void);

/**
 * 数据线互短检测：把 D0..D3 逐个驱低，看其余脚是否跟着变低。
 * 用来查 R47/R48（交叉）与 R52/R70（直连）是否同时贴在板上 ——
 * 两组都贴会让 IO11/IO12（或 IO13/IO14）并到一起，QSPI 写不进、读恒为 0xFF。
 * 同样必须在 bsp_lcd_init() 之前调用。
 */
void bsp_lcd_pin_short_probe(void);

/**
 * 引脚连通性 ADC 探针：CS/SCLK/D0..D3 各量"悬空 / 内部上拉 / 内部下拉"三态电压，
 * 与面板 IC 内部的上拉(SCL,CSX) / 下拉(DIN_SDA,DIN_SDA_DUAL) 比对，
 * 判断这几根线是不是真的接到了面板上（全 3.3V 且下拉 0V = 无外部负载 = 断开）。
 * 必须在 bsp_lcd_init() 之前调用。
 */
void bsp_lcd_adc_probe(void);

/**
 * 位翻转命令测试：绕开 ESP32 SPI 外设，用 GPIO 手工发 QSPI 命令帧，
 * 先灌 20 行纯红（0xF800），再做 0x11/0x29 + 4 次 0x28/0x29 开关显示
 * （约 170 kHz，约 10 秒）。
 * 用来区分"SPI 外设/驱动层问题"和"面板根本没收到帧"。
 * 必须在 bsp_lcd_init() 之前调用，且此时背光要已点亮。
 */
void bsp_lcd_bitbang_cmd_test(void);

/**
 * 静态电平引脚映射测试（BSP_LCD_PIN_MAP_TEST 打开时用）：
 * 把 CS/SCLK/D0..D3 全部驱低，再逐根拉高 5 秒并在串口点名，
 * 供万用表逐个量 FPC 焊盘，确认"哪根 IO 到底落在哪个 J1 焊盘上"。
 * 必须在 bsp_lcd_init() 之前调用。
 */
void bsp_lcd_pin_map_test(void);

/**
 * 弱偏置接触测试（BSP_LCD_CONTACT_BIAS_TEST 打开时用）：
 * 借面板 IC 自身的内部上拉（CSX/SCL）与内部下拉（DIN_SDA*），
 * 用 ESP32 的反向约 45k 弱偏置去分压，让万用表能直接看出
 * "这根线到底有没有接到面板"（中间电压=接上，贴轨=没接）。
 * 每根保持 20 秒。必须在 bsp_lcd_init() 之前调用。
 */
void bsp_lcd_contact_bias_probe(void);

/**
 * RSTN 连通性测试（BSP_LCD_RST_TEST 打开时用）：
 * IO15 交替驱低/驱高各 6 秒 × 2 轮，供万用表在 J1.46 上核对。
 * 规格书 46 脚明确要求复位脉冲"must be applied to properly initialize"，
 * 这根如果断了，屏会有电、有噪点，但所有 QSPI 命令都不响应。
 * 必须在 bsp_lcd_init() 之前调用。
 */
void bsp_lcd_rst_probe(void);

esp_lcd_panel_handle_t bsp_lcd_panel(void);

/** 阻塞式整宽写入，x 恒为 0..H_RES，y 必须从 0 顺序往下。 */
void bsp_lcd_draw_blocking(int x_start, int y_start, int x_end, int y_end, const void *data);

/** 累计刷屏失败/超时次数，供诊断 */
uint32_t bsp_lcd_draw_fail_count(void);

/**
 * 硬件存活探针（只读，不改电路状态）：
 *   ① 打印 SCL/SDA/RST 的实际 pad 电平 —— 判断总线是不是被拉死
 *   ② 统计 TE(IO21) 200 ms 内的边沿数 —— 面板 IC 在扫描才会输出帧同步
 * 没有 TE 边沿 = 面板没在跑（没供电 / 复位没释放 / TE 未连），与像素格式无关。
 */
void bsp_lcd_hw_probe(const char *when);

/** 建 LVGL display（整帧双缓冲，放 PSRAM）与刷新任务 */
esp_err_t bsp_lcd_lvgl_init(void);

lv_display_t *bsp_lcd_display(void);

/** LVGL 互斥量（所有 lv_* 调用前必须先 lock） */
bool bsp_lcd_lvgl_lock(int32_t timeout_ms);
void bsp_lcd_lvgl_unlock(void);
