/*
 * main.c - ESP32-C3 AHT10 温湿度监测 + BLE 配网 + 巴法云 MQTT（米家）
 * ============================================================================
 * 功能总览：
 *   1. IO4/IO5 I2C 连接 AHT10，传感器任务每 2 秒采样一次温湿度
 *   2. BLE（NimBLE）对外提供配网与温湿度读取服务，手机可随时读取温湿度
 *   3. 手机通过 BLE 下发 WiFi 账号密码 + 巴法云私钥/主题，保存到 NVS
 *   4. 配网成功后连接 WiFi，获取 IP 后连接 mqttv2.bemfa.com:2023
 *   5. 每 5 秒向默认主题/up 发布 {"t":25,"h":48}（/up=只更新云端，不推送），米家可作为传感器查询
 *   6. 板载 LED D4(GPIO12)：WiFi 已连接时熄灭；未配网 / 连接中 / 重连中 / 失败时点亮
 * ============================================================================
 */
#include <stdio.h>

#include "esp_log.h"
#include "esp_err.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "app_config.h"
#include "provisioning.h"
#include "sensor_service.h"
#include "wifi.h"
#include "bemfa_mqtt.h"

static const char *TAG = "main";

/* 初始化 NVS：版本不兼容或空间不足时擦除重建 */
static esp_err_t nvs_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    return err;
}

static void led_init(void)
{
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << STATUS_LED_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
    gpio_set_level(STATUS_LED_GPIO, !STATUS_LED_ACTIVE_LEVEL); /* 默认熄灭 */
}

static void led_set(bool on)
{
    gpio_set_level(STATUS_LED_GPIO, on ? STATUS_LED_ACTIVE_LEVEL : !STATUS_LED_ACTIVE_LEVEL);
}

void app_main(void)
{
    ESP_LOGI(TAG, "==========================================================");
    ESP_LOGI(TAG, " ESP32-C3 AHT10 + BLE Provisioning + Bemfa MQTT (MI)");
    ESP_LOGI(TAG, " I2C: SDA=IO%d SCL=IO%d  BLE: %s",
             AHT10_I2C_SDA_GPIO, AHT10_I2C_SCL_GPIO, BLE_DEVICE_NAME);
    ESP_LOGI(TAG, "==========================================================");

    ESP_ERROR_CHECK(nvs_init());
    led_init();

    esp_err_t err = provisioning_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "provisioning_init failed: %s", esp_err_to_name(err));
    }

    /* 传感器采样任务（独立于 BLE 协议栈任务，读取 AHT10 的 90ms 等待不会阻塞 BLE） */
    sensor_service_start();

    int64_t last_publish_us = 0;
    int64_t last_heap_log_us = 0;

    while (1) {
        int64_t now_us = esp_timer_get_time();

        /* ---------------- LED 状态指示 ---------------- */
        /* WiFi 已连接：熄灭；未连接/重连中/失败/未配网：点亮 */
        led_set(!wifi_is_connected());

        /* ---------------- 周期性 MQTT 上报温湿度 ---------------- */
        if (now_us - last_publish_us >= (int64_t)MQTT_PUBLISH_PERIOD_MS * 1000) {
            last_publish_us = now_us;
            sensor_snapshot_t snap;
            if (sensor_service_get(&snap) && snap.valid) {
                if (bemfa_mqtt_is_connected()) {
                    bemfa_mqtt_publish_sensor(snap.temperature, snap.humidity);
                }
            }
        }

        /* ---------------- 每 60 秒打印一次内存占用，便于观察 BLE+WiFi 余量 ---------------- */
        if (now_us - last_heap_log_us >= 60LL * 1000 * 1000) {
            last_heap_log_us = now_us;
            ESP_LOGI(TAG, "heap: free=%u bytes, min_free=%u bytes, wifi=%d mqtt=%d",
                     (unsigned)esp_get_free_heap_size(),
                     (unsigned)esp_get_minimum_free_heap_size(),
                     (int)wifi_get_state(), (int)bemfa_mqtt_get_state());
        }

        vTaskDelay(pdMS_TO_TICKS(50));
    }
}
