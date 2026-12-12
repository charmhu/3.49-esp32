/**
 * @file    bsp_i2c.h
 * @brief   I²C 总线 + 扫描 + TCA9538 拨码读取
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "driver/i2c_master.h"

/** 建 I²C 总线（SCL=IO18 / SDA=IO17），并挂上触摸 0x3B 与扩展器 0x70 */
esp_err_t bsp_i2c_init(void);

i2c_master_bus_handle_t bsp_i2c_bus(void);
i2c_master_dev_handle_t bsp_touch_i2c_dev(void);

/** 扫 0x08~0x77，打印命中项；返回命中数量 */
int bsp_i2c_scan(void);

/** 读 TCA9538 输入寄存器（P0~P7） */
esp_err_t bsp_exp_read(uint8_t *raw);

/** 读并解析拨码位，打印一行摘要；返回是否读到 */
bool bsp_exp_report(void);
