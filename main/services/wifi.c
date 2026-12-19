/*
 * wifi.c - WiFi STA 连接管理实现
 * ============================================================================
 * 连接流程（异步事件驱动）：
 *   wifi_connect() -> 设置 SSID/密码 -> esp_wifi_connect()
 *   -> WIFI_EVENT_STA_DISCONNECTED：掉线后按时间阶段自动重连（不会停止重试）：
 *        前 5 秒        ：每 1 秒重试一次（快速重连）
 *        5 秒 ~ 1 小时  ：每 1 分钟重试一次
 *        超过 1 小时    ：每 1 小时重试一次
 *   -> IP_EVENT_STA_GOT_IP：连接成功，清零重试计时并回调通知上层（上层启动 MQTT）
 * ============================================================================
 */
#include <string.h>
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "wifi.h"

static const char *TAG = "wifi";

/* 分阶段自动重连参数 */
#define WIFI_FAST_WINDOW_MS        5000ULL      /* 前 5 秒：快速重连 */
#define WIFI_FAST_INTERVAL_MS      1000ULL      /* 每 1 秒重试一次 */
#define WIFI_MINUTE_INTERVAL_MS    60000ULL     /* 5 秒后：每 1 分钟重试一次 */
#define WIFI_HOURLY_AFTER_MS       3600000ULL   /* 断线累计满 1 小时 */
#define WIFI_HOURLY_INTERVAL_MS    3600000ULL   /* 之后：每 1 小时重试一次 */

#define WIFI_DISCONNECT_WAIT_MS    200          /* 主动断开后等待旧 DISCONNECTED 事件到达 */

static bool s_ready;                    /* WiFi 驱动是否已初始化 */
static bool s_connected;                /* 是否已拿到 IP */
static volatile wifi_state_t s_state = WIFI_STATE_IDLE;
static wifi_event_cb_t s_event_cb;

static int s_retry_num;                 /* 本轮掉线已重试次数（仅用于日志） */
static uint64_t s_retry_start_ms;       /* 本轮掉线开始时间（毫秒，0 表示尚未开始） */
static bool s_reconnect_enabled = true; /* 是否允许自动重试（手动 disconnect 时置 false） */
static bool s_ignore_disconnect;        /* 主动断开时忽略旧连接的 DISCONNECTED 事件 */

static char s_ip[16];                   /* 当前 IP 字符串 */
static char s_cur_ssid[33];             /* 当前连接/尝试连接的 SSID */
static char s_cur_pwd[65];              /* 当前连接/尝试连接的密码 */

static esp_netif_t *s_netif;
static esp_timer_handle_t s_retry_timer;

static void notify_state(wifi_state_t state, const char *ip);

/* 根据本轮掉线已持续的时长，返回下一次重试前应等待的时间 */
static uint64_t retry_delay_for_elapsed(uint64_t elapsed_ms)
{
    if (elapsed_ms < WIFI_FAST_WINDOW_MS) {
        return WIFI_FAST_INTERVAL_MS;       /* 前 5 秒：每 1 秒 */
    }
    if (elapsed_ms < WIFI_HOURLY_AFTER_MS) {
        return WIFI_MINUTE_INTERVAL_MS;     /* 5 秒 ~ 1 小时：每 1 分钟 */
    }
    return WIFI_HOURLY_INTERVAL_MS;         /* 超过 1 小时：每 1 小时 */
}

/* 安排下一次重连；阶段按“掉线开始时间”计算，和重试次数无关 */
static void schedule_retry(void)
{
    if (!s_reconnect_enabled || s_retry_timer == NULL) {
        return;
    }

    uint64_t now_ms = (uint64_t)(esp_timer_get_time() / 1000);
    if (s_retry_start_ms == 0) {
        s_retry_start_ms = now_ms;          /* 首次断开：开始计时 */
    }
    uint64_t elapsed_ms = (now_ms >= s_retry_start_ms) ? (now_ms - s_retry_start_ms) : 0;
    uint64_t delay_ms = retry_delay_for_elapsed(elapsed_ms);

    s_retry_num++;
    /* 状态保持/变为 CONNECTING，方便手机端看到仍在尝试 */
    notify_state(WIFI_STATE_CONNECTING, "");

    esp_timer_stop(s_retry_timer);
    esp_err_t err = esp_timer_start_once(s_retry_timer, delay_ms * 1000ULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "start retry timer failed: %s", esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "reconnect #%d in %llu ms (offline %llu ms)",
             s_retry_num, (unsigned long long)delay_ms, (unsigned long long)elapsed_ms);
}

static void retry_timer_cb(void *arg)
{
    (void)arg;
    if (!s_reconnect_enabled) {
        return;
    }
    ESP_LOGI(TAG, "reconnect attempt #%d ...", s_retry_num);
    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK) {
        /* 同步失败（例如驱动忙）：按当前阶段继续安排下一次重试 */
        ESP_LOGW(TAG, "retry esp_wifi_connect failed: %s", esp_err_to_name(err));
        schedule_retry();
    }
}

/* 更新状态并在状态变化时回调上层 */
static void notify_state(wifi_state_t state, const char *ip)
{
    bool changed = (s_state != state);
    s_state = state;
    if (changed && s_event_cb != NULL) {
        s_event_cb(state, ip != NULL ? ip : "");
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;

    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        ESP_LOGI(TAG, "STA started, waiting for provisioning");
        return;
    }

    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *ev = (wifi_event_sta_disconnected_t *)data;
        if (s_ignore_disconnect) {
            /* 这是主动断开（切换 WiFi / 清除配网）引起的，忽略即可 */
            s_ignore_disconnect = false;
            ESP_LOGI(TAG, "link closed manually (reason=%d)", ev->reason);
            return;
        }

        s_connected = false;
        s_ip[0] = '\0';
        ESP_LOGW(TAG, "disconnected (reason=%d)", ev->reason);

        if (!s_reconnect_enabled) {
            return;
        }

        /* 按掉线持续时长分阶段重试：5 秒内 1 秒一次 -> 1 分钟内 1 分钟一次 -> 1 小时后 1 小时一次 */
        schedule_retry();
        return;
    }

    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&ev->ip_info.ip));
        s_connected = true;
        s_retry_num = 0;
        s_retry_start_ms = 0;               /* 连接成功：本轮掉线计时清零 */
        if (s_retry_timer != NULL) {
            esp_timer_stop(s_retry_timer);
        }
        ESP_LOGI(TAG, "connected, IP=%s", s_ip);
        notify_state(WIFI_STATE_CONNECTED, s_ip);
        return;
    }
}

static esp_err_t wifi_ensure_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }

    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_netif_init failed: %s", esp_err_to_name(err));
        return err;
    }

    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_event_loop_create_default failed: %s", esp_err_to_name(err));
        return err;
    }

    s_netif = esp_netif_create_default_wifi_sta();
    if (s_netif == NULL) {
        ESP_LOGE(TAG, "esp_netif_create_default_wifi_sta failed");
        return ESP_FAIL;
    }

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_init failed: %s", esp_err_to_name(err));
        return err;
    }

    /* 凭据由本项目的 config 模块保存在自定义 NVS 命名空间，WiFi 驱动只存 RAM */
    esp_wifi_set_storage(WIFI_STORAGE_RAM);

    err = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                              &wifi_event_handler, NULL, NULL);
    if (err == ESP_OK) {
        err = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                  &wifi_event_handler, NULL, NULL);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "register wifi event handlers failed: %s", esp_err_to_name(err));
        return err;
    }

    /* 重连定时器（一次性） */
    const esp_timer_create_args_t timer_args = {
        .callback = retry_timer_cb,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "wifi_retry",
    };
    err = esp_timer_create(&timer_args, &s_retry_timer);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_timer_create failed: %s", esp_err_to_name(err));
        return err;
    }

    err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err == ESP_OK) {
        err = esp_wifi_start();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "start wifi failed: %s", esp_err_to_name(err));
        return err;
    }

    /* 关闭省电模式，降低 MQTT 心跳/发布的延迟抖动（与 BLE 共存时也更稳定） */
    esp_wifi_set_ps(WIFI_PS_NONE);

    s_ready = true;
    s_state = WIFI_STATE_IDLE;
    ESP_LOGI(TAG, "WiFi STA initialized");
    return ESP_OK;
}

esp_err_t wifi_init(void)
{
    return wifi_ensure_init();
}

void wifi_set_event_cb(wifi_event_cb_t cb)
{
    s_event_cb = cb;
}

esp_err_t wifi_connect(const char *ssid, const char *password)
{
    if (ssid == NULL || password == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t ssid_len = strlen(ssid);
    size_t pwd_len = strlen(password);
    if (ssid_len == 0 || ssid_len > 32 || pwd_len > 64) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = wifi_ensure_init();
    if (err != ESP_OK) {
        return err;
    }

    /* 已连接且账号密码相同：不打断当前连接；若正在重连中再次下发相同配置，则重新开始一轮快速重连 */
    if (s_state == WIFI_STATE_CONNECTED &&
        strcmp(ssid, s_cur_ssid) == 0 && strcmp(password, s_cur_pwd) == 0) {
        ESP_LOGI(TAG, "already using \"%s\", no change", ssid);
        return ESP_OK;
    }

    /* 停掉可能正在等待的重试定时器 */
    if (s_retry_timer != NULL) {
        esp_timer_stop(s_retry_timer);
    }

    /* 若当前有旧连接/旧连接尝试，先断开并忽略随之而来的 DISCONNECTED 事件 */
    if (s_state == WIFI_STATE_CONNECTED || s_state == WIFI_STATE_CONNECTING) {
        s_reconnect_enabled = false;
        s_ignore_disconnect = true;
        esp_wifi_disconnect();
        vTaskDelay(pdMS_TO_TICKS(WIFI_DISCONNECT_WAIT_MS));
        s_ignore_disconnect = false;
        s_reconnect_enabled = true;
    }

    wifi_config_t wc = { 0 };
    /* 长度已校验（SSID<=32, 密码<=64），wc 已清零，无需额外结束符 */
    memcpy(wc.sta.ssid, ssid, ssid_len);
    memcpy(wc.sta.password, password, pwd_len);
    wc.sta.threshold.authmode = WIFI_AUTH_OPEN; /* 同时支持开放网络与加密网络 */

    err = esp_wifi_set_config(WIFI_IF_STA, &wc);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_set_config failed: %s", esp_err_to_name(err));
        return err;
    }

    strlcpy(s_cur_ssid, ssid, sizeof(s_cur_ssid));
    strlcpy(s_cur_pwd, password, sizeof(s_cur_pwd));
    s_retry_num = 0;
    s_retry_start_ms = 0;               /* 新配置从头开始计算重连阶段 */
    s_reconnect_enabled = true;
    s_connected = false;
    s_ip[0] = '\0';

    notify_state(WIFI_STATE_CONNECTING, "");
    ESP_LOGI(TAG, "connecting to \"%s\" ...", ssid);

    err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_connect failed: %s", esp_err_to_name(err));
        notify_state(WIFI_STATE_FAILED, "");
        return err;
    }
    return ESP_OK;
}

esp_err_t wifi_disconnect(void)
{
    if (!s_ready) {
        return ESP_OK;
    }
    if (s_retry_timer != NULL) {
        esp_timer_stop(s_retry_timer);
    }

    if (s_state == WIFI_STATE_CONNECTED || s_state == WIFI_STATE_CONNECTING) {
        /* 先禁用自动重连，再断开，确保任何迟到的 DISCONNECTED 事件都不会安排重试 */
        s_reconnect_enabled = false;
        s_ignore_disconnect = true;
        esp_wifi_disconnect();
        vTaskDelay(pdMS_TO_TICKS(WIFI_DISCONNECT_WAIT_MS));
        s_ignore_disconnect = false;
    }
    s_reconnect_enabled = false;        /* 手动断开后禁止自动重连，直到再次调用 wifi_connect() */

    s_connected = false;
    s_ip[0] = '\0';
    s_cur_ssid[0] = '\0';
    s_cur_pwd[0] = '\0';
    s_retry_num = 0;
    s_retry_start_ms = 0;
    notify_state(WIFI_STATE_IDLE, "");
    return ESP_OK;
}

wifi_state_t wifi_get_state(void)
{
    return s_state;
}

bool wifi_is_connected(void)
{
    return s_connected && s_state == WIFI_STATE_CONNECTED;
}

const char *wifi_get_ip(void)
{
    return s_ip;
}
