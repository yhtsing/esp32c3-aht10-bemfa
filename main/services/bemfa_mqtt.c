/*
 * bemfa_mqtt.c - 巴法云 MQTT 客户端封装实现
 * ============================================================================
 * 线程模型：
 *   - s_mutex 保护 s_client 的创建/销毁/发布，避免发布任务与配网任务并发操作
 *   - esp-mqtt 的事件回调运行在它自己的任务中，只更新状态并回调上层，
 *     不获取 s_mutex，避免 stop() 等待事件任务时发生死锁
 * ============================================================================
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "mqtt_client.h" /* ESP-IDF esp-mqtt 组件的头文件 */
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "app_config.h"
#include "config.h"
#include "bemfa_mqtt.h"

static const char *TAG = "bemfa_mqtt";

static esp_mqtt_client_handle_t s_client;
static SemaphoreHandle_t s_mutex;
static char s_client_id[APP_CFG_BEMFA_UID_MAX];
static volatile mqtt_state_t s_state = MQTT_STATE_IDLE;
static mqtt_event_cb_t s_event_cb;

static void set_state(mqtt_state_t state)
{
    if (s_state == state) {
        return;
    }
    s_state = state;
    if (s_event_cb != NULL) {
        s_event_cb(state);
    }
}

static void mqtt_event_handler(void *handler_args, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    (void)handler_args;
    (void)base;
    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;

    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_BEFORE_CONNECT:
        ESP_LOGI(TAG, "connecting to %s:%d ...", BEMFA_MQTT_HOST, BEMFA_MQTT_PORT);
        set_state(MQTT_STATE_CONNECTING);
        break;

    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "connected to Bemfa broker");
        set_state(MQTT_STATE_CONNECTED);
        break;

    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "disconnected from broker (auto reconnect enabled)");
        set_state(MQTT_STATE_DISCONNECTED);
        break;

    case MQTT_EVENT_ERROR:
        if (event != NULL && event->error_handle != NULL) {
            ESP_LOGW(TAG, "MQTT error: type=%d, sock_errno=%d, tls_err=%d",
                     event->error_handle->error_type,
                     event->error_handle->esp_transport_sock_errno,
                     event->error_handle->esp_tls_last_esp_err);
        } else {
            ESP_LOGW(TAG, "MQTT error");
        }
        /* 随后通常会收到 MQTT_EVENT_DISCONNECTED，这里不重复改状态 */
        break;

    default:
        break;
    }
}

esp_err_t bemfa_mqtt_init(void)
{
    if (s_mutex == NULL) {
        s_mutex = xSemaphoreCreateMutex();
        if (s_mutex == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    return ESP_OK;
}

void bemfa_mqtt_set_event_cb(mqtt_event_cb_t cb)
{
    s_event_cb = cb;
}

esp_err_t bemfa_mqtt_start(void)
{
    if (s_mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    app_config_t cfg;
    config_get(&cfg);

    if (cfg.bemfa_uid[0] == '\0') {
        ESP_LOGW(TAG, "Bemfa uid not configured, MQTT not started");
        bemfa_mqtt_stop();
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);

    /* 私钥没变：复用现有客户端（esp-mqtt 自己会重连） */
    if (s_client != NULL && strcmp(s_client_id, cfg.bemfa_uid) == 0) {
        xSemaphoreGive(s_mutex);
        ESP_LOGD(TAG, "MQTT client already running");
        return ESP_OK;
    }

    /* 私钥变化或首次启动：销毁旧客户端 */
    if (s_client != NULL) {
        esp_mqtt_client_stop(s_client);
        esp_mqtt_client_destroy(s_client);
        s_client = NULL;
    }

    strlcpy(s_client_id, cfg.bemfa_uid, sizeof(s_client_id));

    esp_mqtt_client_config_t mcfg = { 0 };
    mcfg.broker.address.hostname = BEMFA_MQTT_HOST;
    mcfg.broker.address.port = BEMFA_MQTT_PORT;
    mcfg.broker.address.transport = MQTT_TRANSPORT_OVER_TCP;
    /* 巴法云把“用户私钥”作为 MQTT ClientID；用户名/密码留空即可 */
    mcfg.credentials.client_id = s_client_id;
    mcfg.session.keepalive = 60;
    mcfg.network.reconnect_timeout_ms = 3000;
    mcfg.network.disable_auto_reconnect = false;
    mcfg.buffer.size = 1024;
    mcfg.buffer.out_size = 1024;

    esp_mqtt_client_handle_t client = esp_mqtt_client_init(&mcfg);
    if (client == NULL) {
        ESP_LOGE(TAG, "esp_mqtt_client_init failed");
        s_client_id[0] = '\0';
        xSemaphoreGive(s_mutex);
        set_state(MQTT_STATE_IDLE);
        return ESP_FAIL;
    }

    esp_err_t err = esp_mqtt_client_register_event(client, ESP_EVENT_ANY_ID,
                                                   mqtt_event_handler, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "register MQTT event failed: %s", esp_err_to_name(err));
        esp_mqtt_client_destroy(client);
        s_client_id[0] = '\0';
        xSemaphoreGive(s_mutex);
        set_state(MQTT_STATE_IDLE);
        return err;
    }

    s_client = client;
    xSemaphoreGive(s_mutex);

    /* 先更新状态，再启动客户端（事件回调里会再次更新为 CONNECTING/CONNECTED） */
    set_state(MQTT_STATE_CONNECTING);

    err = esp_mqtt_client_start(client);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_mqtt_client_start failed: %s", esp_err_to_name(err));
        bemfa_mqtt_stop();
        return err;
    }

    ESP_LOGI(TAG, "MQTT started: broker=%s:%d publish_topic=\"%s/up\" uid=%.6s...",
             BEMFA_MQTT_HOST, BEMFA_MQTT_PORT,
             cfg.bemfa_topic[0] ? cfg.bemfa_topic : BEMFA_DEFAULT_TOPIC,
             cfg.bemfa_uid);
    return ESP_OK;
}

void bemfa_mqtt_stop(void)
{
    if (s_mutex == NULL) {
        return;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_client != NULL) {
        esp_mqtt_client_stop(s_client);
        esp_mqtt_client_destroy(s_client);
        s_client = NULL;
    }
    s_client_id[0] = '\0';
    xSemaphoreGive(s_mutex);

    set_state(MQTT_STATE_IDLE);
}

bool bemfa_mqtt_publish_sensor(float temperature, float humidity)
{
    if (s_mutex == NULL || s_state != MQTT_STATE_CONNECTED) {
        return false;
    }

    app_config_t cfg;
    config_get(&cfg);
    const char *base_topic = cfg.bemfa_topic[0] ? cfg.bemfa_topic : BEMFA_DEFAULT_TOPIC;

    /* 巴法云：主题后加 "/up" 表示只更新云端数据、不向订阅者推送（适合传感器上报，米家直接查询云端值） */
    char topic[APP_CFG_BEMFA_TOPIC_MAX + 3]; /* 预留 "/up" 和结束符 */
    int tlen = snprintf(topic, sizeof(topic), "%s/up", base_topic);
    if (tlen <= 0 || tlen >= (int)sizeof(topic)) {
        return false;
    }

    /* 小爱/米家同步对整数支持最好，温湿度都四舍五入为整数上报 */
    char payload[48];
    int len = snprintf(payload, sizeof(payload), "{\"t\":%d,\"h\":%d}",
                       (int)lroundf(temperature), (int)lroundf(humidity));
    if (len <= 0 || len >= (int)sizeof(payload)) {
        return false;
    }

    bool ok = false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_client != NULL && s_state == MQTT_STATE_CONNECTED) {
        int msg_id = esp_mqtt_client_publish(s_client, topic, payload, len, 0, 0);
        if (msg_id >= 0) {
            ok = true;
        } else {
            ESP_LOGW(TAG, "publish failed (rc=%d)", msg_id);
        }
    }
    xSemaphoreGive(s_mutex);

    if (ok) {
        ESP_LOGI(TAG, "published to \"%s\": %s", topic, payload);
    }
    return ok;
}

bool bemfa_mqtt_is_connected(void)
{
    return s_state == MQTT_STATE_CONNECTED;
}

mqtt_state_t bemfa_mqtt_get_state(void)
{
    return s_state;
}
