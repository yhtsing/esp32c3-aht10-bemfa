# ESP32-C3 AHT10 温湿度监测（BLE 配网 + 巴法云 MQTT + 米家）

基于 **合宙 CORE ESP32-C3 核心板**（ESP32-C3，4MB Flash，无 PSRAM）的温湿度监测项目：

- IO4 / IO5 作为 I2C 连接 **AHT10** 温湿度传感器
- 同时开启 **WiFi STA + BLE（NimBLE）**，二者软件共存
- 手机通过 **BLE 配网**：只下发 WiFi 账号密码；巴法云私钥和主题固定写在 `main/app_config.h` 中
- 手机可通过 BLE 随时读取当前温度和湿度（也支持通知订阅）
- 配网成功后自动连接 WiFi，通过 **MQTT** 向巴法云推送温湿度
- 巴法云主题在 `main/app_config.h` 的 `BEMFA_DEFAULT_TOPIC` 中设置（当前为 `t0022TSXE004`，末三位 004 = 传感器设备），可同步到 **米家**，用“小爱同学”查询温湿度

---

## 1. 硬件连接

| ESP32-C3 管脚 | 连接 |
| --- | --- |
| 3.3V | AHT10 VCC |
| GND | AHT10 GND |
| IO04 | AHT10 SDA |
| IO05 | AHT10 SCL |

- AHT10 模块通常自带上拉电阻；若使用裸芯片，请在 SDA/SCL 上各加 **4.7k~10k 上拉到 3.3V**。
- 板载 LED **D4 = GPIO12**（高电平点亮）用作联网状态指示：
  - 熄灭：WiFi 已连接（拿到 IP）
  - 点亮：未配网 / WiFi 连接中 / 掉线重连中 / 连接失败
- 管脚定义参考：<https://docs.openluat.com/esp32/esp32c3/board/#_4>
- 本板 Flash 使用 **DIO 模式**（IO12/IO13 未接 Flash），已在 `sdkconfig.defaults` 中配置。

---

## 2. 编译与烧录

环境：ESP-IDF v5.2.7（项目不依赖任何在线托管组件，可离线编译）。

```powershell
# 1. 激活 ESP-IDF 环境（路径按自己的安装位置修改）
. C:\Espressif\tools\Microsoft.v5.2.7.PowerShell_profile.ps1

# 2. 进入项目目录
cd D:\TOOLS\esp32\esp32-code-test\esp32c3-mija

# 3. 选择目标芯片（首次执行）
idf.py set-target esp32c3

# 4. 编译
idf.py build

# 5. 烧录并查看日志（COM 口按实际修改）
idf.py -p COM20 flash monitor
```

退出 `monitor`：`Ctrl + ]`。

- 经典款（CH343 USB 转串口）需要先安装 CH343 驱动；简约款可直接 USB 烧录。
- 控制台默认同时输出到 **UART0**（CH343）和 **USB Serial/JTAG**（简约款直连 USB），两种板子都能看到日志。
- 4MB Flash 分区：NVS 24KB + 2MB factory 应用，剩余空间可后续扩展 OTA。

---

## 3. 巴法云配置（必读）

### 3.1 注册与创建主题

1. 打开 <https://cloud.bemfa.com> 注册并登录控制台。
2. 创建一个主题，名字与 `main/app_config.h` 中的 **`BEMFA_DEFAULT_TOPIC`** 一致（当前为 `t0022TSXE004`，可自行修改这个宏）：
   - 主题名字**最后三位是 `004`** 时，巴法云会把它识别为“传感器设备”，并自动同步到米家；
   - 主题固定写在固件里，不能通过 BLE 修改（BLE 只配 WiFi）。
3. 在控制台复制 **用户私钥**（32 位字符串），填到 `main/app_config.h` 的 **`BEMFA_DEFAULT_UID`** 宏中；它就是 MQTT 的 **ClientID**。

### 3.2 MQTT 连接参数（代码已内置）

| 参数 | 值 |
| --- | --- |
| Broker | `mqttv2.bemfa.com` |
| 端口 | `2023`（明文 TCP；TLS 为 `2024`） |
| ClientID | `BEMFA_DEFAULT_UID`（巴法云用户私钥，写在 `app_config.h`） |
| 用户名 / 密码 | 留空 |
| 发布主题 | `BEMFA_DEFAULT_TOPIC` + `/up`（当前为 `t0022TSXE004/up`；`/up` = 只更新云端数据、不推送） |
| 发布内容 | `{"t":25,"h":48}`（`t` 温度℃、`h` 湿度%，四舍五入取整） |
| 上报周期 | 5 秒 |

协议文档：

- MQTT：<https://cloud.bemfa.com/v2/docs/start/mqtt.html>
- 米家 / 传感器数据格式：<https://cloud.bemfa.com/v2/docs/start/mi.html#传感器>

### 3.3 接入米家

1. 打开米家 App →「我的」→「其他平台设备」→「添加」→ 找到「巴法」；
2. 输入巴法云账号，对应主题（如 `t0022TSXE004`）的传感器会自动同步；
3. 设备上传过数据后，即可在米家中查询温度/湿度，或对小爱同学说“小爱同学，查一下温度”。

> 传感器设备仅支持查询，不支持控制；巴法云保存的是最新一次上传的数据。

---

## 4. BLE 协议说明

设备名称：**`ESP32C3-AHT10`**（放在扫描响应包里）
广播服务 UUID：`6f1a0001-b5a3-4c9e-8f21-1a2b3c4d5e6f`（放在广播包里，手机可按服务过滤）

### 4.1 GATT 服务表

| 特征 | UUID | 属性 | 数据格式 |
| --- | --- | --- | --- |
| 配网命令 | `6f1a0002-b5a3-4c9e-8f21-1a2b3c4d5e6f` | Write / WriteNoRsp | UTF-8 JSON 文本，可分多次写入，`\n` 结尾或写完完整 JSON 自动处理 |
| 状态 | `6f1a0003-b5a3-4c9e-8f21-1a2b3c4d5e6f` | Read / Notify | `{"w":2,"m":2,"s":1}` |
| 温湿度 | `6f1a0004-b5a3-4c9e-8f21-1a2b3c4d5e6f` | Read / Notify | `25.3,48.2,1`（温度℃, 湿度%, 0/1 有效标志） |
| 事件 | `6f1a0005-b5a3-4c9e-8f21-1a2b3c4d5e6f` | Read / Notify | 短字符串，如 `WIFI_CONNECTED` |
| IP 地址 | `6f1a0006-b5a3-4c9e-8f21-1a2b3c4d5e6f` | Read | 如 `192.168.1.23` |
| 标准 ESS 服务 | `0x181A` | — | 环境感知服务 |
| 　温度 | `0x2A6E` | Read / Notify | `sint16` 小端，单位 0.01℃ |
| 　湿度 | `0x2A6F` | Read / Notify | `uint16` 小端，单位 0.01% |

> 所有通知数据都 ≤ 20 字节，默认 MTU=23 也能正常收到；配网命令支持分包，手机无需先协商 MTU。
> 状态/事件/温湿度特征均支持 **Read**，任意 BLE 调试 App（nRF Connect 等）都能直接读取。

**状态字段：**

| 字段 | 含义 | 取值 |
| --- | --- | --- |
| `w` | WiFi 状态 | 0=未连接/空闲，1=连接中，2=已连接，3=连接失败 |
| `m` | MQTT 状态 | 0=未启动，1=连接中，2=已连接，3=已断开（自动重连） |
| `s` | 传感器 | 0=暂无有效数据，1=数据有效 |

### 4.2 配网命令

向配网特征写入以下 JSON（**只配置 WiFi**；`uid`/`topic` 固定写在固件 `main/app_config.h`，不接受 BLE 修改，写入会返回 `CFG_ERR`）：

```json
{"ssid":"MyWiFi","pass":"12345678"}
```
设置 WiFi 并保存到 NVS，然后立即连接（`pass` 也可写成 `password`；开放网络 `pass` 传空字符串）。

```json
{"cmd":"connect"}
```
使用已保存配置重新连接（例如路由器重启后手动触发）。

```json
{"cmd":"clear_wifi"}
```
清除 NVS 中保存的 WiFi 并断开连接。

```json
{"cmd":"status"}
```
立即通过 Status 特征通知一次当前状态。

```json
{"cmd":"restart"}
```
保存配置并重启设备。

> 校验规则：SSID 1~32 字节；密码 0~64 字节。
> 命令解析失败或字段非法时，Event 特征会通知 `CFG_ERR`，配置不会被修改。

### 4.3 手机端怎么做

- **调试工具**：nRF Connect / LightBlue 等，按服务 UUID 过滤或直接找 `ESP32C3-AHT10`，先使能 Status / 温湿度 / Event 的 Notify，再向配网特征写 JSON。
- **现成网页工具**：用电脑 Chrome/Edge 打开 [`tools/ble_provision.html`](tools/ble_provision.html)，可以完成扫描、配网、读取温湿度、清除 WiFi 等操作（Web Bluetooth 需要蓝牙适配器；Android Chrome 也可使用）。
- **自己写 App**：按上表连接 GATT 服务，写入 JSON 命令，订阅状态/温湿度/事件通知即可。

---

## 5. 运行流程

```text
上电
 ├─ NVS 初始化、加载已保存配置
 ├─ BLE 启动并广播（手机可随时连接、读取温湿度）
 ├─ WiFi 驱动启动（STA）
 ├─ AHT10 采样任务启动：每 5 秒测量一次，更新 BLE 特征
 └─ 若 NVS 有 WiFi：自动连接
      └─ 获取 IP → 启动 MQTT（ClientID = 巴法云私钥）
           └─ 每 5 秒发布 {"t":x,"h":y}（整数）到 <BEMFA_DEFAULT_TOPIC>/up（只更新云端数据）
                └─ 巴法云 → 米家 App / 小爱同学可查询
```

手机随时可以通过 BLE 更换 WiFi，命令保存后立即按新配置重连，无需重启。修改巴法云私钥或主题需改 `main/app_config.h` 后重新编译烧录。

---

## 6. 目录结构

```text
esp32c3-mija/
├─ CMakeLists.txt
├─ partitions.csv              # NVS + 2MB factory
├─ sdkconfig.defaults          # 4MB/DIO、BLE、WiFi 共存与内存裁剪
├─ main/
│  ├─ app_config.h             # IO、周期、BLE UUID、巴法云默认私钥/主题（固件写死）
│  ├─ main.c                   # 启动流程、LED 状态、周期上报
│  ├─ drivers/aht10.c/.h       # AHT10 驱动（i2c_master）
│  └─ services/
│     ├─ config.c/.h           # NVS 配置读写
│     ├─ sensor_service.c/.h   # 5 秒周期采样任务
│     ├─ ble.c/.h              # NimBLE GATT 服务（配网 + 温湿度 + ESS）
│     ├─ wifi.c/.h             # WiFi STA 连接与重试
│     ├─ bemfa_mqtt.c/.h       # 巴法云 MQTT 客户端
│     └─ provisioning.c/.h     # BLE 命令解析、WiFi/MQTT 联动
└─ tools/ble_provision.html    # Web Bluetooth 配网/调试网页
```

---

## 7. 常见问题

**Q：搜索不到 BLE 设备？**
确认程序已烧录成功并复位；设备名应为 `ESP32C3-AHT10`。BLE 广播包里包含服务 UUID `6f1a0001-...`，可按该 UUID 过滤。

**Q：BLE 能连上，但读不到温湿度？**
看 Status 特征的 `s` 是否为 1；若为 0，检查 AHT10 接线（IO4=SDA、IO5=SCL、3.3V、GND）和上拉电阻。串口日志会打印 `AHT10 not found at 0x38`。

**Q：WiFi 一直连接失败？**
2.4GHz WiFi 才支持，ESP32-C3 不支持 5GHz。检查密码；掉线后设备会一直自动重连：前 5 秒每 1 秒重试一次，之后每 1 分钟重试一次，断线满 1 小时后改为每 1 小时重试一次。Event 特征会通知 `WIFI_CONNECTING` / `WIFI_FAILED`；手动发送 `{"cmd":"connect"}` 会重新开始快速重连。

**Q：MQTT 连不上？**
确认 `main/app_config.h` 中 `BEMFA_DEFAULT_UID` 已填入私钥、`BEMFA_DEFAULT_TOPIC` 对应的主题已在巴法云控制台创建；Broker 为 `mqttv2.bemfa.com:2023`。串口日志会打印 MQTT 错误码，Event 特征会通知 `MQTT_CONNECTED` / `MQTT_DISCONNECTED`。

**Q：米家看不到设备？**
主题必须以 `004` 结尾；米家绑定的是巴法云账号，不是设备；需要先成功上传过一次数据。传感器只支持查询，不支持控制。

**Q：内存够用吗？**
ESP32-C3 无 PSRAM。项目已裁剪 WiFi 缓冲、只保留 BLE 从机角色、关闭 BLE 5 扩展特性；日志每 60 秒打印一次 free heap，可观察余量。
