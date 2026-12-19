/*
 * app_config.h - 全局硬件与业务常量配置
 * ============================================================================
 * 硬件平台：合宙 CORE ESP32-C3 核心板（ESP32-C3，4MB Flash，无 PSRAM）
 * 管脚定义参考：https://docs.openluat.com/esp32/esp32c3/board/#_4
 *
 * 管脚占用：
 *   IO04 -> AHT10 I2C SDA
 *   IO05 -> AHT10 I2C SCL
 *   IO12 -> 板载 LED D4（高电平点亮，用于指示联网状态）
 *   注意：IO12/IO13 在 QIO Flash 模式下被占用，本板 Flash 使用 DIO 模式，
 *         因此 IO12 可作为普通 GPIO 使用（见 sdkconfig.defaults）。
 * ============================================================================
 */
#pragma once

/* ---------------- AHT10 / I2C ---------------- */
#define AHT10_I2C_SDA_GPIO      4       /* IO04：I2C SDA */
#define AHT10_I2C_SCL_GPIO      5       /* IO05：I2C SCL */
#define AHT10_I2C_SPEED_HZ      100000  /* 标准模式 100kHz（AHT10 支持到 400kHz） */
#define AHT10_I2C_ADDR          0x38    /* AHT10 7 位地址固定为 0x38 */

/* ---------------- 传感器采样 / MQTT 上报周期 ---------------- */
#define SENSOR_SAMPLE_PERIOD_MS 5000    /* 每 5 秒采样一次 AHT10（BLE 读取使用最新缓存值） */
#define MQTT_PUBLISH_PERIOD_MS  30000    /* 配网成功后每 30 秒向巴法云推送一次温湿度 */

/* ---------------- BLE ---------------- */
#define BLE_DEVICE_NAME         "ESP32C3-AHT10"

/* BLE 自定义服务 UUID（128 位），手机 App / Web Bluetooth 通过它发现设备 */
#define BLE_PROV_SVC_UUID       "6f1a0001-b5a3-4c9e-8f21-1a2b3c4d5e6f"

/* ---------------- 巴法云 MQTT（v2 文档：https://cloud.bemfa.com/v2/docs/start/mqtt.html） ---------------- */
#define BEMFA_MQTT_HOST         "mqttv2.bemfa.com"
#define BEMFA_MQTT_PORT         2023    /* 明文端口；加密端口为 2024(TLS) */

/*
 * 巴法云配置默认值（直接写死在固件里，不通过 BLE 修改）
 *   UID   : 巴法云控制台的“用户私钥”，作为 MQTT ClientID，用户名/密码留空
 *   TOPIC : 巴法云主题，末三位 004 表示“传感器设备”，自动同步到米家；
 *           实际上报时会自动在主题后加 "/up"，表示只更新云端数据、不推送
 *           （米家传感器上传 JSON：{"t":25,"h":40}，t=温度℃, h=湿度%，
 *            见 https://cloud.bemfa.com/v2/docs/start/mi.html#传感器）
 */
#define BEMFA_DEFAULT_UID       "your_uid"                      /* TODO: 填你的巴法云用户私钥 */
#define BEMFA_DEFAULT_TOPIC     "t0022TSXE004"

/* ---------------- 板载 LED（D4 -> GPIO12，高电平点亮） ---------------- */
#define STATUS_LED_GPIO         12
#define STATUS_LED_ACTIVE_LEVEL 1

/* ---------------- NVS 命名空间 ---------------- */
#define APP_NVS_NAMESPACE       "app_cfg"
