/*
 * ble.h - BLE 配网 + 温湿度读取服务（NimBLE，GATT Server）
 * ============================================================================
 * 自定义服务 UUID：6f1a0001-b5a3-4c9e-8f21-1a2b3c4d5e6f
 *   ├─ 6f1a0002-...  配网命令   Write / WriteWithoutResponse（JSON 文本，可分包）
 *   ├─ 6f1a0003-...  状态       Read / Notify  {"w":2,"m":2,"s":1}
 *   ├─ 6f1a0004-...  温湿度     Read / Notify  "25.3,48.2,1"（℃,%,有效标志）
 *   ├─ 6f1a0005-...  事件       Read / Notify  "WIFI_CONNECTED" 等短字符串
 *   └─ 6f1a0006-...  IP 地址    Read           "192.168.1.23"
 * 标准环境感知服务（Environmental Sensing）：
 *   └─ 0x181A
 *        ├─ 0x2A6E  温度 sint16，单位 0.01℃（小端）
 *        └─ 0x2A6F  湿度 uint16，单位 0.01%（小端）
 *
 * 状态码（w = WiFi，m = MQTT）：
 *   w: 0=未连接/空闲 1=连接中 2=已连接 3=连接失败
 *   m: 0=未启动     1=连接中 2=已连接 3=已断开
 *   s: 0=传感器暂无有效数据 1=数据有效
 * ============================================================================
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

/* 单条配网 JSON 命令的最大长度（含结束符） */
#define BLE_PROV_MAX_CMD_LEN 512

/* 收到手机写入的一条完整 JSON 命令时的回调（在 NimBLE host 任务中调用，需尽快返回） */
typedef void (*ble_prov_rx_cb_t)(const char *json_text);

/* 启动 BLE 协议栈、注册 GATT 服务并开始广播 */
esp_err_t ble_init(void);

/* 注册配网命令接收回调（必须在 ble_init 之前调用） */
void ble_set_prov_rx_cb(ble_prov_rx_cb_t cb);

/* 更新最新温湿度缓存，并通知已订阅的手机（温度、湿度、温湿度文本三个特征） */
void ble_sensor_update(float temperature, float humidity, bool valid);

/* 更新 WiFi/MQTT 状态码，状态变化时通知 Status 特征 */
void ble_set_conn_state(int wifi_state, int mqtt_state);

/* 更新 IP 地址字符串（供 IP 特征读取） */
void ble_ip_update(const char *ip);

/* 更新最后事件并通知 Event 特征（字符串需 <= 20 字节，保证默认 MTU 也能收到） */
void ble_notify_event(const char *event);

/* 主动通知一次当前 Status 特征值 */
void ble_status_refresh(void);

/* 当前是否有手机连接 */
bool ble_is_connected(void);
