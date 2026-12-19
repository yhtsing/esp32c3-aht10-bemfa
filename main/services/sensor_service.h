/*
 * sensor_service.h - AHT10 周期采样任务
 * ============================================================================
 * 后台任务每 SENSOR_SAMPLE_PERIOD_MS 读取一次 AHT10：
 *   - 把最新温湿度缓存到快照（供 BLE 读取、MQTT 推送使用）
 *   - 每次采样成功后调用 ble_sensor_update() 更新 BLE 特征并通知已订阅的手机
 * 采样任务独立运行，避免在 BLE 回调里阻塞 90ms 等待 AHT10 测量。
 * ============================================================================
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    float temperature;      /* 摄氏度 */
    float humidity;         /* 相对湿度 % */
    bool valid;             /* 最近一次采样是否成功 */
    int64_t timestamp_ms;   /* 最近一次成功采样的时间（esp_timer 毫秒） */
} sensor_snapshot_t;

/* 创建并启动采样任务（需在 BLE 初始化之后调用） */
void sensor_service_start(void);

/* 获取最新传感器快照的拷贝（线程安全）；返回是否曾经采样成功过 */
bool sensor_service_get(sensor_snapshot_t *out);
