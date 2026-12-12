/**
 * @file    selftest.c
 * @brief   屏幕硬件自检 —— 用最原始的方式把像素怼上去，确认 QSPI / 复位 / 背光全通，再交给 LVGL。
 *
 * 为什么要在 LVGL 之前跑这一遍：
 *   ① 纯色     → 立刻暴露 QSPI 数据线顺序问题（D0~D3 接错 = 颜色错乱/竖条）
 *   ② 灰阶     → 暴露 RGB565 位序 / 字节序问题（渐变成色块或反相）
 *   ③ 棋盘格   → 1px 交替，是**最灵敏的位序探针**：只要某根数据线错位，
 *                棋盘会立刻变成条纹、色块或半屏错位，比纯色好判断得多
 *   ④ 四角十字 → 暴露镜像 / 原点偏移（座子上下接点贴反时很常见）
 *   ⑤ 行扫描   → 暴露行地址错位、局部不刷新、撕裂
 *
 * ⚠ 所有绘制都遵守 QSPI 硬约束：整宽 + 从 y=0 顺序往下一段接一段写。
 *   原因见 bsp_lcd.c 文件头（驱动在 QSPI 下不发 RASET）。
 */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "bsp_lcd.h"
#include "selftest.h"
#include "user_config.h"

static const char *TAG = "selftest";

#define ST_BAND_H   16
#define ST_BUF_PX   (BSP_LCD_H_RES * ST_BAND_H)

/* LVGL 原生 RGB565（小端） */
#define C_BLACK     0x0000
#define C_RED       0xF800
#define C_GREEN     0x07E0
#define C_BLUE      0x001F
#define C_WHITE     0xFFFF
#define C_DARKBLUE  0x0010

static uint16_t *s_buf = NULL;

/** LVGL 的 RGB565 → 屏端字节序（与 bsp_lcd.c 的 lv_draw_sw_rgb565_swap 一致） */
static inline uint16_t to_panel(uint16_t c)
{
#if BSP_LCD_RGB565_SWAP
    return (uint16_t)((c >> 8) | (c << 8));
#else
    return c;
#endif
}

/** 整屏纯色：40 段 x 16 行，从 y=0 顺序发 */
static void st_fill(uint16_t color)
{
    if (!s_buf) {
        return;
    }
    uint16_t px = to_panel(color);
    for (int i = 0; i < ST_BUF_PX; i++) {
        s_buf[i] = px;
    }
    for (int y = 0; y < BSP_LCD_V_RES; y += ST_BAND_H) {
        bsp_lcd_draw_blocking(0, y, BSP_LCD_H_RES, y + ST_BAND_H, s_buf);
    }
}

/** 16 级灰阶竖条：每一级覆盖 172/16 列 */
static void st_gray_ramp(void)
{
    if (!s_buf) {
        return;
    }
    for (int x = 0; x < BSP_LCD_H_RES; x++) {
        int bar = x * 16 / BSP_LCD_H_RES;      /* 0..15 */
        uint8_t g = (uint8_t)(bar * 17);       /* 0,17,...,255 */
        uint16_t c = (uint16_t)(((g >> 3) << 11) | ((g >> 2) << 5) | (g >> 3));
        uint16_t row_px = to_panel(c);
        for (int r = 0; r < ST_BAND_H; r++) {
            s_buf[r * BSP_LCD_H_RES + x] = row_px;
        }
    }
    for (int y = 0; y < BSP_LCD_V_RES; y += ST_BAND_H) {
        bsp_lcd_draw_blocking(0, y, BSP_LCD_H_RES, y + ST_BAND_H, s_buf);
    }
}

/** 1px 棋盘格：位序探针。正常应是细密均匀的黑白格；
 *  出现竖条纹 / 大色块 / 半屏偏移 → 数据线位序或某根线虚焊。 */
static void st_checker(void)
{
    if (!s_buf) {
        return;
    }
    uint16_t w = to_panel(C_WHITE);
    uint16_t k = to_panel(C_BLACK);
    for (int y0 = 0; y0 < BSP_LCD_V_RES; y0 += ST_BAND_H) {
        for (int r = 0; r < ST_BAND_H; r++) {
            int y = y0 + r;
            for (int x = 0; x < BSP_LCD_H_RES; x++) {
                s_buf[r * BSP_LCD_H_RES + x] = ((x ^ y) & 1) ? w : k;
            }
        }
        bsp_lcd_draw_blocking(0, y0, BSP_LCD_H_RES, y0 + ST_BAND_H, s_buf);
    }
}

/** 四角 + 中心十字 */
static uint16_t corner_px(int x, int y)
{
    const int S  = 24;
    const int cx = BSP_LCD_H_RES / 2;
    const int cy = BSP_LCD_V_RES / 2;

    bool white = false;
    if ((x < S || x >= BSP_LCD_H_RES - S) && (y < S || y >= BSP_LCD_V_RES - S)) {
        white = true;
    }
    if (x >= cx - 2 && x < cx + 2 && y >= cy - 30 && y < cy + 30) {
        white = true;
    }
    if (x >= cx - 30 && x < cx + 30 && y >= cy - 2 && y < cy + 2) {
        white = true;
    }
    return white ? C_WHITE : C_DARKBLUE;
}

static void st_corners(void)
{
    if (!s_buf) {
        return;
    }
    for (int y0 = 0; y0 < BSP_LCD_V_RES; y0 += ST_BAND_H) {
        for (int r = 0; r < ST_BAND_H; r++) {
            for (int x = 0; x < BSP_LCD_H_RES; x++) {
                s_buf[r * BSP_LCD_H_RES + x] = to_panel(corner_px(x, y0 + r));
            }
        }
        bsp_lcd_draw_blocking(0, y0, BSP_LCD_H_RES, y0 + ST_BAND_H, s_buf);
    }
}

/** 逐行扫描：黑底上 8 行白条从 y=0 连续画下去，验证行地址严格顺序 */
static void st_scan(void)
{
    if (!s_buf) {
        return;
    }
    st_fill(C_BLACK);

    const int band = 8;
    uint16_t white = to_panel(C_WHITE);
    for (int i = 0; i < BSP_LCD_H_RES * band; i++) {
        s_buf[i] = white;
    }
    for (int y = 0; y < BSP_LCD_V_RES; y += band) {
        bsp_lcd_draw_blocking(0, y, BSP_LCD_H_RES, y + band, s_buf);
        vTaskDelay(pdMS_TO_TICKS(6));
    }
}

void selftest_run(void)
{
    if (!s_buf) {
        s_buf = heap_caps_malloc(ST_BUF_PX * sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    }
    if (!s_buf) {
        ESP_LOGE(TAG, "自检缓冲申请失败（%u B），跳过自检", (unsigned)(ST_BUF_PX * 2));
        return;
    }

    ESP_LOGI(TAG, "==== 屏幕自检开始 ====");


    /* =================================================================
     * 模式/时钟轮询（只在还没点屏成功时开）
     * -----------------------------------------------------------------
     * 屏完全不闪 = 命令没进面板。此时最大的可能是 SPI 时钟模式不对
     * （mode 3 采到的是半个比特移位后的数据，命令全被解错）。
     * 四种组合依次试，每种都发 0x28/0x29 两次，哪种组合屏幕会黑一下就是它。
     * ================================================================= */
#if BSP_LCD_MODE_SWEEP
    {
        const struct {
            int      mode;
            uint32_t hz;
        } combos[] = {
            {3, 20 * 1000 * 1000},
            {0, 20 * 1000 * 1000},
            {3, 10 * 1000 * 1000},
            {0, 10 * 1000 * 1000},
        };
        for (int i = 0; i < (int)(sizeof(combos) / sizeof(combos[0])); i++) {
            ESP_LOGW(TAG, "==== 组合 %d/4：mode=%d  %u MHz —— 接下来看屏幕会不会黑一下 ====",
                     i + 1, combos[i].mode, (unsigned)(combos[i].hz / 1000000));
            if (bsp_lcd_rebuild(combos[i].mode, combos[i].hz) != ESP_OK) {
                ESP_LOGE(TAG, "组合 %d 重建失败，跳过", i + 1);
                continue;
            }
            vTaskDelay(pdMS_TO_TICKS(600));
            bsp_lcd_blink_probe();
        }
        ESP_LOGI(TAG, "轮询结束，恢复默认 mode=%d %u MHz",
                 BSP_LCD_SPI_MODE, (unsigned)(BSP_LCD_PCLK_HZ / 1000000));
        bsp_lcd_rebuild(BSP_LCD_SPI_MODE, BSP_LCD_PCLK_HZ);
        vTaskDelay(pdMS_TO_TICKS(300));
    }
#endif

    /* =================================================================
     * 命令存活测试：每组 mode/时钟轮询结束后再跑一次，作为最终对照
     * -----------------------------------------------------------------
     * A：0x28 关显示 / 0x29 开显示，各 0.6 s，重复 4 次
     * B：0x23 ALLPON / 0x22，各 0.7 s，重复 4 次（应整屏变白）
     * 两个都看不到 = 面板没收到任何 QSPI 帧（IM[3:0]、CS、SCLK、D0 之一不通）。
     * ================================================================= */
    ESP_LOGW(TAG, "★★ 命令测试 A：花屏应整体灭/亮 4 次（0x28 关 / 0x29 开，各 0.6 s）");
    for (int i = 0; i < 4; i++) {
        bsp_lcd_raw_cmd(0x28, NULL, 0);            /* DISPOFF */
        vTaskDelay(pdMS_TO_TICKS(600));
        bsp_lcd_raw_cmd(0x29, NULL, 0);            /* DISPON */
        vTaskDelay(pdMS_TO_TICKS(600));
    }

    ESP_LOGW(TAG, "★★ 命令测试 B：整屏应闪白 4 次（0x23 ALLPON / 0x22，各 0.7 s）");
    for (int i = 0; i < 4; i++) {
        bsp_lcd_raw_cmd(0x23, NULL, 0);            /* ALLPON 全亮 */
        vTaskDelay(pdMS_TO_TICKS(700));
        bsp_lcd_raw_cmd(0x22, NULL, 0);            /* ALLPOFF */
        vTaskDelay(pdMS_TO_TICKS(700));
    }
    ESP_LOGI(TAG, "命令存活测试结束");

    /* =================================================================
     * 命令通路探针（此时背光已点亮，肉眼可见）
     * -----------------------------------------------------------------
     * 关显示 0.5 s → 开显示 0.5 s，重复两次：
     *   屏幕跟着黑一下再亮  → 面板收得到命令，花屏原因在像素格式/位序
     *   全程只有花屏、没有黑一下 → 命令根本没进面板（查 IM、CS、SCLK、RST）
     * 组件里 disp_on_off 的语义是反的：true=0x28 关，false=0x29 开。
     * ================================================================= */
    ESP_LOGI(TAG, "命令通路探针：屏幕应黑→亮两次（黑 1.0 s / 亮 0.8 s）");
    bsp_lcd_blink_probe();

    /* 全白测试放到自检最末尾（见下），这里直接进纯色画面。 */

    /* ① 纯色（背光此时已开） */
    const struct {
        uint16_t color;
        const char *name;
    } colors[] = {
        {C_RED,   "红"},
        {C_GREEN, "绿"},
        {C_BLUE,  "蓝"},
        {C_WHITE, "白"},
        {C_BLACK, "黑"},
    };
    for (int i = 0; i < (int)(sizeof(colors) / sizeof(colors[0])); i++) {
        /* 前三种颜色各停 6 秒：花屏的形态（纯色错乱 / 斜条纹 / 细碎噪点）
         * 是判断「像素有没有真的写进 GRAM」的关键，需要留够拍照时间。 */
        uint32_t hold = (i < 3) ? 6000 : 1500;
        ESP_LOGI(TAG, "① 纯色：%s  ← 整屏应只剩这一种颜色（%u s，可拍照）",
                 colors[i].name, (unsigned)(hold / 1000));
        st_fill(colors[i].color);
        vTaskDelay(pdMS_TO_TICKS(hold));
    }

    /* ② 灰阶 */
    ESP_LOGI(TAG, "② 16 级灰阶（应看到由黑到白平滑过渡的 16 条竖条）");
    st_gray_ramp();
    vTaskDelay(pdMS_TO_TICKS(1000));

    /* ③ 棋盘格 */
    ESP_LOGI(TAG, "③ 1px 棋盘格（应细密均匀；出现条纹/大色块/半屏偏移 = 位序或虚焊）4 s");
    st_checker();
    vTaskDelay(pdMS_TO_TICKS(4000));

    /* ④ 四角 + 中心定位 */
    ESP_LOGI(TAG, "④ 四角定位（白块应正好在四个角内沿，中心有十字）4 s");
    st_corners();
    vTaskDelay(pdMS_TO_TICKS(4000));

    /* ⑤ 行扫描 */
    ESP_LOGI(TAG, "⑤ 逐行扫描（白条从上到下匀速扫过，无跳行/重影）");
    st_scan();
    vTaskDelay(pdMS_TO_TICKS(300));

    /* ⑥ 全白测试（绕过 GRAM，放在最后：它会覆盖显示内容，不影响前面的判读）
     * 0x23 ALLPON 由面板内部把每个像素点亮。会变白 = 显示开着、命令正常，
     * 问题只在像素写入这一段；不变白 = 面板根本没进入显示状态。 */
    ESP_LOGW(TAG, "⑥ 全白测试（ALLPON）：整屏应变白（1.5 s）—— 这条绕过 GRAM");
    bsp_lcd_raw_cmd(0x23, NULL, 0);
    vTaskDelay(pdMS_TO_TICKS(1500));
    bsp_lcd_raw_cmd(0x22, NULL, 0);                 /* 复位成全黑 */
    vTaskDelay(pdMS_TO_TICKS(300));

    ESP_LOGI(TAG, "==== 自检结束，交棒 LVGL ====");
    ESP_LOGI(TAG, "判定参考：");
    ESP_LOGI(TAG, "  · 某个组合会黑一下            → 把 BSP_LCD_SPI_MODE / BSP_LCD_PCLK_HZ 改成那一组，并把 BSP_LCD_MODE_SWEEP 置 0");
    ESP_LOGI(TAG, "  · 四个组合全都不闪 / 一直花屏 → 首要怀疑 D0/D1 位序（不是 IM 也不是虚焊）");
    ESP_LOGI(TAG, "                                这颗面板的命令通道在 FPC 第 30 脚（规格书标 29 脚，与实物不符）：");
    ESP_LOGI(TAG, "                                贴 R47+R48 → SWAP_D0_D1=1（data0→IO12→J1.30）← 出厂默认组");
    ESP_LOGI(TAG, "                                贴 R52+R70 → SWAP_D0_D1=0");
    ESP_LOGI(TAG, "  · 颜色不对 / 红蓝互换        → 改 BSP_LCD_RGB565_SWAP（0/1 各试一次）");
    ESP_LOGI(TAG, "  · 棋盘变条纹 / 半屏错位       → D2/D3 位序或某根数据线虚焊（R71/R72）");
    ESP_LOGI(TAG, "  · 只有部分行显示 / 重影       → 查 LCD_RST(IO15)，或把 QSPI 时钟降到 10MHz");
    ESP_LOGI(TAG, "  · 全黑但有背光               → 若⑥全白也不亮，说明面板没进显示状态（查 0x11/0x29）");
    ESP_LOGI(TAG, "  · ⑥全白会亮但纯色全黑        → 显示正常，像素写不进 GRAM（查 RASET 行窗口 / QSPI 色彩格式）");
    ESP_LOGI(TAG, "  · 连背光都不亮               → 查 +5V、U3(AP3032)、IO8 PWM 波形");

    heap_caps_free(s_buf);
    s_buf = NULL;
}

void selftest_fill_color(uint16_t rgb565)
{
    if (!s_buf) {
        s_buf = heap_caps_malloc(ST_BUF_PX * sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        if (!s_buf) {
            ESP_LOGE(TAG, "纯色缓冲申请失败（%u B）", (unsigned)(ST_BUF_PX * 2));
            return;
        }
    }
    st_fill(rgb565);
}
