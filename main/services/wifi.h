/*
 * wifi.h - WiFi STA 连接管理
 * ============================================================================
 * 只负责 WiFi 驱动初始化、连接/断开、失败重试与状态上报；
 * 账号密码的持久化由 config 模块负责，联网后的业务（MQTT）由 provisioning 协调。
 * ============================================================================
 */
#pragma once

#include <stdbool.h>
#include "esp_err.h"

typedef enum {
    WIFI_STATE_IDLE = 0,        /* 未连接/空闲（未配网或已主动断开） */
    WIFI_STATE_CONNECTING = 1,  /* 正在连接或等待重试 */
    WIFI_STATE_CONNECTED = 2,   /* 已连接并拿到 IP */
    WIFI_STATE_FAILED = 3,      /* 连接启动失败（esp_wifi_connect 同步返回错误） */
} wifi_state_t;

/* 状态变化回调：state 为新状态；CONNECTED 时 ip 为拿到的 IPv4 字符串，其余为空串 */
typedef void (*wifi_event_cb_t)(wifi_state_t state, const char *ip);

/* 初始化 WiFi 驱动（STA 模式，不会自动连接） */
esp_err_t wifi_init(void);

/* 注册状态回调（在 wifi_init 之前调用） */
void wifi_set_event_cb(wifi_event_cb_t cb);

/*
 * 连接指定 WiFi（异步）：
 *   - 若已连接相同的 SSID+密码，直接返回 ESP_OK，不打断当前连接
 *   - 若正在重连等待中再次调用：停止旧定时器并立即重新连接（掉线计时清零，重新开始快速重连）
 *   - 否则断开旧连接并用新账号密码发起连接
 */
esp_err_t wifi_connect(const char *ssid, const char *password);

/* 主动断开并停止重试，状态回到 IDLE */
esp_err_t wifi_disconnect(void);

wifi_state_t wifi_get_state(void);
bool wifi_is_connected(void);
const char *wifi_get_ip(void);
