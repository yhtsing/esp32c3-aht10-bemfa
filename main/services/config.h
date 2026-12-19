/*
 * config.h - 应用配置存储（NVS 掉电保存）
 * ============================================================================
 * 保存内容（NVS 命名空间 app_cfg，仅 WiFi 由手机通过 BLE 下发并保存）：
 *   wifi_ssid   : WiFi 名称
 *   wifi_pass   : WiFi 密码（开放网络为空字符串）
 *
 * 巴法云私钥（bemfa_uid）与主题（bemfa_topic）使用 app_config.h 中的
 * 固定默认值（BEMFA_DEFAULT_UID / BEMFA_DEFAULT_TOPIC），不写入 NVS，
 * 也不接受 BLE 修改。
 * ============================================================================
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#define APP_CFG_WIFI_SSID_MAX   33      /* 32 字节 + 结束符 */
#define APP_CFG_WIFI_PASS_MAX   65      /* 64 字节 + 结束符 */
#define APP_CFG_BEMFA_UID_MAX   65      /* 64 字节 + 结束符 */
#define APP_CFG_BEMFA_TOPIC_MAX 64

typedef struct {
    char wifi_ssid[APP_CFG_WIFI_SSID_MAX];
    char wifi_pass[APP_CFG_WIFI_PASS_MAX];
    char bemfa_uid[APP_CFG_BEMFA_UID_MAX];
    char bemfa_topic[APP_CFG_BEMFA_TOPIC_MAX];
} app_config_t;

/* 加载配置（WiFi 从 NVS 读取，巴法云私钥/主题固定使用 app_config.h 默认值）。需先初始化 NVS */
esp_err_t config_init(void);

/* 获取一份当前配置的拷贝（线程安全） */
void config_get(app_config_t *out);

/* 保存 WiFi 账号密码（同时更新 RAM 与 NVS） */
esp_err_t config_set_wifi(const char *ssid, const char *pass);

/* 清除已保存的 WiFi 账号密码 */
esp_err_t config_clear_wifi(void);
