/*
 * ble.c - BLE 配网 + 温湿度读取服务实现（NimBLE GATT Server）
 * ============================================================================
 * 设计要点：
 *   1. 广播包只放 Flags + 128 位自定义服务 UUID（21 字节），扫描响应包放设备名，
 *      这样手机按服务 UUID 过滤即可发现设备（Web Bluetooth 也依赖广播里的 UUID）。
 *   2. 配网命令支持分包写入：每次写入的字节追加到 512 字节缓冲区，
 *      遇到 '\n' 或凑齐一个完整 JSON（括号配对且不在字符串内）就交给上层。
 *      因此默认 MTU=23（每包 20 字节）也能下发 ssid + 密码 + 私钥 + 主题。
 *   3. 所有通知数据都 <= 20 字节，不依赖 MTU 协商；读取特征同样只有很短的数据。
 *   4. 所有 BLE 回调运行在 NimBLE host 任务里，回调内只做拷贝/格式化和入队，
 *      耗时操作（NVS 写入、WiFi 连接等）交给 provisioning 任务处理。
 * ============================================================================
 */
#include <stdio.h>
#include <string.h>
#include <math.h>

#include "esp_log.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/ble_hs_id.h"
#include "host/ble_hs_mbuf.h"
#include "host/ble_gatt.h"
#include "host/ble_uuid.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#include "app_config.h"
#include "ble.h"

static const char *TAG = "ble";

/* ===========================================================================
 * 128 位 UUID 定义（BLE_UUID128_INIT 按小端逆序填写）
 * 标准写法：6f1a000X-b5a3-4c9e-8f21-1a2b3c4d5e6f
 * =========================================================================== */
#define CUSTOM_UUID_BYTES(x) \
    0x6f, 0x5e, 0x4d, 0x3c, 0x2b, 0x1a, 0x21, 0x8f, \
    0x9e, 0x4c, 0xa3, 0xb5, (x), 0x00, 0x1a, 0x6f

static const ble_uuid128_t s_svc_uuid     = BLE_UUID128_INIT(CUSTOM_UUID_BYTES(0x01));
static const ble_uuid128_t s_chr_prov    = BLE_UUID128_INIT(CUSTOM_UUID_BYTES(0x02));
static const ble_uuid128_t s_chr_status  = BLE_UUID128_INIT(CUSTOM_UUID_BYTES(0x03));
static const ble_uuid128_t s_chr_sensor  = BLE_UUID128_INIT(CUSTOM_UUID_BYTES(0x04));
static const ble_uuid128_t s_chr_event   = BLE_UUID128_INIT(CUSTOM_UUID_BYTES(0x05));
static const ble_uuid128_t s_chr_ip      = BLE_UUID128_INIT(CUSTOM_UUID_BYTES(0x06));

/* 标准环境感知服务（Environmental Sensing Service, 0x181A） */
static const ble_uuid16_t s_ess_svc_uuid  = BLE_UUID16_INIT(0x181A);
static const ble_uuid16_t s_ess_temp_uuid = BLE_UUID16_INIT(0x2A6E); /* Temperature, sint16, 0.01℃ */
static const ble_uuid16_t s_ess_hum_uuid  = BLE_UUID16_INIT(0x2A6F); /* Humidity, uint16, 0.01% */

/* 特征值句柄（注册时由协议栈回写） */
static uint16_t s_h_prov;
static uint16_t s_h_status;
static uint16_t s_h_sensor;
static uint16_t s_h_event;
static uint16_t s_h_ip;
static uint16_t s_h_temp;
static uint16_t s_h_hum;

/* 模块状态 */
static bool s_running;
static uint8_t s_own_addr_type;
static volatile uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;

/* 缓存的业务数据 */
static volatile int s_wifi_state = 0;
static volatile int s_mqtt_state = 0;
static volatile float s_temperature;
static volatile float s_humidity;
static volatile bool s_sensor_valid;
static char s_ip[24] = { 0 };
static char s_event[21] = { 0 };

/* 配网命令接收 */
static ble_prov_rx_cb_t s_prov_rx_cb;
static char s_write_buf[BLE_PROV_MAX_CMD_LEN];
static uint16_t s_write_len;

static void start_advertising(void);
static int gap_event_handler(struct ble_gap_event *event, void *arg);

/* ===========================================================================
 * 第一部分：数据格式化与通知
 * =========================================================================== */

static int format_status(char *buf, size_t size)
{
    return snprintf(buf, size, "{\"w\":%d,\"m\":%d,\"s\":%d}",
                    (int)s_wifi_state, (int)s_mqtt_state, s_sensor_valid ? 1 : 0);
}

static int format_sensor(char *buf, size_t size)
{
    return snprintf(buf, size, "%.1f,%.1f,%d",
                    (double)s_temperature, (double)s_humidity, s_sensor_valid ? 1 : 0);
}

/* 向已连接的手机发送通知；未连接或未订阅时静默忽略 */
static void notify_chr(uint16_t val_handle, const void *data, uint16_t len)
{
    if (!s_running || s_conn_handle == BLE_HS_CONN_HANDLE_NONE || val_handle == 0) {
        return;
    }
    struct os_mbuf *om = ble_hs_mbuf_from_flat(data, len);
    if (om == NULL) {
        return;
    }
    /* 注意：无论成功失败，ble_gatts_notify_custom 都会释放 om */
    int rc = ble_gatts_notify_custom(s_conn_handle, val_handle, om);
    if (rc != 0) {
        /* 最常见原因是手机没有开启该特征的通知（CCCD 未写 0x0001） */
        ESP_LOGV(TAG, "notify handle=%u failed rc=%d", val_handle, rc);
    }
}

static void notify_status(void)
{
    char buf[32];
    int n = format_status(buf, sizeof(buf));
    if (n > 0) {
        notify_chr(s_h_status, buf, (uint16_t)n);
    }
}

static void notify_sensor(void)
{
    char buf[32];
    int n = format_sensor(buf, sizeof(buf));
    if (n > 0) {
        notify_chr(s_h_sensor, buf, (uint16_t)n);
    }

    /* 标准 ESS 特征：小端字节序 */
    int16_t t100 = (int16_t)lroundf((double)s_temperature * 100.0);
    uint16_t h100 = (uint16_t)lroundf((double)s_humidity * 100.0);
    if (h100 > 10000) {
        h100 = 10000;
    }
    if (t100 < -4000) {
        t100 = -4000;
    } else if (t100 > 8500) {
        t100 = 8500;
    }
    uint8_t tb[2] = { (uint8_t)(t100 & 0xFF), (uint8_t)(((uint16_t)t100 >> 8) & 0xFF) };
    uint8_t hb[2] = { (uint8_t)(h100 & 0xFF), (uint8_t)((h100 >> 8) & 0xFF) };
    notify_chr(s_h_temp, tb, sizeof(tb));
    notify_chr(s_h_hum, hb, sizeof(hb));
}

/* ===========================================================================
 * 第二部分：GATT 特征访问回调
 * =========================================================================== */

static int append_om(struct ble_gatt_access_ctxt *ctxt, const void *data, size_t len)
{
    int rc = os_mbuf_append(ctxt->om, data, len);
    return rc == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

/* 判断写缓冲区里是否已经是一个完整 JSON（括号配对完成且不在字符串中） */
static bool write_buf_complete(void)
{
    int depth = 0;
    bool in_str = false;
    bool esc = false;
    bool complete = false;
    for (uint16_t i = 0; i < s_write_len; i++) {
        char c = s_write_buf[i];
        if (in_str) {
            if (esc) {
                esc = false;
            } else if (c == '\\') {
                esc = true;
            } else if (c == '"') {
                in_str = false;
            }
        } else if (c == '"') {
            in_str = true;
        } else if (c == '{') {
            depth++;
        } else if (c == '}') {
            depth--;
            if (depth == 0) {
                complete = true;
            }
        }
    }
    return complete && !in_str && depth == 0;
}

static void prov_dispatch(void)
{
    if (s_write_len == 0) {
        return;
    }
    s_write_buf[s_write_len] = '\0';
    if (s_prov_rx_cb != NULL) {
        /* 回调内部会把数据拷贝到队列，返回后即可安全清空缓冲区 */
        s_prov_rx_cb(s_write_buf);
    } else {
        ESP_LOGW(TAG, "prov rx callback not set, drop: %s", s_write_buf);
    }
    s_write_len = 0;
    s_write_buf[0] = '\0';
}

/* 配网写特征：可一次写入完整 JSON，也可按 20 字节分包写入，末尾加 '\n' 或不加均可 */
static int prov_write_access(uint16_t conn_handle, uint16_t attr_handle,
                             struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    uint16_t total = OS_MBUF_PKTLEN(ctxt->om);
    uint16_t off = 0;
    uint8_t chunk[32];
    while (off < total) {
        uint16_t n = total - off;
        if (n > sizeof(chunk)) {
            n = sizeof(chunk);
        }
        if (os_mbuf_copydata(ctxt->om, off, n, chunk) != 0) {
            return BLE_ATT_ERR_UNLIKELY;
        }
        for (uint16_t i = 0; i < n; i++) {
            char c = (char)chunk[i];
            if (c == '\r') {
                continue;
            }
            if (c == '\n') {
                prov_dispatch();
                continue;
            }
            if (s_write_len < sizeof(s_write_buf) - 1) {
                s_write_buf[s_write_len++] = c;
                s_write_buf[s_write_len] = '\0';
            } else {
                /* 超过最大长度：丢弃本次内容，等待下一条命令 */
                ESP_LOGW(TAG, "provisioning command too long, dropped");
                s_write_len = 0;
                s_write_buf[0] = '\0';
            }
        }
        off += n;
    }

    /* 单包/多包写完整个 JSON 但没带换行符：检测到完整 JSON 也立即处理 */
    if (s_write_len > 0 && s_write_buf[s_write_len - 1] == '}' && write_buf_complete()) {
        prov_dispatch();
    }
    return 0;
}

static int status_access(uint16_t conn_handle, uint16_t attr_handle,
                         struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    char buf[32];
    int n = format_status(buf, sizeof(buf));
    return append_om(ctxt, buf, (size_t)n);
}

static int sensor_access(uint16_t conn_handle, uint16_t attr_handle,
                         struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    char buf[32];
    int n = format_sensor(buf, sizeof(buf));
    return append_om(ctxt, buf, (size_t)n);
}

static int event_access(uint16_t conn_handle, uint16_t attr_handle,
                        struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    return append_om(ctxt, s_event, strlen(s_event));
}

static int ip_access(uint16_t conn_handle, uint16_t attr_handle,
                     struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    return append_om(ctxt, s_ip, strlen(s_ip));
}

static int ess_temp_access(uint16_t conn_handle, uint16_t attr_handle,
                           struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    int16_t t100 = (int16_t)lroundf((double)s_temperature * 100.0);
    uint8_t tb[2] = { (uint8_t)(t100 & 0xFF), (uint8_t)(((uint16_t)t100 >> 8) & 0xFF) };
    return append_om(ctxt, tb, sizeof(tb));
}

static int ess_hum_access(uint16_t conn_handle, uint16_t attr_handle,
                          struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    float h = s_humidity;
    if (h < 0.0f) {
        h = 0.0f;
    } else if (h > 100.0f) {
        h = 100.0f;
    }
    uint16_t h100 = (uint16_t)lroundf((double)h * 100.0);
    uint8_t hb[2] = { (uint8_t)(h100 & 0xFF), (uint8_t)((h100 >> 8) & 0xFF) };
    return append_om(ctxt, hb, sizeof(hb));
}

/* ===========================================================================
 * 第三部分：GATT 服务表
 * =========================================================================== */
static const struct ble_gatt_svc_def gatt_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &s_svc_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = &s_chr_prov.u,
                .access_cb = prov_write_access,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
                .val_handle = &s_h_prov,
            },
            {
                .uuid = &s_chr_status.u,
                .access_cb = status_access,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
                .val_handle = &s_h_status,
            },
            {
                .uuid = &s_chr_sensor.u,
                .access_cb = sensor_access,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
                .val_handle = &s_h_sensor,
            },
            {
                .uuid = &s_chr_event.u,
                .access_cb = event_access,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
                .val_handle = &s_h_event,
            },
            {
                .uuid = &s_chr_ip.u,
                .access_cb = ip_access,
                .flags = BLE_GATT_CHR_F_READ,
                .val_handle = &s_h_ip,
            },
            { 0 },
        },
    },
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &s_ess_svc_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = &s_ess_temp_uuid.u,
                .access_cb = ess_temp_access,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
                .val_handle = &s_h_temp,
            },
            {
                .uuid = &s_ess_hum_uuid.u,
                .access_cb = ess_hum_access,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
                .val_handle = &s_h_hum,
            },
            { 0 },
        },
    },
    { 0 },
};

/* ===========================================================================
 * 第四部分：广播与 GAP 事件
 * =========================================================================== */

static void start_advertising(void)
{
    /* 广播包：Flags + 128 位自定义服务 UUID（3 + 18 = 21 字节） */
    struct ble_hs_adv_fields fields = { 0 };
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.uuids128 = &s_svc_uuid;
    fields.num_uuids128 = 1;
    fields.uuids128_is_complete = 1;

    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_gap_adv_set_fields failed: %d", rc);
        return;
    }

    /* 扫描响应包：完整设备名 */
    const char *name = ble_svc_gap_device_name();
    struct ble_hs_adv_fields rsp_fields = { 0 };
    rsp_fields.name = (uint8_t *)name;
    rsp_fields.name_len = (uint8_t)strlen(name);
    rsp_fields.name_is_complete = 1;

    rc = ble_gap_adv_rsp_set_fields(&rsp_fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_gap_adv_rsp_set_fields failed: %d", rc);
        return;
    }

    struct ble_gap_adv_params params = { 0 };
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    params.itvl_min = BLE_GAP_ADV_ITVL_MS(200);
    params.itvl_max = BLE_GAP_ADV_ITVL_MS(250);

    rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER, &params,
                           gap_event_handler, NULL);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGE(TAG, "ble_gap_adv_start failed: %d", rc);
        return;
    }
    ESP_LOGI(TAG, "advertising as \"%s\"", name);
}

static int gap_event_handler(struct ble_gap_event *event, void *arg)
{
    (void)arg;

    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            s_conn_handle = event->connect.conn_handle;
            ESP_LOGI(TAG, "phone connected (handle=%d)", event->connect.conn_handle);
        } else {
            ESP_LOGW(TAG, "connect failed (status=%d), restart advertising",
                     event->connect.status);
            start_advertising();
        }
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "phone disconnected (reason=%d)", event->disconnect.reason);
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        /* 清理上一次连接可能残留的半条配网命令 */
        s_write_len = 0;
        s_write_buf[0] = '\0';
        start_advertising();
        return 0;

    case BLE_GAP_EVENT_ADV_COMPLETE:
        start_advertising();
        return 0;

    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "MTU updated: %d", event->mtu.value);
        return 0;

    case BLE_GAP_EVENT_SUBSCRIBE:
        ESP_LOGI(TAG, "subscribe handle=%u notify=%d",
                 event->subscribe.attr_handle, event->subscribe.cur_notify);
        return 0;

    default:
        return 0;
    }
}

/* ===========================================================================
 * 第五部分：NimBLE Host 回调与初始化
 * =========================================================================== */

static void on_stack_reset(int reason)
{
    ESP_LOGW(TAG, "nimble stack reset, reason=%d", reason);
}

static void on_stack_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_hs_util_ensure_addr failed: %d", rc);
        return;
    }
    rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_hs_id_infer_auto failed: %d", rc);
        return;
    }
    start_advertising();
}

static void nimble_host_task(void *param)
{
    (void)param;
    ESP_LOGI(TAG, "nimble host task started");
    nimble_port_run();
    nimble_port_freertos_deinit();
}

esp_err_t ble_init(void)
{
    if (s_running) {
        return ESP_OK;
    }

    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init failed: %s", esp_err_to_name(err));
        return err;
    }

    ble_svc_gap_init();
    ble_svc_gatt_init();

    int rc = ble_gatts_count_cfg(gatt_svcs);
    if (rc == 0) {
        rc = ble_gatts_add_svcs(gatt_svcs);
    }
    if (rc != 0) {
        ESP_LOGE(TAG, "register GATT services failed: %d", rc);
        nimble_port_deinit();
        return ESP_FAIL;
    }

    ble_svc_gap_device_name_set(BLE_DEVICE_NAME);

    ble_hs_cfg.reset_cb = on_stack_reset;
    ble_hs_cfg.sync_cb = on_stack_sync;

    nimble_port_freertos_init(nimble_host_task);

    s_running = true;
    ESP_LOGI(TAG, "BLE started, device name \"%s\"", BLE_DEVICE_NAME);
    return ESP_OK;
}

/* ===========================================================================
 * 第六部分：对外数据更新接口
 * =========================================================================== */

void ble_set_prov_rx_cb(ble_prov_rx_cb_t cb)
{
    s_prov_rx_cb = cb;
}

void ble_sensor_update(float temperature, float humidity, bool valid)
{
    bool valid_changed = (s_sensor_valid != valid);
    s_temperature = temperature;
    s_humidity = humidity;
    s_sensor_valid = valid;

    if (!s_running) {
        return;
    }
    notify_sensor();
    if (valid_changed) {
        notify_status();
    }
}

void ble_set_conn_state(int wifi_state, int mqtt_state)
{
    bool changed = (s_wifi_state != wifi_state) || (s_mqtt_state != mqtt_state);
    s_wifi_state = wifi_state;
    s_mqtt_state = mqtt_state;
    if (changed && s_running) {
        notify_status();
    }
}

void ble_ip_update(const char *ip)
{
    if (ip == NULL) {
        ip = "";
    }
    strlcpy(s_ip, ip, sizeof(s_ip));
}

void ble_notify_event(const char *event)
{
    if (event == NULL) {
        return;
    }
    strlcpy(s_event, event, sizeof(s_event));
    if (!s_running) {
        return;
    }
    notify_chr(s_h_event, s_event, (uint16_t)strlen(s_event));
}

void ble_status_refresh(void)
{
    if (s_running) {
        notify_status();
    }
}

bool ble_is_connected(void)
{
    return s_running && s_conn_handle != BLE_HS_CONN_HANDLE_NONE;
}
