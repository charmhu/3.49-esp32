/**
 * @file    bsp_i2c.c
 * @brief   I²C 总线 + 扫描 + TCA9538 拨码读取
 *
 * 与微雪例程的差异：
 *   微雪板两条 I²C（port0: 48/47 给 TCA9554，port1: 18/17 给触摸）。
 *   本板只有一条（18/17），触摸 0x3B 与 TCA9538 0x70 挂在一起。
 *   本板扩展器是 TCA9538 而不是 TCA9554 —— 两者寄存器映射相同
 *   （0x00 输入 / 0x01 输出 / 0x02 极性 / 0x03 方向），所以直接读写寄存器，
 *   不引入 esp_io_expander_tca9554 组件，省掉组件层的型号校验风险。
 */
#include <string.h>
#include "esp_check.h"
#include "esp_log.h"
#include "bsp_i2c.h"
#include "user_config.h"

static const char *TAG = "bsp_i2c";

static i2c_master_bus_handle_t s_bus       = NULL;
static i2c_master_dev_handle_t s_touch_dev = NULL;
static i2c_master_dev_handle_t s_exp_dev   = NULL;

#define EXP_REG_INPUT   0x00
#define EXP_REG_CONFIG  0x03

esp_err_t bsp_i2c_init(void)
{
    i2c_master_bus_config_t bus_cfg = {
        .clk_source        = I2C_CLK_SRC_DEFAULT,
        .i2c_port          = BSP_I2C_PORT,
        .scl_io_num        = BSP_PIN_I2C_SCL,
        .sda_io_num        = BSP_PIN_I2C_SDA,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,   /* 板上有 R19/R20 2.2k，内部上拉只是兜底 */
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus_cfg, &s_bus), TAG, "i2c bus init failed");

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = BSP_TP_ADDR,
        .scl_speed_hz    = BSP_I2C_HZ,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_bus, &dev_cfg, &s_touch_dev), TAG, "add touch dev failed");

    dev_cfg.device_address = BSP_EXP_ADDR;
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_bus, &dev_cfg, &s_exp_dev), TAG, "add expander dev failed");

    /* TCA9538 上电默认方向 = 0xFF（全输入），这里再写一次保证状态确定。
     * 写失败不致命：说明扩展器还没焊，后面的 report 会报出来。 */
    uint8_t buf[2] = { EXP_REG_CONFIG, 0xFF };
    esp_err_t err = i2c_master_transmit(s_exp_dev, buf, sizeof(buf), 50);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "TCA9538 方向寄存器写失败(%s)，可能未贴片或总线异常", esp_err_to_name(err));
    }

    return ESP_OK;
}

i2c_master_bus_handle_t bsp_i2c_bus(void)
{
    return s_bus;
}

i2c_master_dev_handle_t bsp_touch_i2c_dev(void)
{
    return s_touch_dev;
}

int bsp_i2c_scan(void)
{
    if (!s_bus) {
        return 0;
    }
    ESP_LOGI(TAG, "I²C 扫描 (SCL=IO%d SDA=IO%d %dkHz)：",
             BSP_PIN_I2C_SCL, BSP_PIN_I2C_SDA, BSP_I2C_HZ / 1000);

    int found = 0;
    for (uint8_t addr = 0x08; addr < 0x78; addr++) {
        if (i2c_master_probe(s_bus, addr, 20) == ESP_OK) {
            const char *name = "?";
            if (addr == BSP_TP_ADDR) {
                name = "AXS15231B 触摸";
            } else if (addr == BSP_EXP_ADDR) {
                name = "TCA9538 扩展器/拨码";
            }
            ESP_LOGI(TAG, "  0x%02X  %s", addr, name);
            found++;
        }
    }
    if (found == 0) {
        ESP_LOGW(TAG, "  总线上一片都没应答 → 查 3V3、R19/R20 2.2k 上拉、SDA/SCL 是否焊反");
    } else if (found < 2) {
        ESP_LOGW(TAG, "  只找到 %d 片：屏部分至少应有 0x3B（0x70 是拨码，本阶段可不焊）", found);
    }
    return found;
}

static esp_err_t exp_read_reg(uint8_t reg, uint8_t *val)
{
    if (!s_exp_dev) {
        return ESP_ERR_INVALID_STATE;
    }
    return i2c_master_transmit_receive(s_exp_dev, &reg, 1, val, 1, 50);
}

esp_err_t bsp_exp_read(uint8_t *raw)
{
    if (!raw) {
        return ESP_ERR_INVALID_ARG;
    }
    return exp_read_reg(EXP_REG_INPUT, raw);
}

bool bsp_exp_report(void)
{
    uint8_t raw = 0;
    esp_err_t err = bsp_exp_read(&raw);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "[EXP] 读 TCA9538(0x70) 失败：%s（未贴片/地址不对/总线异常）", esp_err_to_name(err));
        return false;
    }

    uint8_t addr_bits = raw & 0x1F;      /* P0~P4 = DIP1~5，ON=0 */
    uint8_t p5        = (raw >> 5) & 1;  /* 硬接地，应恒为 0 */
    uint8_t baud      = (raw >> 6) & 1;  /* DIP7 */
    uint8_t factory   = (raw >> 7) & 1;  /* DIP8 */

    char bits[9];
    for (int i = 0; i < 8; i++) {
        bits[i] = ((raw >> (7 - i)) & 1) ? '1' : '0';
    }
    bits[8] = '\0';

    ESP_LOGI(TAG, "[EXP] raw=0b%s  ADDR(DIP1~5)=%u  波特率(DIP7/P6)=%u  出厂(DIP8/P7)=%u  P5=%u",
             bits, (unsigned)addr_bits, (unsigned)baud, (unsigned)factory, (unsigned)p5);

    if (p5 != 0) {
        ESP_LOGW(TAG, "[EXP] P5 读到 1，但本板 P5 直接接地 → U13 可能没供电或 I²C 时序异常");
    }
    return true;
}
