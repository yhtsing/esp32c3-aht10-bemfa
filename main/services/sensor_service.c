/*
 * sensor_service.c - AHT10 周期采样任务实现
 * ============================================================================
 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "app_config.h"
#include "aht10.h"
#include "ble.h"
#include "sensor_service.h"

static const char *TAG = "sensor";

static portMUX_TYPE s_snapshot_lock = portMUX_INITIALIZER_UNLOCKED;
static sensor_snapshot_t s_snapshot;    /* 受 s_snapshot_lock 保护 */

/* 更新快照并通知 BLE */
static void publish_sample(float temp, float hum, bool valid)
{
    sensor_snapshot_t snap;
    taskENTER_CRITICAL(&s_snapshot_lock);
    if (valid) {
        s_snapshot.temperature = temp;
        s_snapshot.humidity = hum;
        s_snapshot.timestamp_ms = esp_timer_get_time() / 1000;
    }
    s_snapshot.valid = valid;
    snap = s_snapshot;
    taskEXIT_CRITICAL(&s_snapshot_lock);

    /* 更新 BLE 特征值并向已订阅的手机发送通知（未连接时为空操作） */
    ble_sensor_update(snap.temperature, snap.humidity, snap.valid);
}

static void sensor_task(void *arg)
{
    (void)arg;

    bool aht_ready = false;
    bool was_valid = false;
    int fail_count = 0;

    ESP_LOGI(TAG, "sensor task started (period=%d ms)", SENSOR_SAMPLE_PERIOD_MS);

    while (1) {
        float temp = 0.0f;
        float hum = 0.0f;
        esp_err_t err = ESP_ERR_INVALID_STATE;

        if (!aht_ready) {
            /* 传感器未就绪（刚上电或上次失败）：尝试初始化 */
            if (aht10_init() == ESP_OK) {
                aht_ready = true;
                fail_count = 0;
            }
        }

        if (aht_ready) {
            err = aht10_read(&temp, &hum);
            if (err == ESP_OK) {
                publish_sample(temp, hum, true);
                if (!was_valid) {
                    ESP_LOGI(TAG, "AHT10 reading: %.1f C, %.1f %%RH", temp, hum);
                } else {
                    ESP_LOGD(TAG, "AHT10 reading: %.1f C, %.1f %%RH", temp, hum);
                }
                was_valid = true;
                fail_count = 0;
            } else {
                /* 读取失败：标记未就绪，下个周期重新初始化 */
                aht_ready = false;
                if (was_valid) {
                    was_valid = false;
                    publish_sample(temp, hum, false);
                }
            }
        }

        if (err != ESP_OK) {
            fail_count++;
            /* 避免传感器未接时每 2 秒刷屏：第一次和之后每 15 次打印一条 */
            if (fail_count == 1 || (fail_count % 15) == 0) {
                ESP_LOGW(TAG, "sensor not ready (fail #%d): %s",
                         fail_count, esp_err_to_name(err));
            }
            /* 让快照的 valid 保持 false，BLE 读取时 ok 标志为 0 */
            if (fail_count == 1) {
                publish_sample(0.0f, 0.0f, false);
            }
        }

        vTaskDelay(pdMS_TO_TICKS(SENSOR_SAMPLE_PERIOD_MS));
    }
}

void sensor_service_start(void)
{
    memset(&s_snapshot, 0, sizeof(s_snapshot));
    BaseType_t ok = xTaskCreate(sensor_task, "sensor_task", 3072, NULL, 4, NULL);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "failed to create sensor task");
    }
}

bool sensor_service_get(sensor_snapshot_t *out)
{
    if (out == NULL) {
        return false;
    }
    taskENTER_CRITICAL(&s_snapshot_lock);
    *out = s_snapshot;
    taskEXIT_CRITICAL(&s_snapshot_lock);
    return out->timestamp_ms > 0;
}
