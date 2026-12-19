/*
 * aht10.h - AHT10 温湿度传感器驱动（I2C）
 * ============================================================================
 * 接线（合宙 CORE ESP32-C3 核心板）：
 *   AHT10 VCC -> 3.3V
 *   AHT10 GND -> GND
 *   AHT10 SDA -> IO04
 *   AHT10 SCL -> IO05
 * 说明：AHT10 模块一般自带上拉电阻；若使用裸芯片，请给 SDA/SCL 各加
 *       4.7k~10k 上拉到 3.3V（芯片内部弱上拉在 100kHz 下通常也勉强可用）。
 * ============================================================================
 */
#pragma once

#include <stdbool.h>
#include "esp_err.h"

/*
 * 初始化 I2C 总线与 AHT10（发送校准/初始化命令 0xE1）。
 * 可重复调用：总线只创建一次；若之前传感器未就绪，再次调用会重新发送初始化命令。
 */
esp_err_t aht10_init(void);

/*
 * 触发一次测量并读取温湿度（阻塞约 90ms，请勿在 BLE 协议栈回调里调用）。
 *   temperature - 摄氏度（-40 ~ 85）
 *   humidity    - 相对湿度百分比（0 ~ 100）
 */
esp_err_t aht10_read(float *temperature, float *humidity);
