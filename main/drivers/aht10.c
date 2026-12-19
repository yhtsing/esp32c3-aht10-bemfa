/*
 * aht10.c - AHT10 温湿度传感器驱动（基于 ESP-IDF v5 新版 i2c_master 驱动）
 * ============================================================================
 * AHT10 通信流程（参考数据手册）：
 *   1. 上电后等待 >= 40ms（本驱动在初始化前延时 50ms）
 *   2. 发送初始化/校准命令：0xE1 0x08 0x00
 *   3. 触发测量命令：0xAC 0x33 0x00
 *   4. 等待 >= 80ms（本驱动等待 90ms，并轮询忙状态位）
 *   5. 读取 6 字节：
 *        byte0     : 状态字节，bit7=忙，bit3=已校准
 *        byte1..5  : 20 位湿度原始值 + 20 位温度原始值
 *   湿度% = raw_h / 2^20 * 100
 *   温度℃ = raw_t / 2^20 * 200 - 50
 * ============================================================================
 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "driver/i2c_master.h"

#include "app_config.h"
#include "aht10.h"

static const char *TAG = "aht10";

/* 命令字 */
#define AHT10_CMD_INIT          0xE1    /* 初始化/校准 */
#define AHT10_CMD_TRIGGER       0xAC    /* 触发测量 */
#define AHT10_INIT_PARAM_1      0x08
#define AHT10_INIT_PARAM_2      0x00
#define AHT10_TRIGGER_PARAM_1   0x33
#define AHT10_TRIGGER_PARAM_2   0x00

#define AHT10_STATUS_BUSY       (1 << 7)
#define AHT10_STATUS_CALIBRATED (1 << 3)

#define AHT10_I2C_TIMEOUT_MS    100
#define AHT10_INIT_WAIT_MS      50      /* 手册要求 >= 40ms */
#define AHT10_MEASURE_WAIT_MS   90      /* 手册要求 >= 80ms */

static i2c_master_bus_handle_t s_bus;   /* I2C 主机总线句柄（只创建一次） */
static i2c_master_dev_handle_t s_dev;   /* AHT10 设备句柄 */
static bool s_inited;                   /* AHT10 是否已完成初始化命令 */

/* 发送一条命令（1~3 字节） */
static esp_err_t aht10_send_cmd(const uint8_t *cmd, size_t len)
{
    return i2c_master_transmit(s_dev, cmd, len, AHT10_I2C_TIMEOUT_MS);
}

/* 创建 I2C 总线并把 AHT10 挂到总线上（只执行一次） */
static esp_err_t aht10_bus_create(void)
{
    if (s_bus != NULL) {
        return ESP_OK;
    }

    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = AHT10_I2C_SDA_GPIO,
        .scl_io_num = AHT10_I2C_SCL_GPIO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .intr_priority = 0,
        .flags.enable_internal_pullup = true,   /* 内部弱上拉兜底，外部上拉更可靠 */
    };
    esp_err_t err = i2c_new_master_bus(&bus_cfg, &s_bus);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2c_new_master_bus failed: %s", esp_err_to_name(err));
        return err;
    }

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = AHT10_I2C_ADDR,
        .scl_speed_hz = AHT10_I2C_SPEED_HZ,
    };
    err = i2c_master_bus_add_device(s_bus, &dev_cfg, &s_dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2c_master_bus_add_device failed: %s", esp_err_to_name(err));
        i2c_del_master_bus(s_bus);
        s_bus = NULL;
        return err;
    }

    ESP_LOGI(TAG, "I2C bus ready: SDA=IO%d SCL=IO%d addr=0x%02X",
             AHT10_I2C_SDA_GPIO, AHT10_I2C_SCL_GPIO, AHT10_I2C_ADDR);
    return ESP_OK;
}

esp_err_t aht10_init(void)
{
    esp_err_t err = aht10_bus_create();
    if (err != ESP_OK) {
        return err;
    }

    /* 探测设备是否存在（地址无应答会返回错误） */
    err = i2c_master_probe(s_bus, AHT10_I2C_ADDR, AHT10_I2C_TIMEOUT_MS);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "AHT10 not found at 0x%02X (SDA=IO%d, SCL=IO%d): %s",
                 AHT10_I2C_ADDR, AHT10_I2C_SDA_GPIO, AHT10_I2C_SCL_GPIO,
                 esp_err_to_name(err));
        s_inited = false;
        return err;
    }

    const uint8_t cmd_init[3] = { AHT10_CMD_INIT, AHT10_INIT_PARAM_1, AHT10_INIT_PARAM_2 };
    err = aht10_send_cmd(cmd_init, sizeof(cmd_init));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "init command failed: %s", esp_err_to_name(err));
        s_inited = false;
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(AHT10_INIT_WAIT_MS) + 1);

    /* 读一次状态字节确认已校准（bit3）。部分兼容芯片状态位不准确，仅做提示 */
    uint8_t status = 0;
    if (i2c_master_receive(s_dev, &status, 1, AHT10_I2C_TIMEOUT_MS) == ESP_OK) {
        ESP_LOGI(TAG, "AHT10 init ok, status=0x%02X calibrated=%d",
                 status, (status & AHT10_STATUS_CALIBRATED) ? 1 : 0);
    } else {
        ESP_LOGI(TAG, "AHT10 init ok");
    }

    s_inited = true;
    return ESP_OK;
}

esp_err_t aht10_read(float *temperature, float *humidity)
{
    if (temperature == NULL || humidity == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_inited || s_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    /* 1. 触发测量 */
    const uint8_t cmd_trigger[3] = { AHT10_CMD_TRIGGER, AHT10_TRIGGER_PARAM_1, AHT10_TRIGGER_PARAM_2 };
    esp_err_t err = aht10_send_cmd(cmd_trigger, sizeof(cmd_trigger));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "trigger command failed: %s", esp_err_to_name(err));
        return err;
    }

    /* 2. 等待测量完成，最多多等 3 次（每次 20ms）以防止芯片忙 */
    vTaskDelay(pdMS_TO_TICKS(AHT10_MEASURE_WAIT_MS) + 1);

    uint8_t raw[6] = { 0 };
    for (int attempt = 0; attempt < 4; attempt++) {
        err = i2c_master_receive(s_dev, raw, sizeof(raw), AHT10_I2C_TIMEOUT_MS);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "read data failed: %s", esp_err_to_name(err));
            return err;
        }
        if ((raw[0] & AHT10_STATUS_BUSY) == 0) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(20) + 1);
    }
    if (raw[0] & AHT10_STATUS_BUSY) {
        ESP_LOGW(TAG, "AHT10 still busy after waiting");
        return ESP_ERR_TIMEOUT;
    }

    /* 3. 解析 20 位原始值 */
    uint32_t raw_h = ((uint32_t)raw[1] << 16) | ((uint32_t)raw[2] << 8) | (uint32_t)raw[3];
    raw_h >>= 4;

    uint32_t raw_t = (((uint32_t)raw[3] & 0x0F) << 16) | ((uint32_t)raw[4] << 8) | (uint32_t)raw[5];

    float h = (float)raw_h * 100.0f / 1048576.0f;      /* 2^20 = 1048576 */
    float t = (float)raw_t * 200.0f / 1048576.0f - 50.0f;

    /* 简单限幅，防止异常数据（如 0xFFFFF）污染显示/上报 */
    if (h < 0.0f) {
        h = 0.0f;
    } else if (h > 100.0f) {
        h = 100.0f;
    }
    if (t < -40.0f) {
        t = -40.0f;
    } else if (t > 85.0f) {
        t = 85.0f;
    }

    *temperature = t;
    *humidity = h;
    return ESP_OK;
}
