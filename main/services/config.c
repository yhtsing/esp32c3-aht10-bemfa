/*
 * config.c - 应用配置存储实现（NVS）
 * ============================================================================
 * 使用一把互斥锁保护 RAM 中的配置副本，保证 BLE 配网任务写入与
 * WiFi/MQTT/主循环读取之间不会出现读到一半的数据。
 * ============================================================================
 */
#include <string.h>
#include "esp_log.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "app_config.h"
#include "config.h"

static const char *TAG = "config";

#define KEY_WIFI_SSID   "wifi_ssid"
#define KEY_WIFI_PASS   "wifi_pass"

static app_config_t s_cfg;              /* RAM 中的当前配置 */
static SemaphoreHandle_t s_lock;        /* 保护 s_cfg 的互斥锁 */
static bool s_ready;

/* 从 NVS 读取一个字符串到 buf；key 不存在时保持 buf 不变并返回 false */
static bool nvs_read_str(nvs_handle_t h, const char *key, char *buf, size_t buf_size)
{
    size_t len = buf_size;
    esp_err_t err = nvs_get_str(h, key, buf, &len);
    if (err == ESP_OK) {
        return true;
    }
    if (err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "read %s failed: %s", key, esp_err_to_name(err));
    }
    return false;
}

esp_err_t config_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }

    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }

    /* 默认值：巴法云私钥和主题固定取自 app_config.h，不由 BLE 写入 */
    memset(&s_cfg, 0, sizeof(s_cfg));
    strlcpy(s_cfg.bemfa_uid, BEMFA_DEFAULT_UID, sizeof(s_cfg.bemfa_uid));
    strlcpy(s_cfg.bemfa_topic, BEMFA_DEFAULT_TOPIC, sizeof(s_cfg.bemfa_topic));

    /* 只从 NVS 加载 WiFi（NVS 为空时保持空值） */
    nvs_handle_t h;
    esp_err_t err = nvs_open(APP_NVS_NAMESPACE, NVS_READONLY, &h);
    if (err == ESP_OK) {
        nvs_read_str(h, KEY_WIFI_SSID, s_cfg.wifi_ssid, sizeof(s_cfg.wifi_ssid));
        nvs_read_str(h, KEY_WIFI_PASS, s_cfg.wifi_pass, sizeof(s_cfg.wifi_pass));
        nvs_close(h);
    } else if (err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "nvs_open failed: %s", esp_err_to_name(err));
    }

    s_ready = true;
    ESP_LOGI(TAG, "config loaded: wifi=\"%s\" bemfa_uid=%s topic=\"%s/up\"",
             s_cfg.wifi_ssid,
             s_cfg.bemfa_uid[0] ? "(set)" : "(empty)",
             s_cfg.bemfa_topic);
    return ESP_OK;
}

void config_get(app_config_t *out)
{
    if (out == NULL) {
        return;
    }
    if (!s_ready) {
        memset(out, 0, sizeof(*out));
        strlcpy(out->bemfa_uid, BEMFA_DEFAULT_UID, sizeof(out->bemfa_uid));
        strlcpy(out->bemfa_topic, BEMFA_DEFAULT_TOPIC, sizeof(out->bemfa_topic));
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_cfg;
    xSemaphoreGive(s_lock);
}

esp_err_t config_set_wifi(const char *ssid, const char *pass)
{
    if (!s_ready || ssid == NULL || pass == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (strlen(ssid) == 0 || strlen(ssid) >= APP_CFG_WIFI_SSID_MAX ||
        strlen(pass) >= APP_CFG_WIFI_PASS_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);

    nvs_handle_t h;
    esp_err_t err = nvs_open(APP_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_str(h, KEY_WIFI_SSID, ssid);
        if (err == ESP_OK) {
            err = nvs_set_str(h, KEY_WIFI_PASS, pass);
        }
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    if (err == ESP_OK) {
        strlcpy(s_cfg.wifi_ssid, ssid, sizeof(s_cfg.wifi_ssid));
        strlcpy(s_cfg.wifi_pass, pass, sizeof(s_cfg.wifi_pass));
        ESP_LOGI(TAG, "WiFi credentials saved: ssid=\"%s\"", ssid);
    } else {
        ESP_LOGE(TAG, "save WiFi credentials failed: %s", esp_err_to_name(err));
    }

    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t config_clear_wifi(void)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);

    nvs_handle_t h;
    esp_err_t err = nvs_open(APP_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        esp_err_t e1 = nvs_erase_key(h, KEY_WIFI_SSID);
        esp_err_t e2 = nvs_erase_key(h, KEY_WIFI_PASS);
        if (e1 != ESP_OK && e1 != ESP_ERR_NVS_NOT_FOUND) {
            err = e1;
        } else if (e2 != ESP_OK && e2 != ESP_ERR_NVS_NOT_FOUND) {
            err = e2;
        }
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    if (err == ESP_OK) {
        s_cfg.wifi_ssid[0] = '\0';
        s_cfg.wifi_pass[0] = '\0';
        ESP_LOGI(TAG, "WiFi credentials cleared");
    }

    xSemaphoreGive(s_lock);
    return err;
}
