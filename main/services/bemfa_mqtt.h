/*
 * bemfa_mqtt.h - 巴法云 MQTT 客户端封装（ESP-IDF esp-mqtt）
 * ============================================================================
 * 协议（巴法云 v2）：https://cloud.bemfa.com/v2/docs/start/mqtt.html
 *   地址   : mqttv2.bemfa.com
 *   端口   : 2023（明文 TCP，本项目使用）/ 2024（TLS）
 *   ClientID: 用户私钥（uid）
 *   用户名/密码: 留空
 *   发布主题: <BEMFA_DEFAULT_TOPIC>/up（主题固定写在 app_config.h，末三位 004 = 米家传感器；/up = 只更新云端数据、不推送）
 *   数据格式: {"t":25,"h":48}（温度℃、湿度%，均四舍五入取整）
 * 米家说明：https://cloud.bemfa.com/v2/docs/start/mi.html#传感器
 * ============================================================================
 */
#pragma once

#include <stdbool.h>
#include "esp_err.h"

typedef enum {
    MQTT_STATE_IDLE = 0,         /* 未配置私钥 / 未启动 */
    MQTT_STATE_CONNECTING = 1,   /* 正在连接或自动重连中 */
    MQTT_STATE_CONNECTED = 2,    /* 已连接，可以发布 */
    MQTT_STATE_DISCONNECTED = 3, /* 连接断开（esp-mqtt 会自动重连） */
} mqtt_state_t;

typedef void (*mqtt_event_cb_t)(mqtt_state_t state);

/* 初始化（创建互斥锁），在 provisioning_init 中调用一次 */
esp_err_t bemfa_mqtt_init(void);

/* 注册状态回调（在 bemfa_mqtt_start 之前调用） */
void bemfa_mqtt_set_event_cb(mqtt_event_cb_t cb);

/*
 * 按当前配置启动 MQTT 客户端。
 *   - 未配置巴法云私钥时返回 ESP_ERR_INVALID_STATE，并停止已有客户端
 *   - 私钥变化时会自动销毁旧客户端并用新 ClientID 重建
 *   - 私钥未变则直接复用现有客户端
 */
esp_err_t bemfa_mqtt_start(void);

/* 停止并销毁客户端 */
void bemfa_mqtt_stop(void);

/* 发布一条温湿度 JSON；未连接时返回 false */
bool bemfa_mqtt_publish_sensor(float temperature, float humidity);

bool bemfa_mqtt_is_connected(void);
mqtt_state_t bemfa_mqtt_get_state(void);
