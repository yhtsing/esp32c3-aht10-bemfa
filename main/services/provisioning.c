/*
 * provisioning.c - BLE 配网与联网业务协调实现
 * ============================================================================
 * 本函数只接受 WiFi 配网：巴法云私钥（uid）与主题（topic）固定写在
 * app_config.h 的 BEMFA_DEFAULT_UID / BEMFA_DEFAULT_TOPIC 中，不由 BLE 修改。
 *
 * 支持的配网 JSON 命令（写入配网特征 6f1a0002-...，UTF-8 文本）：
 *   {"ssid":"MyWiFi","pass":"12345678"}   设置并连接 WiFi（兼容 "password" 字段，开放网络 pass 传空串）
 *   {"cmd":"connect"}                     使用已保存配置重新连接
 *   {"cmd":"clear_wifi"}                  清除保存的 WiFi 并断开
 *   {"cmd":"status"}                      立即通知一次当前状态
 *   {"cmd":"restart"}                     保存后重启设备
 *
 * 事件通知（Event 特征，Read/Notify）：
 *   CFG_OK / CFG_ERR / WIFI_CONNECTING / WIFI_CONNECTED / WIFI_FAILED /
 *   WIFI_DISCONNECTED / MQTT_CONNECTING / MQTT_CONNECTED / MQTT_DISCONNECTED /
 *   RESTARTING / WAIT_PROV
 * ============================================================================
 */
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "cJSON.h"

#include "app_config.h"
#include "config.h"
#include "ble.h"
#include "wifi.h"
#include "bemfa_mqtt.h"
#include "provisioning.h"

static const char *TAG = "prov";

static QueueHandle_t s_cmd_queue;

/* ---------------------------------------------------------------------------
 * 字段校验
 * ------------------------------------------------------------------------- */
static bool valid_ssid(const char *s)
{
    size_t n = strlen(s);
    return n >= 1 && n <= 32;
}

static bool valid_pass(const char *s)
{
    return strlen(s) <= 64;
}

/* ---------------------------------------------------------------------------
 * 状态同步到 BLE
 * ------------------------------------------------------------------------- */
static void sync_ble_conn_state(void)
{
    ble_set_conn_state((int)wifi_get_state(), (int)bemfa_mqtt_get_state());
}

/* WiFi 状态变化回调（运行在事件循环任务或配网任务中） */
static void on_wifi_event(wifi_state_t state, const char *ip)
{
    switch (state) {
    case WIFI_STATE_CONNECTING:
        ble_ip_update("");
        sync_ble_conn_state();
        ble_notify_event("WIFI_CONNECTING");
        ESP_LOGI(TAG, "event: WIFI_CONNECTING");
        break;

    case WIFI_STATE_CONNECTED:
        ble_ip_update(ip);
        sync_ble_conn_state();
        ble_notify_event("WIFI_CONNECTED");
        ESP_LOGI(TAG, "event: WIFI_CONNECTED (IP=%s)", ip);
        /* 联网成功：启动（或复用）MQTT 客户端 */
        bemfa_mqtt_start();
        break;

    case WIFI_STATE_FAILED:
        ble_ip_update("");
        sync_ble_conn_state();
        ble_notify_event("WIFI_FAILED");
        ESP_LOGW(TAG, "event: WIFI_FAILED");
        break;

    case WIFI_STATE_IDLE:
    default:
        ble_ip_update("");
        /* 主动断开/清除配网：同时停止 MQTT */
        bemfa_mqtt_stop();
        sync_ble_conn_state();
        ble_notify_event("WIFI_DISCONNECTED");
        ESP_LOGI(TAG, "event: WIFI_DISCONNECTED");
        break;
    }
}

/* MQTT 状态变化回调（运行在 esp-mqtt 任务中） */
static void on_mqtt_event(mqtt_state_t state)
{
    sync_ble_conn_state();
    switch (state) {
    case MQTT_STATE_CONNECTING:
        ble_notify_event("MQTT_CONNECTING");
        break;
    case MQTT_STATE_CONNECTED:
        ble_notify_event("MQTT_CONNECTED");
        ESP_LOGI(TAG, "event: MQTT_CONNECTED");
        break;
    case MQTT_STATE_DISCONNECTED:
        ble_notify_event("MQTT_DISCONNECTED");
        break;
    default:
        break;
    }
}

/* ---------------------------------------------------------------------------
 * BLE 配网命令接收与处理
 * ------------------------------------------------------------------------- */

/* BLE 写回调（NimBLE host 任务）：只把命令拷贝进队列，立即返回 */
static void on_ble_rx(const char *json_text)
{
    if (json_text == NULL || json_text[0] == '\0') {
        return;
    }
    if (s_cmd_queue == NULL) {
        return;
    }
    if (xQueueSend(s_cmd_queue, json_text, 0) != pdTRUE) {
        ESP_LOGW(TAG, "command queue full, dropped: %s", json_text);
    }
}

/* 解析并执行一条配网命令（运行在配网任务中） */
static void handle_command(const char *text)
{
    ESP_LOGI(TAG, "RX: %s", text);

    cJSON *root = cJSON_Parse(text);
    if (root == NULL || !cJSON_IsObject(root)) {
        ESP_LOGE(TAG, "invalid JSON command");
        if (root != NULL) {
            cJSON_Delete(root);
        }
        ble_notify_event("CFG_ERR");
        return;
    }

    app_config_t cfg;
    config_get(&cfg);

    bool ok = true;
    bool wifi_changed = false;
    bool do_connect = false;
    bool do_clear = false;
    bool do_restart = false;
    bool do_status = false;

    /* 1. cmd 字段 */
    cJSON *j_cmd = cJSON_GetObjectItemCaseSensitive(root, "cmd");
    if (j_cmd != NULL) {
        if (!cJSON_IsString(j_cmd) || j_cmd->valuestring == NULL) {
            ok = false;
        } else if (strcmp(j_cmd->valuestring, "connect") == 0) {
            do_connect = true;
        } else if (strcmp(j_cmd->valuestring, "clear_wifi") == 0) {
            do_clear = true;
        } else if (strcmp(j_cmd->valuestring, "status") == 0) {
            do_status = true;
        } else if (strcmp(j_cmd->valuestring, "restart") == 0) {
            do_restart = true;
        } else {
            ESP_LOGW(TAG, "unknown cmd: %s", j_cmd->valuestring);
            ok = false;
        }
    }

    /* 2. WiFi：ssid + pass（pass 也可写成 password） */
    cJSON *j_ssid = cJSON_GetObjectItemCaseSensitive(root, "ssid");
    cJSON *j_pass = cJSON_GetObjectItemCaseSensitive(root, "pass");
    if (j_pass == NULL) {
        j_pass = cJSON_GetObjectItemCaseSensitive(root, "password");
    }
    if (j_ssid != NULL) {
        if (!cJSON_IsString(j_ssid) || j_ssid->valuestring == NULL ||
            !valid_ssid(j_ssid->valuestring)) {
            ok = false;
        } else {
            const char *pass = ""; /* 未提供 pass 字段时视为开放网络 */
            if (j_pass != NULL) {
                if (!cJSON_IsString(j_pass) || j_pass->valuestring == NULL ||
                    !valid_pass(j_pass->valuestring)) {
                    ok = false;
                } else {
                    pass = j_pass->valuestring;
                }
            }
            if (ok) {
                strlcpy(cfg.wifi_ssid, j_ssid->valuestring, sizeof(cfg.wifi_ssid));
                strlcpy(cfg.wifi_pass, pass, sizeof(cfg.wifi_pass));
                wifi_changed = true;
                do_connect = true;
            }
        }
    } else if (j_pass != NULL) {
        ESP_LOGW(TAG, "pass provided without ssid");
        ok = false;
    }

    /* 3. uid / topic 固定写在 app_config.h，不接受 BLE 写入 */
    if (cJSON_GetObjectItemCaseSensitive(root, "uid") != NULL ||
        cJSON_GetObjectItemCaseSensitive(root, "topic") != NULL) {
        ESP_LOGW(TAG, "uid/topic are fixed in firmware (app_config.h), cannot be set via BLE");
        ok = false;
    }

    cJSON_Delete(root);

    if (!ok) {
        ESP_LOGE(TAG, "command rejected (bad field/format)");
        ble_notify_event("CFG_ERR");
        return;
    }

    /* 4. 先落盘保存 WiFi，再执行连接动作 */
    esp_err_t err = ESP_OK;
    if (wifi_changed) {
        err = config_set_wifi(cfg.wifi_ssid, cfg.wifi_pass);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "save config failed: %s", esp_err_to_name(err));
        ble_notify_event("CFG_ERR");
        return;
    }

    /* 5. 清除 WiFi 配网 */
    if (do_clear) {
        config_clear_wifi();
        ble_notify_event("CFG_OK");
        wifi_disconnect(); /* 内部会回调 on_wifi_event(IDLE)：停止 MQTT 并通知 WIFI_DISCONNECTED */
        return;
    }

    /* 6. 回复配置已接受 */
    if (wifi_changed || do_connect || do_status) {
        ble_notify_event("CFG_OK");
    }

    /* 7. 连接 WiFi；连接成功后在 on_wifi_event(CONNECTED) 中启动 MQTT */
    if (do_connect) {
        if (cfg.wifi_ssid[0] == '\0') {
            ESP_LOGW(TAG, "connect requested but no WiFi ssid configured");
            ble_notify_event("CFG_ERR");
        } else {
            esp_err_t werr = wifi_connect(cfg.wifi_ssid, cfg.wifi_pass);
            if (werr != ESP_OK) {
                ESP_LOGE(TAG, "wifi_connect failed: %s", esp_err_to_name(werr));
                ble_notify_event("CFG_ERR");
            } else if (wifi_is_connected()) {
                /* 已连接同一个 WiFi（wifi_connect 跳过重连）：确保 MQTT 已启动（幂等） */
                bemfa_mqtt_start();
            }
        }
    }

    /* 8. 重启 */
    if (do_restart) {
        ble_notify_event("RESTARTING");
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_restart();
    }
}

static void prov_task(void *arg)
{
    (void)arg;
    char cmd[BLE_PROV_MAX_CMD_LEN];
    ESP_LOGI(TAG, "provisioning task started");
    while (1) {
        if (xQueueReceive(s_cmd_queue, cmd, portMAX_DELAY) == pdTRUE) {
            cmd[sizeof(cmd) - 1] = '\0';
            handle_command(cmd);
        }
    }
}

esp_err_t provisioning_init(void)
{
    ESP_ERROR_CHECK_WITHOUT_ABORT(config_init());
    ESP_ERROR_CHECK_WITHOUT_ABORT(bemfa_mqtt_init());

    s_cmd_queue = xQueueCreate(2, BLE_PROV_MAX_CMD_LEN);
    if (s_cmd_queue == NULL) {
        ESP_LOGE(TAG, "create provisioning queue failed");
        return ESP_ERR_NO_MEM;
    }

    if (xTaskCreate(prov_task, "prov_task", 4096, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "create provisioning task failed");
        return ESP_ERR_NO_MEM;
    }

    /* BLE 先启动，手机可以第一时间搜索并连接 */
    ble_set_prov_rx_cb(on_ble_rx);
    esp_err_t err = ble_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ble_init failed: %s", esp_err_to_name(err));
    }

    /* WiFi 回调注册必须在初始化/连接之前 */
    wifi_set_event_cb(on_wifi_event);
    bemfa_mqtt_set_event_cb(on_mqtt_event);
    err = wifi_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi_init failed: %s", esp_err_to_name(err));
        return err;
    }
    sync_ble_conn_state();

    /* 如果 NVS 里有保存的 WiFi，开机自动连接；连上后自动启动 MQTT（私钥/主题取自 app_config.h） */
    app_config_t cfg;
    config_get(&cfg);
    if (cfg.wifi_ssid[0] != '\0') {
        ESP_LOGI(TAG, "auto-connecting to saved WiFi \"%s\"", cfg.wifi_ssid);
        wifi_connect(cfg.wifi_ssid, cfg.wifi_pass);
    } else {
        ESP_LOGI(TAG, "no saved WiFi, waiting for BLE provisioning");
        ble_notify_event("WAIT_PROV");
    }
    return ESP_OK;
}
