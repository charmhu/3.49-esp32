/**
 * @file    main.c
 * @brief   ESP32-S3-LCD-3.49 V2.0 整板验证工程（LVGL v9）
 *
 * 架构照搬微雪 ESP-IDF/10_LVGL_V9_Test：
 *   QSPI 总线 → panel_io → axs15231b panel → 整帧 PSRAM 双缓冲 → LVGL 刷新任务
 *
 * 上电顺序（按硬件风险排序，不要随意改）：
 *   1. 打印板卡信息 + 引脚表 + 上次复位原因
 *   2. I²C 初始化 + 扫描（先确认 0x3B 在不在；0x70 是拨码，本阶段可不焊）
 *   3. 背光 PWM 初始化为 0（灭）—— 必须在屏初始化之前，否则上电白屏闪
 *   4. 屏复位 + QSPI 初始化
 *   5. 背光升到诊断亮度，跑五画面硬件自检
 *   6. LVGL 起来，建测试主页（状态 / 触摸标定 / 背光滑块 / demo 入口）
 *   7. 主循环：心跳 + 拨码变化打印
 */
#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "esp_attr.h"          /* RTC_NOINIT_ATTR */
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"

#include "bsp_i2c.h"
#include "bsp_lcd.h"
#include "bsp_touch.h"
#include "selftest.h"
#include "ui_test.h"
#include "user_config.h"

static const char *TAG = "app";

/* =====================================================================
 * 飞行记录仪：定位"花屏 2~3 秒后黑屏"
 * ---------------------------------------------------------------------
 * 黑屏有两种完全不同的原因，光看屏幕分不出来：
 *   (a) MCU 重启了（重启后 GPIO 复位，背光被 R13 下拉 → 灭）
 *   (b) MCU 活着但背光链（AP3032）保护关断
 * 所以这里把两件事都变成可读日志：
 *   · RTC 内存保存"上一次停在哪个阶段"，panic / WDT / brownout 后依然保留，
 *     重启第一行就打印 [PREV]，直接告诉你是死在哪一步；
 *   · IDLE 阶段每秒心跳一次：
 *       黑屏时串口还在跳 → MCU 健在，问题在背光/面板（查 VLED+、OV、CTRL）
 *       黑屏时串口一起停 → MCU 复位了（看下一行 [BOOT] 的 reset reason）
 * RTC_NOINIT 变量上电是随机值，所以必须 magic 校验后再信。
 * ===================================================================== */
#define STAGE_MAGIC     0x53543334u   /* 'ST34' */

typedef enum {
    STAGE_BOOT = 0,
    STAGE_I2C,
    STAGE_BL_INIT,
    STAGE_LCD_INIT,
    STAGE_SELFTEST,
    STAGE_LVGL_INIT,
    STAGE_UI,
    STAGE_IDLE,
    STAGE_MAX
} app_stage_t;

static const char *k_stage_name[STAGE_MAX] = {
    "0-上电", "1-I2C", "2-背光初始化", "3-屏初始化(QSPI)",
    "4-硬件自检", "5-LVGL初始化", "6-建测试主页", "7-主循环",
};

RTC_NOINIT_ATTR static uint32_t s_magic;
RTC_NOINIT_ATTR static uint32_t s_stage;
RTC_NOINIT_ATTR static uint32_t s_boots;

static const char *reset_reason_str(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_POWERON:  return "上电复位（正常插电）";
    case ESP_RST_EXT:      return "外部复位脚";
    case ESP_RST_SW:       return "软件重启（esp_restart）";
    case ESP_RST_PANIC:    return "★异常/panic（栈溢出、空指针、assert）";
    case ESP_RST_INT_WDT:  return "★中断看门狗（中断里卡死）";
    case ESP_RST_TASK_WDT: return "★任务看门狗（某任务卡死不喂狗）";
    case ESP_RST_WDT:      return "★其他看门狗";
    case ESP_RST_DEEPSLEEP:return "深睡唤醒";
    case ESP_RST_BROWNOUT: return "★★欠压复位 brownout（供电掉压！）";
    case ESP_RST_SDIO:     return "SDIO 复位";
    default:               return "未知";
    }
}

static app_stage_t bootlog_begin(void)
{
    esp_reset_reason_t reason = esp_reset_reason();
    app_stage_t prev = STAGE_MAX;

    if (s_magic == STAGE_MAGIC) {
        s_boots++;
        prev = (s_stage < STAGE_MAX) ? (app_stage_t)s_stage : STAGE_MAX;
        const char *prev_name = (prev < STAGE_MAX) ? k_stage_name[prev] : "未知（RTC 内容不可信）";

        ESP_LOGW(TAG, "");
        ESP_LOGW(TAG, "##############################################################");
        ESP_LOGW(TAG, "# 重启！原因 = %s", reset_reason_str(reason));
        ESP_LOGW(TAG, "# 上一次停在 = 阶段 %s", prev_name);
        ESP_LOGW(TAG, "# 累计启动次数 = %u", (unsigned)s_boots);
        if (reason == ESP_RST_BROWNOUT) {
            ESP_LOGW(TAG, "# >>> 供电掉压。换独立 5V/2A 电源、缩短 Type-C 线再试");
        } else if (reason == ESP_RST_PANIC || reason == ESP_RST_TASK_WDT) {
            ESP_LOGW(TAG, "# >>> 软件崩溃。向上找 Guru Meditation / Backtrace 那几行");
        } else if (reason == ESP_RST_POWERON || reason == ESP_RST_EXT) {
            ESP_LOGW(TAG, "# >>> 这是正常的插电/按键复位，不是故障");
        }
        ESP_LOGW(TAG, "##############################################################");
        ESP_LOGW(TAG, "");
    } else {
        s_boots = 1;
        prev    = STAGE_MAX;
        ESP_LOGI(TAG, "[BOOT] 冷启动（首次上电），reset_reason=%s", reset_reason_str(reason));
    }

    s_magic = STAGE_MAGIC;
    s_stage = STAGE_BOOT;
    return prev;
}

static void stage_set(app_stage_t st)
{
    s_stage = (uint32_t)st;
    ESP_LOGI(TAG, "──────── 阶段 %s（t=%.2f s）────────",
             k_stage_name[st], (double)esp_timer_get_time() / 1000000.0);
}

static void heartbeat(const char *note)
{
    ESP_LOGI(TAG, "[心跳] MCU 活着 t=%.1f s  背光=%u%%  QSPI失败=%u  触摸失败=%u  内部RAM=%uKB  %s",
             (double)esp_timer_get_time() / 1000000.0,
             (unsigned)bsp_lcd_backlight_get(),
             (unsigned)bsp_lcd_draw_fail_count(),
             (unsigned)bsp_touch_fail_count(),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             note ? note : "");
}

static void print_banner(void)
{
    ESP_LOGI(TAG, "");
    ESP_LOGI(TAG, "==============================================================");
    ESP_LOGI(TAG, "  %s", BSP_BOARD_NAME);
    ESP_LOGI(TAG, "  屏  : AXS15231B %dx%d  QSPI  CS=IO%d SCLK=IO%d D0..D3=IO%d/%d/%d/%d",
             BSP_LCD_H_RES, BSP_LCD_V_RES,
             BSP_PIN_LCD_CS, BSP_PIN_LCD_PCLK,
             BSP_PIN_LCD_D0, BSP_PIN_LCD_D1, BSP_PIN_LCD_D2, BSP_PIN_LCD_D3);
    ESP_LOGI(TAG, "  位序: SWAP_D0D1=%d（1→data0 落 J1.30，与微雪参照板一致；0→落 J1.29）  SWAP_D2D3=%d  %u MHz",
             BSP_LCD_SWAP_D0_D1, BSP_LCD_SWAP_D2_D3, (unsigned)(BSP_LCD_PCLK_HZ / 1000000));
    ESP_LOGI(TAG, "  复位: IO%d（R30 10k 上拉，低有效）", BSP_PIN_LCD_RST);
    ESP_LOGI(TAG, "  背光: IO%d → U3(AP3032) CTRL，LEDC %d Hz / %d bit，上限 %d%%",
             BSP_PIN_LCD_BL, BSP_BL_PWM_HZ, BSP_BL_PWM_BITS, BSP_BL_MAX_PERCENT);
    ESP_LOGI(TAG, "  I²C : SCL=IO%d SDA=IO%d  TP@0x%02X  TCA9538@0x%02X  TP_INT=IO%d",
             BSP_PIN_I2C_SCL, BSP_PIN_I2C_SDA, BSP_TP_ADDR, BSP_EXP_ADDR, BSP_PIN_TP_INT);
    ESP_LOGI(TAG, "==============================================================");
    ESP_LOGI(TAG, "");
}

static void print_sysinfo(void)
{
    esp_chip_info_t chip = {0};
    esp_chip_info(&chip);

    uint32_t flash_size = 0;
    if (esp_flash_get_size(NULL, &flash_size) != ESP_OK) {
        flash_size = 0;
    }
    size_t psram_total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    size_t int_free    = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);

    ESP_LOGI(TAG, "芯片: %s, %d core(s), rev v%d.%d",
             (chip.model == CHIP_ESP32S3) ? "ESP32-S3" : "unknown",
             chip.cores, chip.revision / 100, chip.revision % 100);
    ESP_LOGI(TAG, "Flash: %u MB   PSRAM: %u KB   内部RAM剩余: %u KB",
             (unsigned)(flash_size / (1024 * 1024)),
             (unsigned)(psram_total / 1024),
             (unsigned)(int_free / 1024));
    if (psram_total == 0) {
        ESP_LOGW(TAG, "PSRAM 没有初始化成功！本工程整帧缓冲依赖 PSRAM，请确认模组是 N16R8");
    }
}

void app_main(void)
{
    bootlog_begin();

    print_banner();
    print_sysinfo();

    /* ---------- 1. I²C：先确认从设备在不在 ---------- */
    stage_set(STAGE_I2C);
    ESP_ERROR_CHECK(bsp_i2c_init());
    int i2c_found = bsp_i2c_scan();
    bsp_exp_report();

    char i2c_txt[24];
    snprintf(i2c_txt, sizeof(i2c_txt), "%d dev%s", i2c_found, (i2c_found == 1) ? "" : "s");

    /* ---------- 2. 背光先灭，再初始化屏 ---------- */
    stage_set(STAGE_BL_INIT);
    bsp_lcd_backlight_init();

    /* ---------- 3. 屏复位 + QSPI ---------- */
    stage_set(STAGE_LCD_INIT);
    ESP_LOGI(TAG, "[STEP 3/6] 屏复位 + QSPI 初始化 ...");

    /* 先做一次只读探针（此时 QSPI 外设还没接管引脚）：
     * 能读出有效 ID = 面板在这几根线上听着；全 0x00/0xFF = 根本没听。 */
    /* 先查数据线有没有互短（R47/R48 与 R52/R70 两组 0Ω 不能同时贴），
     * 再查面板有没有在应答。两个探针都在 QSPI 外设接管引脚之前跑。 */
    bsp_lcd_pin_short_probe();

    /* ADC 三态探针实测不可用：IO9/IO10 在"悬空/上拉/下拉"三种状态下都读到 3300 mV，
     * 物理上不可能，说明这组读数本身就不可信。函数留着备查，但不再调用，
     * 免得它的结论把判断带偏（"全 3.3V = 线断了"是假的）。 */
    /* bsp_lcd_adc_probe(); */

#if BSP_LCD_PIN_MAP_TEST
    bsp_lcd_pin_map_test();
#endif

#if BSP_LCD_CONTACT_BIAS_TEST
    bsp_lcd_contact_bias_probe();
#endif

#if BSP_LCD_RST_TEST
    bsp_lcd_rst_probe();
#endif

    bsp_lcd_qspi_id_probe();

    /* 位翻转命令测试要能看见，先点背光（引脚还没交给 SPI，可以安全占用） */
    bsp_lcd_backlight_ramp(BSP_BL_MAX_PERCENT, 200);
#if BSP_LCD_BITBANG_TEST
    bsp_lcd_bitbang_cmd_test();
#endif

    esp_err_t err = bsp_lcd_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "[FATAL@STEP3] bsp_lcd_init 失败: %s —— 背光保持关闭", esp_err_to_name(err));
        for (;;) {
            vTaskDelay(pdMS_TO_TICKS(2000));
            heartbeat("屏初始化失败，停在这里");
        }
    }

    /* ---------- 4. 点灯 + 五画面自检 ---------- */
    /* 屏已经复位过一轮了：这时再扫一次 I²C，能把「上电时总线被屏拉死」
     * 和「总线本身就是坏的」区分开。 */
    bsp_lcd_hw_probe("屏复位后");
    if (i2c_found == 0) {
        int again = bsp_i2c_scan();
        if (again > 0) {
            ESP_LOGW(TAG, "[重要] 复位后 I²C 才通（%d 片）→ 上电时是屏把总线拉死的，属正常时序问题",
                     again);
        } else {
            ESP_LOGW(TAG, "[重要] 复位后 I²C 依然全灭 → 屏侧不在这条总线上：查供电 / FPC / SDA-SCL 走线");
        }
    }

    ESP_LOGI(TAG, "[STEP 4/6] 背光升到 %d%%，开始硬件自检 ...", BSP_BL_MAX_PERCENT);
    bsp_lcd_backlight_ramp(BSP_BL_MAX_PERCENT, 300);
    vTaskDelay(pdMS_TO_TICKS(200));
    bsp_lcd_hw_probe("背光点亮后");

    stage_set(STAGE_SELFTEST);
#if APP_RUN_SELFTEST
    selftest_run();
#endif

    /* ---------- 5. LVGL + 触摸 ---------- */
    stage_set(STAGE_LVGL_INIT);
    ESP_LOGI(TAG, "[STEP 5/6] LVGL 初始化 ...");
    err = bsp_lcd_lvgl_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "[FATAL@STEP5] LVGL 初始化失败: %s —— 屏仍亮，自检画面应可见", esp_err_to_name(err));
        for (;;) {
            vTaskDelay(pdMS_TO_TICKS(2000));
            heartbeat("LVGL 初始化失败");
        }
    }

    const char *tp_txt = "NO ACK";
    if (bsp_touch_init(bsp_lcd_display()) == ESP_OK) {
        tp_txt = bsp_touch_offline() ? "OFFLINE" : "OK";
    } else {
        ESP_LOGW(TAG, "[STEP 5/6] 触摸初始化失败（不影响显示，继续）");
    }

    /* ---------- 6. 测试主页 ---------- */
    stage_set(STAGE_UI);
    ESP_LOGI(TAG, "[STEP 6/6] 建测试主页 ...");
    if (bsp_lcd_lvgl_lock(-1)) {
        ui_test_create("OK 172x640", i2c_txt, tp_txt);
        bsp_lcd_lvgl_unlock();
    }

    ESP_LOGI(TAG, "");
    ESP_LOGI(TAG, "===== 已就绪 =====");
    ESP_LOGI(TAG, "  白色画板里滑动 → 蓝点跟随、上方 x,y 实时变化");
    ESP_LOGI(TAG, "  点 LVGL DEMO  → 跑微雪同款 lv_demo_widgets（复位回本页）");
    ESP_LOGI(TAG, "  拖 BL 滑块    → 背光 0~100%%（受上限 %d%% 限制）", BSP_BL_MAX_PERCENT);
    ESP_LOGI(TAG, "");

    /* ---------- 7. 主循环：心跳 + 拨码 ---------- */
    stage_set(STAGE_IDLE);
    uint8_t  last_raw = 0;
    bool     has_last = false;
    int64_t  next_hb  = esp_timer_get_time() + (int64_t)APP_HEARTBEAT_MS * 1000;
    int64_t  next_dip = esp_timer_get_time() + (int64_t)APP_DIP_MONITOR_MS * 1000;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(200));
        int64_t now = esp_timer_get_time();

#if APP_HEARTBEAT_MS > 0
        if (now >= next_hb) {
            next_hb = now + (int64_t)APP_HEARTBEAT_MS * 1000;
            heartbeat("正常运行");
        }
#endif

#if APP_DIP_MONITOR_MS > 0
        if (now >= next_dip) {
            next_dip = now + (int64_t)APP_DIP_MONITOR_MS * 1000;
            uint8_t raw = 0;
            if (bsp_exp_read(&raw) == ESP_OK) {
                if (!has_last || raw != last_raw) {
                    last_raw = raw;
                    has_last = true;
                    bsp_exp_report();
                }
            }
        }
#endif
    }
}
