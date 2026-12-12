/**
 * @file    bsp_lcd.c
 * @brief   AXS15231B 172x640 QSPI 屏 + AP3032 背光 + LVGL v9 端口
 *
 * 与微雪 10_LVGL_V9_Test 的对应关系：
 *   · QSPI 总线 / panel_io / panel 配置：完全照搬（命令 32bit、参数 8bit、mode 3、quad_mode）
 *   · 刷新方式：同样整帧渲染 + 64 行一段顺序发（原因见下）
 *   · 复位：微雪走 TCA9554 P5，本板改 GPIO15 直连
 *   · 背光：微雪是「扩展器使能 + IO42 PWM」两段，本板只有 IO8 一路 PWM
 *   · 初始化命令：与微雪完全一致的两条（0x11 退出睡眠 / 0x29 开显示）
 *
 * ⚠ 不要"优化"成局部刷新：
 *   esp_lcd_axs15231b 在 QSPI 下只发 CASET、不发 RASET，行地址靠面板内部指针
 *   顺序推进。所以只能整宽（0..172）、从 y=0 连续往下写。
 *   LVGL 因此必须 LV_DISPLAY_RENDER_MODE_FULL。
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_io_spi.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_axs15231b.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "lvgl.h"

#include "bsp_lcd.h"
#include "user_config.h"

static const char *TAG = "bsp_lcd";

static esp_lcd_panel_handle_t s_panel     = NULL;
static esp_lcd_panel_io_handle_t s_io     = NULL;
static SemaphoreHandle_t      s_flush_sem = NULL;
static lv_display_t          *s_disp      = NULL;
static SemaphoreHandle_t      s_lvgl_mux  = NULL;
static uint8_t               *s_dma_buf   = NULL;
static uint8_t                s_bl_percent = 0;
static uint32_t               s_draw_fail_cnt = 0;

#define BSP_LCD_CHUNKS (BSP_LCD_V_RES / BSP_LCD_DMA_CHUNK_LINES)
#if (BSP_LCD_V_RES % BSP_LCD_DMA_CHUNK_LINES) != 0
#error "BSP_LCD_DMA_CHUNK_LINES 必须能整除 BSP_LCD_V_RES"
#endif

/* =====================================================================
 * 背光
 * ===================================================================== */
void bsp_lcd_backlight_init(void)
{
    ledc_timer_config_t timer_cfg = {
        .speed_mode      = LEDC_LOW_SPEED_MODE,
        .duty_resolution = BSP_BL_PWM_RES,
        .timer_num       = BSP_BL_LEDC_TIMER,
        .freq_hz         = BSP_BL_PWM_HZ,
        .clk_cfg         = LEDC_AUTO_CLK,
    };
    ESP_ERROR_CHECK(ledc_timer_config(&timer_cfg));

    ledc_channel_config_t ch_cfg = {
        .gpio_num   = BSP_PIN_LCD_BL,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel    = BSP_BL_LEDC_CH,
        .intr_type  = LEDC_INTR_DISABLE,
        .timer_sel  = BSP_BL_LEDC_TIMER,
        .duty       = 0,            /* 关键：上电背光必须是灭的 */
        .hpoint     = 0,
    };
    ESP_ERROR_CHECK(ledc_channel_config(&ch_cfg));

    s_bl_percent = 0;
    ESP_LOGI(TAG, "背光 PWM：IO%d  %d Hz / %d bit，初始 0%%（灭）",
             BSP_PIN_LCD_BL, BSP_BL_PWM_HZ, BSP_BL_PWM_BITS);
}

void bsp_lcd_backlight_set(uint8_t percent)
{
    if (percent > 100) {
        percent = 100;
    }
    if (percent > BSP_BL_MAX_PERCENT) {
        percent = BSP_BL_MAX_PERCENT;
    }
    const uint32_t max_duty = (1u << BSP_BL_PWM_BITS) - 1u;
    uint32_t duty = (uint32_t)(((uint64_t)max_duty * percent) / 100u);

    ledc_set_duty(LEDC_LOW_SPEED_MODE, BSP_BL_LEDC_CH, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, BSP_BL_LEDC_CH);
    s_bl_percent = percent;
}

uint8_t bsp_lcd_backlight_get(void)
{
    return s_bl_percent;
}

void bsp_lcd_backlight_ramp(uint8_t target_percent, uint32_t duration_ms)
{
    if (target_percent > 100) {
        target_percent = 100;
    }
    const int steps     = 40;
    const uint32_t tick = (duration_ms / steps) + 1;

    uint8_t from = s_bl_percent;
    for (int i = 1; i <= steps; i++) {
        int v = (int)from + ((int)target_percent - (int)from) * i / steps;
        if (v < 0) {
            v = 0;
        }
        bsp_lcd_backlight_set((uint8_t)v);
        vTaskDelay(pdMS_TO_TICKS(tick));
    }
    bsp_lcd_backlight_set(target_percent);
}

/* =====================================================================
 * 复位 / 面板
 * ===================================================================== */
static void lcd_gpio_reset(void)
{
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << BSP_PIN_LCD_RST),
        /* 必须是 INPUT_OUTPUT：纯 OUTPUT 会让 IDF 关掉输入通路，
         * 之后 gpio_get_level() 恒返回 0，探针会误报"复位脚被拉死"。 */
        .mode         = GPIO_MODE_INPUT_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,   /* 板上已有 R30 10k */
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&io));

    gpio_set_level(BSP_PIN_LCD_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(BSP_PIN_LCD_RST, 0);        /* 低有效 */
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(BSP_PIN_LCD_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(120));            /* 等内部电源/振荡器稳定再发命令 */
}

/* 只保留最必要的两条，与微雪例程完全一致。
 * 注意：一旦传了 init_cmds，esp_lcd_axs15231b 会**整表替换**内置默认表
 * （源码里是 if/else），所以不要自作主张往前后加命令。
 * COLMOD(0x3A) 不用自己发：panel_init 在跑这张表之前已经按 bits_per_pixel
 * 发过 0x36/0x3A 了（16bpp → 0x3A=0x55），自己再发只会多一条覆盖警告。 */
/* =====================================================================
 * QSPI 只读探针（GPIO 位翻转，不经过 SPI 外设）
 * ---------------------------------------------------------------------
 * 手册 5.4.2：读时序只用 1 根线（SDA0 = data0）、首字节 0x03、上升沿采样。
 * 目的：在完全不依赖写通路的前提下，确认面板到底有没有在这几根线上应答。
 *   · 读回不是 0x00/0xFF 且两轮稳定 → 面板在听，问题在写帧/显示开关
 *   · 读回全 0x00 或全 0xFF       → 面板没听：IM[3:0] 选错 / 走线断 / 供电不全
 * ===================================================================== */
#define BB_DELAY_US 2

/* 位翻转时钟可以单独降速：读的时候必须慢。
 * 实测 170 kHz 下，浮空的 IO11 会把隔壁 IO10(SCLK) 的方波串进来，
 * 读回一个和时钟同步的假 pattern（1F 1F 1F...），而且 CS 拉高（面板不选通）
 * 时读数一模一样 —— 那是干扰，不是面板应答。降速 + 内部下拉之后，
 * 悬空位稳定读 0，只有面板真的把线驱高才会出 1。 */
static int s_bb_delay_us = BB_DELAY_US;

/* 手册 5.4.1：面板在 SCL 的**上升沿**采样。工程用 SPI mode 3（空闲高），
 * 所以写一位的顺序必须是：
 *   SCLK 保持高 → 摆好数据 → 拉低 → 拉高（这一沿被面板采走）
 * 早期版本是"数据→拉高→拉低"，等于在下降沿之后才建立数据，
 * 在 mode 3 下相位是反的，读回全 FF 有一半是这个原因。 */
static void bb_write_byte(int sda, uint8_t b)
{
    gpio_set_direction(sda, GPIO_MODE_INPUT_OUTPUT);
    for (int i = 7; i >= 0; i--) {
        gpio_set_level(sda, (b >> i) & 1);
        esp_rom_delay_us(s_bb_delay_us);
        gpio_set_level(BSP_PIN_LCD_PCLK, 0);
        esp_rom_delay_us(s_bb_delay_us);
        gpio_set_level(BSP_PIN_LCD_PCLK, 1);
        esp_rom_delay_us(s_bb_delay_us);
    }
}

static uint8_t bb_read_byte(int sda)
{
    uint8_t v = 0;

    /* 读的那一刻这根线归面板驱动：
     *   · 上拉绝对不能用 —— 面板不驱动的位会必然读成 1（"全 FF"是假的）；
     *   · 浮空也不行 —— 相邻 SCLK 的串扰会伪造出一个同步 pattern（也是假的）。
     * 折中：内部下拉。悬空位稳定为 0，面板驱高才读 1；
     * 面板驱低时读 0，会和"悬空"混在一起 —— 这是本测试的分辨率下限，
     * 所以判读只认"读到过 1"，不认"读到 0"。 */
    gpio_set_direction(sda, GPIO_MODE_INPUT);
    gpio_set_pull_mode(sda, GPIO_PULLDOWN_ONLY);

    for (int i = 7; i >= 0; i--) {
        gpio_set_level(BSP_PIN_LCD_PCLK, 0);
        esp_rom_delay_us(s_bb_delay_us);
        gpio_set_level(BSP_PIN_LCD_PCLK, 1);
        esp_rom_delay_us(s_bb_delay_us);
        v = (uint8_t)((v << 1) | (gpio_get_level(sda) ? 1 : 0));
    }

    gpio_set_pull_mode(sda, GPIO_PULLDOWN_ONLY);
    gpio_set_direction(sda, GPIO_MODE_INPUT_OUTPUT);
    return v;
}

void bsp_lcd_qspi_id_probe(void)
{
    /* 两个候选的 data0 脚都读一遍：PCB 上的 0Ω 选贴哪一组决定 data0 落哪只脚，
     * 读错脚同样会得到全 0xFF，所以必须两只脚都测。
     * 帧格式按手册 5.4.1 / 5.4.2：
     *   写命令帧：首字节 0x02，只走 SDA0，命令字紧跟其后
     *   读 帧  ：首字节 0x03，之后把线让给面板，主机只收 */

    gpio_config_t o = {
        .pin_bit_mask = (1ULL << BSP_PIN_LCD_CS) | (1ULL << BSP_PIN_LCD_PCLK) |
                        (1ULL << BSP_PIN_LCD_D0) | (1ULL << BSP_PIN_LCD_D1),
        .mode         = GPIO_MODE_INPUT_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&o);
    gpio_set_level(BSP_PIN_LCD_CS, 1);
    gpio_set_level(BSP_PIN_LCD_PCLK, 1);       /* mode 3：空闲高 */
    gpio_set_level(BSP_PIN_LCD_D0, 1);
    gpio_set_level(BSP_PIN_LCD_D1, 1);

    lcd_gpio_reset();          /* 自己复位一次，让面板处于已知状态 */

    /* 读首字节到底用 0x03 还是 0x0B，资料互相矛盾：
     *   · 手册 5.4.2 正文写 "CMD_RD: Only Use SDA0, First Byte=0x03"
     *   · esp_lcd_axs15231b.c 里却定义了 LCD_OPCODE_READ_CMD = 0x0B（原厂 BSP 的用法）
     * 两个都试，成本近乎为零。帧结构：opcode → 0x04(RDDID) → dummy → 面板驱动数据。
     *
     * ★ 每一组都配一个"CS 不选中"的对照组：
     *   面板只在 CS 为低时才驱动 SDA，CS 保持高时读到的就是纯本底
     *   （悬空脚 + 旁边 SCLK 窜过来的干扰），必然是 全FF 或 全00。
     *   若"选中"和"不选中"读数一样，那这条读数就是干扰，不是面板应答。 */
    static const struct {
        int         sda;
        uint8_t     op;
        int         dummy;
        bool        cs_low;
        const char *note;
    } t[] = {
        { BSP_PIN_LCD_D0, 0x03, 1, true,  "主测 手册写法"          },
        { BSP_PIN_LCD_D0, 0x03, 1, false, "对照 CS=高"             },
        { BSP_PIN_LCD_D0, 0x03, 0, true,  "主测 dummy=0"           },
        { BSP_PIN_LCD_D0, 0x03, 2, true,  "主测 dummy=2"           },
        { BSP_PIN_LCD_D0, 0x0B, 1, true,  "驱动里的 READ_CMD"      },
        { BSP_PIN_LCD_D0, 0x0B, 1, false, "对照 CS=高"             },
        { BSP_PIN_LCD_D1, 0x03, 1, true,  "另一只候选 data0 脚"    },
        { BSP_PIN_LCD_D1, 0x03, 1, false, "对照 CS=高"             },
    };

    s_bb_delay_us = 200;       /* 降到 ~1.6 kHz：让串扰有时间衰减，读数才有意义 */

    for (int i = 0; i < (int)(sizeof(t) / sizeof(t[0])); i++) {
        uint8_t buf[8] = {0};

        gpio_set_level(BSP_PIN_LCD_CS, t[i].cs_low ? 0 : 1);
        bb_write_byte(t[i].sda, t[i].op);
        bb_write_byte(t[i].sda, 0x04);                 /* RDDID */
        for (int d = 0; d < t[i].dummy; d++) {
            bb_write_byte(t[i].sda, 0x00);
        }
        for (int k = 0; k < 8; k++) {
            buf[k] = bb_read_byte(t[i].sda);
        }
        gpio_set_level(BSP_PIN_LCD_CS, 1);
        vTaskDelay(pdMS_TO_TICKS(3));

        ESP_LOGW(TAG, "[BITBANG] %-24s op=%02X SDA=IO%-2d → %02X %02X %02X %02X %02X %02X %02X %02X",
                 t[i].note, t[i].op, t[i].sda,
                 buf[0], buf[1], buf[2], buf[3], buf[4], buf[5], buf[6], buf[7]);
    }

    s_bb_delay_us = BB_DELAY_US;
}

/* =====================================================================
 * 位翻转命令测试：完全绕开 ESP32 的 SPI 外设，用 GPIO 手工打 QSPI 帧
 * ---------------------------------------------------------------------
 * 只用到 CS / SCLK / SDA0 三根线，时钟约 170 kHz。
 * 目的：把「SPI 外设配置」这个变量彻底排除。
 *   · 屏幕跟着灭/亮 → 硬件通路是好的，问题在 SPI 外设/驱动层
 *   · 依然不动       → 面板没收到帧，只剩 FPC 触点或屏模块本身
 * 必须在 spi_bus_initialize() 之前调用（引脚还没交给 SPI）。
 * ===================================================================== */
static void bb_cmd_frame(int sda, uint8_t cmd)
{
    gpio_set_level(BSP_PIN_LCD_CS, 0);
    bb_write_byte(sda, 0x02);      /* CMD_WR 首字节（手册 5.4.1：只走 SDA、首字节 0x02） */
    bb_write_byte(sda, cmd);       /* ★ DCS 命令紧跟在第 2 个字节 */
    bb_write_byte(sda, 0x00);
    bb_write_byte(sda, 0x00);
    gpio_set_level(BSP_PIN_LCD_CS, 1);
    esp_rom_delay_us(50);
}

/* 1 线像素写入，留下一个**静止可见**的结果。
 * 手册 5.4.3.1：像素数据也可以只走 SDA（首字节 0x02），所以
 *   0x02 + 0x2C(RAMWR) 之后继续往 SDA 上灌 RGB565 即可。
 * 不用 4 线是因为 0x28/0x29 只能证明"命令进去了"，灌一块纯色才能同时证明
 * 数据通路和色深。rows 别给太大：170 kHz 下每字节约 48 µs。 */
static void bb_fill_rows_1wire(int sda, uint16_t rgb565, int rows)
{
    gpio_set_level(BSP_PIN_LCD_CS, 0);
    bb_write_byte(sda, 0x02);
    bb_write_byte(sda, 0x2C);                  /* RAMWR */
    for (int i = 0; i < BSP_LCD_H_RES * rows; i++) {
        bb_write_byte(sda, (uint8_t)(rgb565 >> 8));
        bb_write_byte(sda, (uint8_t)(rgb565 & 0xFF));
    }
    gpio_set_level(BSP_PIN_LCD_CS, 1);
}

/* 一整套测试在**某一根候选 data0 线**上跑完。
 * 为什么要跑两遍：板上 D0/D1 有两组互斥的 0Ω 位
 *   R47+R48：IO11→J1.29(DIN_SDA)、IO12→J1.30(DIN_SDA_DUAL)
 *   R52+R70：IO11→J1.30、          IO12→J1.29
 * 命令阶段只走 data0，一旦贴成第二组，命令就会打到 DIN_SDA_DUAL 上，
 * 面板永远不会被选中 → 屏活着、一直花、什么都不听。
 * 光看贴片位分不出来时，就两根都打一遍，谁能让屏动就是谁。 */
static void bb_run_suite(int sda, const char *name, int round)
{
    /* 另一根候选线先让成高阻，别在旁边一直驱电平干扰 */
    gpio_set_direction(BSP_PIN_LCD_D0, GPIO_MODE_INPUT);
    gpio_set_direction(BSP_PIN_LCD_D1, GPIO_MODE_INPUT);
    gpio_set_pull_mode(BSP_PIN_LCD_D0, GPIO_FLOATING);
    gpio_set_pull_mode(BSP_PIN_LCD_D1, GPIO_FLOATING);

    gpio_set_level(BSP_PIN_LCD_PCLK, 1);       /* mode 3：空闲高 */
    gpio_set_level(BSP_PIN_LCD_CS, 1);

    bb_cmd_frame(sda, 0x11);                   /* Sleep Out */
    vTaskDelay(pdMS_TO_TICKS(150));
    bb_cmd_frame(sda, 0x29);                   /* Display On */
    vTaskDelay(pdMS_TO_TICKS(50));

    ESP_LOGW(TAG, "★★ 第 %d 轮 %s（data0=IO%d）① 灌 20 行纯红，屏顶部应出现红条",
             round, name, sda);
    bb_fill_rows_1wire(sda, 0xF800, 20);
    vTaskDelay(pdMS_TO_TICKS(2500));

    ESP_LOGW(TAG, "★★ 第 %d 轮 %s（data0=IO%d）② 整屏灭/亮 4 次", round, name, sda);
    for (int i = 0; i < 4; i++) {
        bb_cmd_frame(sda, 0x28);               /* Display Off */
        vTaskDelay(pdMS_TO_TICKS(800));
        bb_cmd_frame(sda, 0x29);               /* Display On */
        vTaskDelay(pdMS_TO_TICKS(800));
    }
}

void bsp_lcd_bitbang_cmd_test(void)
{
    gpio_config_t o = {
        .pin_bit_mask = (1ULL << BSP_PIN_LCD_CS) | (1ULL << BSP_PIN_LCD_PCLK),
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&o);

    bb_run_suite(BSP_PIN_LCD_D0, "data0=J1.29(DIN_SDA)      ", 1);
    bb_run_suite(BSP_PIN_LCD_D1, "data0=J1.30(DIN_SDA_DUAL) ", 2);

    ESP_LOGW(TAG, "★★ 位翻转测试结束（哪一轮有红条/灭亮，data0 就在那根线上）");

    /* 交还引脚：恢复成输入，后面 spi_bus_initialize() 会重新接管 */
    gpio_config_t back = {
        .pin_bit_mask = (1ULL << BSP_PIN_LCD_CS) | (1ULL << BSP_PIN_LCD_PCLK) |
                        (1ULL << BSP_PIN_LCD_D0)  | (1ULL << BSP_PIN_LCD_D1),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&back);
}

/* =====================================================================
 * 弱偏置接触测试：借面板 IC 自己的内部上/下拉当"绳子"
 * ---------------------------------------------------------------------
 * 手册焊盘表给出的内部偏置（在面板一侧，出厂就有，与本板无关）：
 *   CSX / SCL              → 内部上拉（"pull up to avoid floating"）
 *   DIN_SDA / DIN_SDA_DUAL → 内部下拉（"pull down to avoid floating"）
 * ESP32 的内部上下拉约 45k，和面板这套内部偏置同一量级，于是：
 *   · 用**相反方向**的弱偏置去拉这根脚 → 两端分压 → 万用表读到中间电压
 *   · 这根网络根本没接到面板 → 没有对方分压 → 电压被拉到底（0V 或 3.3V）
 * 也就是说：只用万用表量一个电压，就能判断"这根线到底有没有接到面板"，
 * 既不需要示波器，也不需要面板应答任何命令。
 *
 * 为什么现在需要它：R80/R75/R47 两端都通、J1.32/31/29 也跟着 IO9/10/11 变高，
 * 板级走线到连接器焊盘这一段已经排除；唯一没验过的就是
 * 「连接器触点 ↔ FPC 金手指」那一毫米。而之前只量过 4/5/47/51（都在两端），
 * 27~32 这段中段引脚从来没量过。
 *
 * 判据只认"是不是贴到轨"，不认具体数值（分压比取决于两颗内部电阻的实际阻值）。
 * ===================================================================== */
void bsp_lcd_contact_bias_probe(void)
{
    static const struct {
        int         pin;
        int         fpc;
        const char *net;
        bool        pull_down;   /* true=ESP 用下拉，false=用上拉 */
        const char *attached;    /* 接到面板时应看到的电压 */
        const char *open;        /* 没接面板时应看到的电压 */
    } t[] = {
        { BSP_PIN_LCD_CS,   32, "CSX",          true,  "约 1.0~2.4V", "≈0V"   },
        { BSP_PIN_LCD_PCLK, 31, "SCL",          true,  "约 1.0~2.4V", "≈0V"   },
        { BSP_PIN_LCD_D0,   29, "DIN_SDA",      false, "约 1.0~2.4V", "≈3.3V" },
        { BSP_PIN_LCD_D1,   30, "DIN_SDA_DUAL", false, "约 1.0~2.4V", "≈3.3V" },
    };
    const int n = (int)(sizeof(t) / sizeof(t[0]));

    uint64_t mask = 0;
    for (int i = 0; i < n; i++) {
        mask |= (1ULL << t[i].pin);
    }
    gpio_config_t hi_z = {
        .pin_bit_mask = mask,
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&hi_z);

    ESP_LOGW(TAG, "★★ 弱偏置接触测试：每根保持 20 秒，万用表量对应 J1 焊盘（黑笔接 GND）");
    ESP_LOGW(TAG, "★★ 原理：面板 IC 的 CSX/SCL 内部上拉、DIN_SDA* 内部下拉；"
                  "这里用约 45k 的反向偏置去拉，接了就是中间电压，没接就贴到轨");

    for (int i = 0; i < n; i++) {
        gpio_set_direction(t[i].pin, GPIO_MODE_INPUT);
        gpio_set_pull_mode(t[i].pin, t[i].pull_down ? GPIO_PULLDOWN_ONLY : GPIO_PULLUP_ONLY);
        vTaskDelay(pdMS_TO_TICKS(50));
        int lv = gpio_get_level(t[i].pin);

        ESP_LOGW(TAG, "★★ [%d/%d] J1.%d(%s) 用内部%s拉 → 接了:%s  没接:%s  （ESP 侧逻辑读回 %d）",
                 i + 1, n, t[i].fpc, t[i].net, t[i].pull_down ? "下" : "上",
                 t[i].attached, t[i].open, lv);
        vTaskDelay(pdMS_TO_TICKS(20000));

        gpio_set_direction(t[i].pin, GPIO_MODE_INPUT);
        gpio_set_pull_mode(t[i].pin, GPIO_FLOATING);
    }

    ESP_LOGW(TAG, "★★ 弱偏置接触测试结束（中间电压=接上了；贴到 0V/3.3V=这根没接到面板）");

    gpio_config(&hi_z);
}

/* =====================================================================
 * RSTN 判定测试（J1.46）—— 用"花屏噪点消不消失"当判据
 * ---------------------------------------------------------------------
 * 面板规格书 46 脚原文：
 *   "This signal will reset the device and must be applied to properly
 *    initialize the chip. Signal is active low. pull up to avoid floating."
 * 也就是说**复位脉冲是必须的**，不是可选的上电自清零。
 *
 * ⚠ 为什么不能靠万用表静态量 J1.46：
 *   R30(10k) 上拉在 MCU 这一侧，面板 RSTN 自己也有内部上拉
 *   （规格书原文 "pull up to avoid floating"）。所以就算 J1.46 那段断了，
 *   静态量出来照样是 3.3V —— 通和断读数一样，完全不可区分。
 *
 * ✔ 可靠的判据是看屏幕，而不是看电压：
 *   RSTN 拉低 = 面板停止扫描 → 现在满屏的 GRAM 随机噪点应当消失
 *   （本屏 Normally Black，复位时表现为变黑/变均匀）。
 *   噪点跟着消失 → 复位真的到面板了；
 *   拉低 12 秒毫无变化 → 这根没到面板，或面板根本没在看它。
 * ===================================================================== */
void bsp_lcd_rst_probe(void)
{
    gpio_config_t o = {
        .pin_bit_mask = (1ULL << BSP_PIN_LCD_RST),
        .mode         = GPIO_MODE_INPUT_OUTPUT,   /* 必须带输入，否则读回流无效 */
        .pull_up_en   = GPIO_PULLUP_DISABLE,      /* 板上已有 R30 10k */
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&o);

    ESP_LOGW(TAG, "★★ RSTN 判定测试");
    ESP_LOGW(TAG, "★★ 规格书 46 脚：RSTN 低有效、内部上拉、must be applied to properly initialize");
    ESP_LOGW(TAG, "★★ 屏幕判据不可靠（这块屏复位时不一定清屏），但【拉低窗口】里的电压判据是无歧义的：");
    ESP_LOGW(TAG, "★★   IO15 是推挽输出，压过 R30(10k) 和面板内部上拉 → 通着就必然是 0V");

    gpio_set_level(BSP_PIN_LCD_RST, 1);
    ESP_LOGW(TAG, "★★ [1/3] RSTN 释放 5 秒");
    vTaskDelay(pdMS_TO_TICKS(5000));

    gpio_set_level(BSP_PIN_LCD_RST, 0);
    ESP_LOGW(TAG, "★★ [2/3] RSTN 拉低 30 秒 —— 请现在量 J1.46：");
    ESP_LOGW(TAG, "★★       必须≈0V。若读到 3.3V → 这根从 IO15 到 J1.46 之间断了");
    ESP_LOGW(TAG, "★★       （也顺便看看屏幕：这段里花屏有没有消失，两种信息一起记）");
    vTaskDelay(pdMS_TO_TICKS(30000));

    gpio_set_level(BSP_PIN_LCD_RST, 1);
    ESP_LOGW(TAG, "★★ [3/3] RSTN 释放 5 秒");
    vTaskDelay(pdMS_TO_TICKS(5000));

    ESP_LOGW(TAG, "★★ RSTN 测试结束");
}

/* =====================================================================
 * 静态电平引脚映射测试（只用万用表，不需要示波器）
 * ---------------------------------------------------------------------
 * 前面所有探针都是"读"：读不到只能说明面板没应答，证明不了线通不通。
 * 这里换成"驱"：CS/SCLK/D0..D3 全部强推挽输出、全部拉低，然后**一根一根**
 * 拉高 5 秒，同时串口喊出"现在只有 IOx 是高"。此时拿万用表量 FPC 焊盘：
 *   只有被点名的那一根该是 3.3V，其余五个必须是 0V。
 * 能直接定死的结论：
 *   · 点名的焊盘≈0V            → 这根网络断了（0Ω 没贴 / 虚焊 / FPC 触点没接触）
 *   · 点名的那根 3.3V，别的也是 3.3V → 两根并到了一起（R47/R48 与 R52/R70 同时贴）
 *   · 点名 IO11 却是 J1.30 出 3.3V、J1.29 没有 → data0 实际落在 DIN_SDA_DUAL，
 *     BSP_LCD_SWAP_D0_D1 必须改成 1
 * 必须在 spi_bus_initialize() 之前调用。默认关闭，只在怀疑走线时打开。
 * ===================================================================== */
void bsp_lcd_pin_map_test(void)
{
    static const struct {
        int         pin;
        int         fpc;      /* 该网络在面板 FPC 上的脚号 */
        const char *net;
        const char *r;        /* 串联在这个网络上的 0Ω 位号 */
    } t[] = {
        { BSP_PIN_LCD_CS,   32, "CSX",          "R80" },
        { BSP_PIN_LCD_PCLK, 31, "SCL",          "R75" },
        { BSP_PIN_LCD_D0,   29, "DIN_SDA",      "R47" },
        { BSP_PIN_LCD_D1,   30, "DIN_SDA_DUAL", "R48" },
        { BSP_PIN_LCD_D2,   27, "QSPI_DIN2",    "R71" },
        { BSP_PIN_LCD_D3,   28, "QSPI_DIN3",    "R72" },
    };
    const int n = (int)(sizeof(t) / sizeof(t[0]));

    /* 复位脚保持释放，别让面板停在复位里 */
    gpio_set_direction(BSP_PIN_LCD_RST, GPIO_MODE_OUTPUT);
    gpio_set_level(BSP_PIN_LCD_RST, 1);

    uint64_t mask = 0;
    for (int i = 0; i < n; i++) {
        mask |= (1ULL << t[i].pin);
    }
    gpio_config_t o = {
        .pin_bit_mask = mask,
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&o);
    for (int i = 0; i < n; i++) {
        gpio_set_level(t[i].pin, 0);
    }

    ESP_LOGW(TAG, "★★ 引脚映射测试：六根线同时驱低，然后逐根拉高 5 秒");
    ESP_LOGW(TAG, "★★ 对照表 J1.32=IO9(CSX) J1.31=IO10(SCL) J1.29=IO11(D0) "
                  "J1.30=IO12(D1) J1.27=IO13(D2) J1.28=IO14(D3)");
    ESP_LOGW(TAG, "★★ 黑笔接 GND，红笔量 FPC 座焊盘（不是 ESP32 的脚）");
    ESP_LOGW(TAG, "★★ 三段判读：① 0Ω 的 U1 侧焊盘 = 0V → U1 到 0Ω 走线断；"
                  "② U1 侧 3.3V、J1 侧 0V → 这颗 0Ω 没贴/开路；"
                  "③ 两端都 3.3V 但 J1 脚 0V → J1 到 FPC 的走线或触点");

    for (int i = 0; i < n; i++) {
        gpio_set_level(t[i].pin, 1);
        ESP_LOGW(TAG, "★★ [%d/%d] 现在只有 IO%d 为高 → 只该 J1.%d(%s) 读到 3.3V，"
                      "其余五个焊盘都该是 0V", i + 1, n, t[i].pin, t[i].fpc, t[i].net);
        ESP_LOGW(TAG, "      量点优先选 %s 的两个焊盘（比 0.3mm 的 FPC 脚好戳）："
                      "两端都该 3.3V", t[i].r);
        vTaskDelay(pdMS_TO_TICKS(5000));
        gpio_set_level(t[i].pin, 0);
        vTaskDelay(pdMS_TO_TICKS(300));
    }

    /* 第二段：固定成 101010（奇偶交替），保持 25 秒。
     * 逐根点名那段只有 5 秒，跟不上手速；这一段可以慢慢量、反复量。
     *   为 1 的：J1.32(CSX) J1.29(D0) J1.27(D2)
     *   为 0 的：J1.31(SCL) J1.30(D1) J1.28(D3)
     * 相邻脚交替是最好的选择：万一两根线在 FPC 座上被锡连在一起，
     * 或者量到了隔壁脚，读数会立刻和预期相反，一眼就能看出来。 */
    for (int i = 0; i < n; i++) {
        gpio_set_level(t[i].pin, (i % 2 == 0) ? 1 : 0);
    }
    ESP_LOGW(TAG, "★★ 静态图案 A 保持 25 秒：J1.32=3.3V J1.31=0V J1.29=3.3V "
                  "J1.30=0V J1.27=3.3V J1.28=0V（可反复量，不用赶时间）");
    vTaskDelay(pdMS_TO_TICKS(25000));

    /* 再反过来保持一次，给"量到隔壁脚"的情形兜底 */
    for (int i = 0; i < n; i++) {
        gpio_set_level(t[i].pin, (i % 2 == 0) ? 0 : 1);
    }
    ESP_LOGW(TAG, "★★ 静态图案 B 保持 25 秒（全反相）：J1.32=0V J1.31=3.3V J1.29=0V "
                  "J1.30=3.3V J1.27=0V J1.28=3.3V");
    vTaskDelay(pdMS_TO_TICKS(25000));

    for (int i = 0; i < n; i++) {
        gpio_set_level(t[i].pin, 0);
    }

    ESP_LOGW(TAG, "★★ 引脚映射测试结束");

    gpio_config_t back = {
        .pin_bit_mask = mask,
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&back);
}

/* =====================================================================
 * 数据线互短检测（不依赖面板，也不用万用表）
 * ---------------------------------------------------------------------
 * 板上 D0/D1 有两组 0Ω 可选位：R47/R48（交叉：D0→J1.30、D1→J1.29）
 * 和 R52/R70（直连）。若两组都贴了，IO11 与 IO12 就被并到一起：
 *   · QSPI 四线写时两只脚互相打架，面板收到的是垃圾数据；
 *   · 位翻转读时"另一只脚正被自己驱成高"，于是永远读回 0xFF。
 * 做法：先把四根脚设成上拉输入读一次，再逐根驱低看其余脚是否跟着变低。
 * ===================================================================== */
static void bb_pin_input(int pin, gpio_pull_mode_t pull)
{
    gpio_set_direction(pin, GPIO_MODE_INPUT);
    gpio_set_pull_mode(pin, pull);
}

void bsp_lcd_pin_short_probe(void)
{
    static const int p[4] = { BSP_PIN_LCD_D0, BSP_PIN_LCD_D1, BSP_PIN_LCD_D2, BSP_PIN_LCD_D3 };

    gpio_config_t o = {
        .pin_bit_mask = (1ULL << BSP_PIN_LCD_CS) | (1ULL << BSP_PIN_LCD_PCLK),
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&o);
    gpio_set_level(BSP_PIN_LCD_CS, 1);        /* 不选通面板，总线上没人说话 */
    gpio_set_level(BSP_PIN_LCD_PCLK, 1);

    int up[4], dn[4];
    for (int i = 0; i < 4; i++) bb_pin_input(p[i], GPIO_PULLUP_ONLY);
    esp_rom_delay_us(500);
    for (int i = 0; i < 4; i++) up[i] = gpio_get_level(p[i]);

    for (int i = 0; i < 4; i++) bb_pin_input(p[i], GPIO_PULLDOWN_ONLY);
    esp_rom_delay_us(500);
    for (int i = 0; i < 4; i++) dn[i] = gpio_get_level(p[i]);

    ESP_LOGW(TAG, "[SHORT] 上拉读 IO%d=%d IO%d=%d IO%d=%d IO%d=%d（应全 1；0 = 对地短/被外部拉死）",
             p[0], up[0], p[1], up[1], p[2], up[2], p[3], up[3]);
    ESP_LOGW(TAG, "[SHORT] 下拉读 IO%d=%d IO%d=%d IO%d=%d IO%d=%d（应全 0；1 = 对 3V3 短）",
             p[0], dn[0], p[1], dn[1], p[2], dn[2], p[3], dn[3]);

    for (int a = 0; a < 4; a++) {
        for (int i = 0; i < 4; i++) {
            if (i != a) {
                bb_pin_input(p[i], GPIO_PULLUP_ONLY);
            }
        }
        gpio_set_direction(p[a], GPIO_MODE_INPUT_OUTPUT);
        gpio_set_level(p[a], 0);
        esp_rom_delay_us(500);

        char line[96];
        int off = snprintf(line, sizeof(line), "[SHORT] 驱低 IO%d →", p[a]);
        for (int i = 0; i < 4; i++) {
            if (i != a && off < (int)sizeof(line)) {
                off += snprintf(line + off, sizeof(line) - off, " IO%d=%d", p[i], gpio_get_level(p[i]));
            }
        }
        ESP_LOGW(TAG, "%s（由 1 变 0 才是真互短）", line);
    }

    for (int i = 0; i < 4; i++) bb_pin_input(p[i], GPIO_PULLUP_ONLY);
}

/* =====================================================================
 * 引脚连通性 ADC 探针
 * ---------------------------------------------------------------------
 * 面板 IC 的 SCL / CSX 焊盘是内部上拉（手册："1, pull up without control"），
 * DIN_SDA / DIN_SDA_DUAL 是内部下拉（"0, pull down without control"）。
 * 同一根脚在三种上下拉状态下各量一次电压，就能区分"接在面板上"和"悬空"：
 *   · 悬空=3.3V、上拉=3.3V、下拉≈0V  → 板上没有任何外部负载（疑似断开）
 *   · 悬空≈1.0V、上拉=3.3V           → 与面板内部下拉并联（线通）
 *   · 悬空=3.3V、下拉≈1.0V           → 与面板内部上拉并联（线通）
 * 只做定性判断，不做精度校准。
 * ===================================================================== */
#define ADC_TO_MV(raw)  ((raw) * 3300 / 4095)

void bsp_lcd_adc_probe(void)
{
    adc_oneshot_unit_handle_t u1 = NULL;
    adc_oneshot_unit_handle_t u2 = NULL;
    adc_oneshot_unit_init_cfg_t ui1 = { .unit_id = ADC_UNIT_1 };
    adc_oneshot_unit_init_cfg_t ui2 = { .unit_id = ADC_UNIT_2 };
    adc_oneshot_chan_cfg_t cc = { .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT };

    if (adc_oneshot_new_unit(&ui1, &u1) != ESP_OK) {
        u1 = NULL;
    }
    if (adc_oneshot_new_unit(&ui2, &u2) != ESP_OK) {
        u2 = NULL;
    }

    static const struct {
        int           pin;
        bool          on_adc2;
        adc_channel_t ch;
    } p[] = {
        { BSP_PIN_LCD_CS,   false, ADC_CHANNEL_8 },   /* IO9  → 面板 CSX（内部上拉） */
        { BSP_PIN_LCD_PCLK, false, ADC_CHANNEL_9 },   /* IO10 → 面板 SCL（内部上拉） */
        { BSP_PIN_LCD_D0,   true,  ADC_CHANNEL_0 },   /* IO11 → DIN_SDA（内部下拉） */
        { BSP_PIN_LCD_D1,   true,  ADC_CHANNEL_1 },   /* IO12 → DIN_SDA_DUAL（内部下拉） */
        { BSP_PIN_LCD_D2,   true,  ADC_CHANNEL_2 },   /* IO13 → QSPI_DIN2 */
        { BSP_PIN_LCD_D3,   true,  ADC_CHANNEL_3 },   /* IO14 → QSPI_DIN3 */
    };

    ESP_LOGW(TAG, "[ADC] 三态电压（悬空 / 内部上拉 / 内部下拉），单位 mV");

    for (int i = 0; i < (int)(sizeof(p) / sizeof(p[0])); i++) {
        adc_oneshot_unit_handle_t u = p[i].on_adc2 ? u2 : u1;
        const gpio_pull_mode_t pulls[3] = { GPIO_FLOATING, GPIO_PULLUP_ONLY, GPIO_PULLDOWN_ONLY };
        int mv[3] = { -1, -1, -1 };

        for (int s = 0; s < 3; s++) {
            gpio_set_direction(p[i].pin, GPIO_MODE_INPUT);
            gpio_set_pull_mode(p[i].pin, pulls[s]);
            esp_rom_delay_us(2000);
            int raw = 0;
            if (u && adc_oneshot_config_channel(u, p[i].ch, &cc) == ESP_OK &&
                adc_oneshot_read(u, p[i].ch, &raw) == ESP_OK) {
                mv[s] = ADC_TO_MV(raw);
            }
        }

        ESP_LOGW(TAG, "[ADC] IO%-2d : 悬空=%4d  上拉=%4d  下拉=%4d%s",
                 p[i].pin, mv[0], mv[1], mv[2],
                 (mv[1] > 3000 && mv[2] < 200) ? "   ← 无外部负载（疑似这根线断开）" : "");
    }

    if (u1) {
        adc_oneshot_del_unit(u1);
    }
    if (u2) {
        adc_oneshot_del_unit(u2);
    }

    gpio_config_t restore = {
        .pin_bit_mask = (1ULL << BSP_PIN_LCD_CS) | (1ULL << BSP_PIN_LCD_PCLK) |
                        (1ULL << BSP_PIN_LCD_D0) | (1ULL << BSP_PIN_LCD_D1) |
                        (1ULL << BSP_PIN_LCD_D2) | (1ULL << BSP_PIN_LCD_D3),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&restore);
}

#if BSP_LCD_USE_MIN_INIT
static const axs15231b_lcd_init_cmd_t s_lcd_init_cmds[] = {
    {0x11, (uint8_t []){0x00}, 0, 120},   /* Sleep Out */
    {0x29, (uint8_t []){0x00}, 0, 20},    /* Display On */
};
#endif

static bool lcd_trans_done_cb(esp_lcd_panel_io_handle_t panel_io,
                              esp_lcd_panel_io_event_data_t *edata,
                              void *user_ctx)
{
    BaseType_t high_task_woken = pdFALSE;
    if (s_flush_sem) {
        xSemaphoreGiveFromISR(s_flush_sem, &high_task_woken);
    }
    return high_task_woken == pdTRUE;
}

/* SPI 总线只建一次；重建面板时只换 panel_io（模式/时钟是设备级参数）。 */
static esp_err_t lcd_bus_init_once(void)
{
    if (s_flush_sem) {
        return ESP_OK;
    }
    s_flush_sem = xSemaphoreCreateBinary();
    ESP_RETURN_ON_FALSE(s_flush_sem, ESP_ERR_NO_MEM, TAG, "create flush sem failed");

    spi_bus_config_t bus_cfg = {
        .sclk_io_num  = BSP_PIN_LCD_PCLK,
        .data0_io_num = BSP_LCD_DATA0_PIN,
        .data1_io_num = BSP_LCD_DATA1_PIN,
        .data2_io_num = BSP_LCD_DATA2_PIN,
        .data3_io_num = BSP_LCD_DATA3_PIN,
        .max_transfer_sz = BSP_LCD_CHUNK_BYTES,
    };
    return spi_bus_initialize(BSP_LCD_HOST, &bus_cfg, SPI_DMA_CH_AUTO);
}

/* 按给定的 SPI 模式 / 时钟建 panel_io + panel，然后复位并初始化。
 * 单独拆出来是为了能在自检里轮询 mode 0/3 × 10/20MHz。 */
static esp_err_t lcd_panel_build(int spi_mode, uint32_t pclk_hz)
{
    esp_lcd_panel_io_handle_t panel_io = NULL;
    esp_lcd_panel_io_spi_config_t io_cfg = {
        .cs_gpio_num          = BSP_PIN_LCD_CS,
        .dc_gpio_num          = -1,                 /* QSPI 无 DC 线 */
        .spi_mode             = spi_mode,
        .pclk_hz              = pclk_hz,
        .trans_queue_depth    = 10,
        .on_color_trans_done  = lcd_trans_done_cb,
        .user_ctx             = NULL,
        .lcd_cmd_bits         = 32,                 /* QSPI 必须 32bit 命令 */
        .lcd_param_bits       = 8,
        .flags.quad_mode      = true,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)BSP_LCD_HOST, &io_cfg, &panel_io),
                        TAG, "new panel io failed");
    s_io = panel_io;

    axs15231b_vendor_config_t vendor_cfg = {
#if BSP_LCD_USE_MIN_INIT
        .init_cmds      = s_lcd_init_cmds,
        .init_cmds_size = sizeof(s_lcd_init_cmds) / sizeof(s_lcd_init_cmds[0]),
#else
        .init_cmds      = NULL,      /* NULL/0 = 用组件内置全表 */
        .init_cmds_size = 0,
#endif
        .flags.use_qspi_interface = 1,
    };

    esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = -1,                        /* 复位已手动做过 */
        .rgb_ele_order  = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = BSP_LCD_BPP,
        .vendor_config  = &vendor_cfg,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_axs15231b(panel_io, &panel_cfg, &s_panel),
                        TAG, "new panel failed");

    /* 复位放这里：此时 CS 已由 SPI 驱动拉高，SCLK 处于该模式的空闲电平 */
    lcd_gpio_reset();

    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(s_panel), TAG, "panel init failed");

    ESP_LOGI(TAG, "QSPI 屏就绪：%dx%d  CS=IO%d SCLK=IO%d D0..D3=IO%d/%d/%d/%d  mode=%d  %u MHz  swap_D0D1=%d swap_D2D3=%d",
             BSP_LCD_H_RES, BSP_LCD_V_RES,
             BSP_PIN_LCD_CS, BSP_PIN_LCD_PCLK,
             BSP_LCD_DATA0_PIN, BSP_LCD_DATA1_PIN, BSP_LCD_DATA2_PIN, BSP_LCD_DATA3_PIN,
             spi_mode, (unsigned)(pclk_hz / 1000000),
             BSP_LCD_SWAP_D0_D1, BSP_LCD_SWAP_D2_D3);
    ESP_LOGI(TAG, "面板 FPC 脚位：data0→J1.%d  data1→J1.%d  data2→J1.%d  data3→J1.%d",
             BSP_LCD_SWAP_D0_D1 ? 30 : 29, BSP_LCD_SWAP_D0_D1 ? 29 : 30,
             BSP_LCD_SWAP_D2_D3 ? 28 : 27, BSP_LCD_SWAP_D2_D3 ? 27 : 28);

    /* 命令通路探针放在 selftest 里（背光点亮之后），这里只做初始化。
     * 注意：本组件把 disp_on_off 的 on/off 语义接反了 ——
     *   esp_lcd_panel_disp_on_off(p, true)  → 发 0x28 关显示
     *   esp_lcd_panel_disp_on_off(p, false) → 发 0x29 开显示
     * 详见 esp_lcd_axs15231b.c 的 panel_axs15231b_disp_off()。 */
    return ESP_OK;
}

esp_err_t bsp_lcd_init(void)
{
    /* ⚠ 复位不能放在这里，必须等 SPI 总线建好、CS 已被驱动为高之后再释放 RSTN。
     * 否则释放瞬间 CS/SCLK/D0~D3 全是高阻，浮空噪声会被当成命令打进去，
     * 面板会进一个随机内部状态 —— 典型表现是"能显示但整屏噪点 + 面板异常发热"。 */
    ESP_RETURN_ON_ERROR(lcd_bus_init_once(), TAG, "spi bus init failed");
    return lcd_panel_build(BSP_LCD_SPI_MODE, BSP_LCD_PCLK_HZ);
}

esp_err_t bsp_lcd_rebuild(int spi_mode, uint32_t pclk_hz)
{
    /* 只拆 panel 和 panel_io，SPI 总线保留（总线级参数没变）。 */
    if (s_panel) {
        esp_lcd_panel_del(s_panel);
        s_panel = NULL;
    }
    if (s_io) {
        esp_lcd_panel_io_del(s_io);
        s_io = NULL;
    }
    return lcd_panel_build(spi_mode, pclk_hz);
}

/* 直接发一条命令（用于诊断，绕过 panel 封装）。 */
void bsp_lcd_raw_cmd(uint8_t cmd, const uint8_t *data, size_t len)
{
    if (!s_io) {
        return;
    }
    /* QSPI 下命令通道是 32 位：首字节必须是 0x02（手册 5.4.3.1 "1wire data,
     * first byte=0x02"），命令字放在次字节。直接把裸命令字丢进 tx_param 会
     * 变成 00 00 00 xx，面板把 0x00 当命令，命令全部丢失 —— 之前 ALLPON /
     * 反色 / RASET 的测试结果全部作废就是这个原因。 */
    int lcd_cmd = (int)((0x02U << 24) | ((uint32_t)cmd << 8));
    esp_err_t err = esp_lcd_panel_io_tx_param(s_io, lcd_cmd, data, len);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "发命令 0x%02X 失败：%s", cmd, esp_err_to_name(err));
    }
}

/* 关显示 1.0 s → 开显示 0.8 s，重复两次。屏幕跟着黑一下 = 命令进得去。
 * 注意极性：IDF 5.5 的 esp_lcd_panel_disp_on_off() 把参数原样传给组件，
 * 组件把它当 off 用 → true 发 0x28(关)，false 发 0x29(开)，最后一步必须是 false。 */
void bsp_lcd_blink_probe(void)
{
    for (int i = 0; i < 3; i++) {
        esp_lcd_panel_disp_on_off(s_panel, true);    /* 0x28 关 */
        vTaskDelay(pdMS_TO_TICKS(600));
        esp_lcd_panel_disp_on_off(s_panel, false);   /* 0x29 开 */
        vTaskDelay(pdMS_TO_TICKS(600));
    }
}

esp_lcd_panel_handle_t bsp_lcd_panel(void)
{
    return s_panel;
}

uint32_t bsp_lcd_draw_fail_count(void)
{
    return s_draw_fail_cnt;
}

void bsp_lcd_hw_probe(const char *when)
{
    const char *w = when ? when : "";

    /* 总线/控制脚电平。I²C 由驱动持有（开漏+内部上拉），直接读 pad 即可。
     * SCL 恒为 0 = 被从设备拉死或对地短路；SDA 恒为 0 = 数据线被钳位。
     * RST 能被读回 1 说明复位确实释放了（lcd_gpio_reset 用 INPUT_OUTPUT 模式，
     * 纯 OUTPUT 会被 IDF 关掉输入通路，读回来永远是 0）。 */
    int scl = gpio_get_level(BSP_PIN_I2C_SCL);
    int sda = gpio_get_level(BSP_PIN_I2C_SDA);
    int rst = gpio_get_level(BSP_PIN_LCD_RST);

    if (!BSP_LCD_TE_FITTED) {
        ESP_LOGI(TAG, "[HW探针/%s] SCL(IO%d)=%d SDA(IO%d)=%d RST(IO%d)=%d | TE 未贴 R82，跳过",
                 w, BSP_PIN_I2C_SCL, scl, BSP_PIN_I2C_SDA, sda, BSP_PIN_LCD_RST, rst);
        return;
    }

    /* 贴了 R82 才谈得上 TE：还得先发 0x35(TEON) 面板才会驱动这根线
     * （组件默认表里没有 0x35，最后一条是 0x22 全白）。 */
    if (s_io) {
        uint8_t teon = 0x00;                       /* 0x00 = 只在 V-blanking 输出 */
        esp_err_t terr = esp_lcd_panel_io_tx_param(s_io, 0x35, &teon, 1);
        if (terr != ESP_OK) {
            ESP_LOGW(TAG, "[HW探针] 发 0x35(TEON) 失败：%s", esp_err_to_name(terr));
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    /* 用轮询数边沿，不装 ISR，避免和触摸/其他驱动抢 gpio isr service。 */
    gpio_config_t te_cfg = {
        .pin_bit_mask = (1ULL << BSP_PIN_LCD_TE),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,   /* 悬空时读 0，不会误判成有边沿 */
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&te_cfg);
    vTaskDelay(pdMS_TO_TICKS(2));

    uint32_t edges  = 0;
    int      prev   = gpio_get_level(BSP_PIN_LCD_TE);
    int      high   = 0;
    uint32_t n      = 0;
    int64_t  t0     = esp_timer_get_time();
    while (esp_timer_get_time() - t0 < 200000) {
        int lv = gpio_get_level(BSP_PIN_LCD_TE);
        if (lv) {
            high++;
        }
        if (lv != prev) {
            edges++;
            prev = lv;
        }
        n++;
    }

    ESP_LOGI(TAG, "[HW探针/%s] SCL(IO%d)=%d SDA(IO%d)=%d RST(IO%d)=%d | TE(IO%d) 200ms 边沿=%u 高电平占比=%u%%",
             w, BSP_PIN_I2C_SCL, scl, BSP_PIN_I2C_SDA, sda, BSP_PIN_LCD_RST, rst,
             BSP_PIN_LCD_TE, (unsigned)edges,
             (unsigned)(n ? (uint64_t)high * 100u / n : 0u));

    if (edges >= 10) {
        ESP_LOGI(TAG, "[HW探针] 面板在扫描（TE 约 %.1f Hz）→ 屏已上电且复位释放，问题只在数据/格式",
                 (double)edges / 2.0 / 0.2);
    } else {
        ESP_LOGW(TAG, "[HW探针] 已发 0x35(TEON) 仍无边沿 → 屏没在扫描：查屏供电、IM[3:0] 是否 1010、RST 是否真到 J1.46");
    }
}

/* QSPI 下组件只发 CASET(列地址)，不发行地址；但手册 WMS(2CH) 写明
 * "像素起点由先前的 set_column_address 和 set_page_address 决定"。
 * 不补这一条，数据可能只落在第 0 行 —— 表现就是整屏黑。 */
static void lcd_set_row(int y_start, int y_end)
{
    if (y_start < 0) {
        y_start = 0;
    }
    if (y_end > BSP_LCD_V_RES) {
        y_end = BSP_LCD_V_RES;
    }
    if (y_end <= y_start) {
        return;
    }
    uint8_t p[4] = {
        (uint8_t)(y_start >> 8), (uint8_t)y_start,
        (uint8_t)((y_end - 1) >> 8), (uint8_t)(y_end - 1),
    };
    bsp_lcd_raw_cmd(0x2B, p, 4);   /* RASET / set_page_address */
}

void bsp_lcd_draw_blocking(int x_start, int y_start, int x_end, int y_end, const void *data)
{
    if (!s_panel || !s_flush_sem) {
        return;
    }
    xSemaphoreTake(s_flush_sem, 0);   /* 清掉上一次遗留的计数 */
    lcd_set_row(y_start, y_end);
    esp_err_t err = esp_lcd_panel_draw_bitmap(s_panel, x_start, y_start, x_end, y_end, data);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "draw_bitmap(%d,%d)-(%d,%d) 失败：%s",
                 x_start, y_start, x_end, y_end, esp_err_to_name(err));
        s_draw_fail_cnt++;
        return;
    }
    if (xSemaphoreTake(s_flush_sem, pdMS_TO_TICKS(500)) != pdTRUE) {
        ESP_LOGW(TAG, "等待刷屏完成超时（累计失败 %u 次）", (unsigned)s_draw_fail_cnt);
        s_draw_fail_cnt++;
    }
}

/* =====================================================================
 * LVGL（整帧渲染 + 分段搬运）
 * ===================================================================== */
static void lvgl_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    esp_lcd_panel_handle_t panel = (esp_lcd_panel_handle_t)lv_display_get_user_data(disp);
    (void)area;   /* FULL 模式下来的一律是整帧 */

#if BSP_LCD_RGB565_SWAP
    lv_draw_sw_rgb565_swap(px_map, (uint32_t)BSP_LCD_H_RES * BSP_LCD_V_RES);
#endif

    const uint8_t *src = px_map;
    int y = 0;

    xSemaphoreTake(s_flush_sem, 0);

    for (int i = 0; i < BSP_LCD_CHUNKS; i++) {
        memcpy(s_dma_buf, src, BSP_LCD_CHUNK_BYTES);
        lcd_set_row(y, y + BSP_LCD_DMA_CHUNK_LINES);
        esp_err_t err = esp_lcd_panel_draw_bitmap(panel, 0, y, BSP_LCD_H_RES,
                                                 y + BSP_LCD_DMA_CHUNK_LINES, s_dma_buf);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "draw chunk %d 失败：%s", i, esp_err_to_name(err));
            break;
        }
        if (xSemaphoreTake(s_flush_sem, pdMS_TO_TICKS(200)) != pdTRUE) {
            ESP_LOGW(TAG, "等待第 %d 段传输完成超时", i);
        }
        src += BSP_LCD_CHUNK_BYTES;
        y   += BSP_LCD_DMA_CHUNK_LINES;
    }

    /* 在任务上下文通知 LVGL 复用缓冲：
     * lv_display_flush_ready() 不是 ISR 安全的，而且必须等所有分段都发完。 */
    lv_display_flush_ready(disp);
}

static void lvgl_tick_cb(void *arg)
{
    (void)arg;
    lv_tick_inc(2);
}

static void lvgl_task(void *arg)
{
    (void)arg;
    uint32_t delay_ms = 5;
    for (;;) {
        if (bsp_lcd_lvgl_lock(-1)) {
            delay_ms = lv_timer_handler();
            bsp_lcd_lvgl_unlock();
        }
        if (delay_ms > 500) {
            delay_ms = 500;
        } else if (delay_ms < 5) {
            delay_ms = 5;
        }
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
    }
}

bool bsp_lcd_lvgl_lock(int32_t timeout_ms)
{
    if (!s_lvgl_mux) {
        return false;
    }
    TickType_t ticks = (timeout_ms < 0) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    return xSemaphoreTake(s_lvgl_mux, ticks) == pdTRUE;
}

void bsp_lcd_lvgl_unlock(void)
{
    if (s_lvgl_mux) {
        xSemaphoreGive(s_lvgl_mux);
    }
}

esp_err_t bsp_lcd_lvgl_init(void)
{
    ESP_RETURN_ON_FALSE(s_panel && s_flush_sem, ESP_ERR_INVALID_STATE, TAG, "call bsp_lcd_init() first");

    /* 分段搬运用的内部 DMA RAM：172 x 64 x 2 = 22016 B */
    s_dma_buf = heap_caps_malloc(BSP_LCD_CHUNK_BYTES, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    ESP_RETURN_ON_FALSE(s_dma_buf, ESP_ERR_NO_MEM, TAG,
                        "DMA 缓冲申请失败（需 %u B 内部 RAM）", (unsigned)BSP_LCD_CHUNK_BYTES);

    lv_init();

    s_disp = lv_display_create(BSP_LCD_H_RES, BSP_LCD_V_RES);
    ESP_RETURN_ON_FALSE(s_disp, ESP_ERR_NO_MEM, TAG, "lv_display_create failed");

    /* 整帧双缓冲：各 220160 B，放 PSRAM。buf2 失败时退回单缓冲，只少渲染/传输重叠。 */
    void *buf1 = heap_caps_malloc(BSP_LCD_FRAME_BYTES, MALLOC_CAP_SPIRAM);
    void *buf2 = heap_caps_malloc(BSP_LCD_FRAME_BYTES, MALLOC_CAP_SPIRAM);
    ESP_RETURN_ON_FALSE(buf1, ESP_ERR_NO_MEM, TAG,
                        "整帧缓冲申请失败（需 %u B PSRAM），先确认 PSRAM 是否正常",
                        (unsigned)BSP_LCD_FRAME_BYTES);
    if (!buf2) {
        ESP_LOGW(TAG, "第二块整帧缓冲申请失败，退回单缓冲模式");
    }

    lv_display_set_buffers(s_disp, buf1, buf2, BSP_LCD_FRAME_BYTES, LV_DISPLAY_RENDER_MODE_FULL);
    lv_display_set_flush_cb(s_disp, lvgl_flush_cb);
    lv_display_set_user_data(s_disp, s_panel);

    const esp_timer_create_args_t tick_args = {
        .callback = lvgl_tick_cb,
        .name     = "lvgl_tick",
    };
    esp_timer_handle_t tick_timer = NULL;
    ESP_RETURN_ON_ERROR(esp_timer_create(&tick_args, &tick_timer), TAG, "tick timer create failed");
    ESP_RETURN_ON_ERROR(esp_timer_start_periodic(tick_timer, 2 * 1000), TAG, "tick timer start failed");

    s_lvgl_mux = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_lvgl_mux, ESP_ERR_NO_MEM, TAG, "lvgl mutex create failed");

    /* 栈 16 KB：8 KB 跑 lv_demo_widgets 余量太小，溢出表现就是"跑几秒重启→黑屏" */
    BaseType_t ok = xTaskCreatePinnedToCore(lvgl_task, "lvgl", 16 * 1024, NULL, 2, NULL, 0);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "lvgl task create failed");

    ESP_LOGI(TAG, "LVGL v9 端口就绪：整帧 %u B x%d 缓冲，DMA 分段 %d 行 x%d",
             (unsigned)BSP_LCD_FRAME_BYTES, buf2 ? 2 : 1,
             BSP_LCD_DMA_CHUNK_LINES, BSP_LCD_CHUNKS);
    return ESP_OK;
}

lv_display_t *bsp_lcd_display(void)
{
    return s_disp;
}
