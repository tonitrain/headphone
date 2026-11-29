# 从 STM32 到 ESP32：把 headphone 工程真正读懂

> 写给"只会 STM32 裸机/HAL，想彻底搞懂这套 ESP-IDF 工程"的人。
> 以本仓库代码为教材，每个模块按「概念对照 → 代码走读 → 动手实验 → 自测」组织。

---

## 0. 先建立正确的心智模型

**STM32 项目的典型形态：**

```text
上电 → 启动文件 → SystemInit → main()
     → HAL_Init / 外设初始化
     → while (1) { 业务逻辑 }        ← 一切都在你的循环里
            ↑ 中断打断
```

**ESP-IDF 项目的实际形态：**

```text
上电 → ROM Bootloader（芯片内部固件，改不了）
     → 二级 Bootloader（你编译出的 bootloader.bin）
     → 读分区表 → 加载 app
     → 启动 FreeRTOS → 创建 main 任务 → 调用 app_main()
     → 你的代码只是众多任务中的一个
            ↑ Wi-Fi / lwIP / TLS / 事件循环 都在别的任务里跑
```

三个根本差异：

1. **不是 `main()`，是 `app_main()`**：它运行在一个 FreeRTOS 任务里，函数返回后该任务即被删除。
2. **不是主循环轮询，是任务 + 事件**：Wi-Fi 连上没有、IP 拿到没有，都通过事件回调通知你。
3. **不是单个工程，是组件拼装**：Wi-Fi、TLS、HTTP 都是 IDF 自带组件，你在 `CMakeLists.txt` 里声明"我要用"即可。

### STM32 ↔ ESP-IDF 对照表

| STM32 | ESP32 / ESP-IDF | 本工程位置 |
|---|---|---|
| Keil / CubeIDE 工程 | CMake + ninja，`idf.py` 驱动 | 根 `CMakeLists.txt`、`main/CMakeLists.txt` |
| CubeMX 图形配置 | `idf.py menuconfig` + `Kconfig` | `main/Kconfig.projbuild` |
| 配置写进 `main.h` 宏 | 配置写进 `sdkconfig`，生成 `sdkconfig.h` | `sdkconfig`、`sdkconfig.defaults` |
| 链接脚本 `.ld` 决定内存布局 | 分区表决定 Flash 布局 | `partitions.csv` |
| `main()` + `while(1)` | `app_main()` + FreeRTOS 任务/事件 | `main/main.c` |
| `HAL_Delay()` | `vTaskDelay()` | `wifi_sta.c` 重连退避 |
| EXTI 外部中断 | `esp_event` 事件回调（**软件事件，不是中断**） | `wifi_event_handler()` |
| 片内 Flash 擦写模拟 EEPROM | NVS 键值存储 | `nvs_flash_init()` |
| ST-Link + STM32CubeProgrammer | esptool（串口/USB-JTAG） | `idf.py flash` |
| 外挂 ESP8266 跑 AT 指令 / ENC28J60+LwIP | 片内 Wi-Fi + lwIP + 事件驱动 | `wifi_sta.c` |
| 手动移植 mbedTLS | 组件化，证书包内置 | `esp_crt_bundle_attach` |
| `printf` 重定向到 UART | `ESP_LOGI/W/E` + UART0 控制台 | `main.c`、`deepseek_client.c` |

---

## 1. 学习路线总览

| 模块 | 主题 | 对应代码 | 建议时间 | 验收标准 |
|---|---|---|---|---|
| 1 | 工程结构与构建系统 | `CMakeLists.txt`、`Kconfig.projbuild`、`sdkconfig` | 半天 | 能说清一个 `CONFIG_` 宏从哪来、怎么改 |
| 2 | 启动流程与烧录 | `partitions.csv`、烧录命令 | 半天 | 能解释 0x1000 / 0x8000 / 0x10000 分别是什么 |
| 3 | FreeRTOS 与事件模型 | `main.c`、`wifi_sta.c` | 1 天 | 能画出 app_main → 事件回调 → 事件组的时序 |
| 4 | Wi-Fi 与网络栈 | `wifi_sta.c` | 1 天 | 能自己改 SSID/重连策略并解释日志 |
| 5 | HTTPS / TLS / HTTP 客户端 | `deepseek_client.c` | 1 天 | 能独立加一个新的 HTTPS GET 请求 |
| 6 | 手写 JSON 解析器 | `json_util.c` | 1 天 | 能讲清"定位 + 解码"两阶段设计 |
| 7 | 串口交互与可观测性 | `main.c` REPL | 半天 | 能给 REPL 加一条 `/heap` 命令 |

推荐节奏：每天 1 个模块，晚上用自测题检查；看不懂的地方直接问，不要跳。

---

## 2. 模块一：工程结构与构建系统

### 2.1 概念

- ESP-IDF 的构建单位是**组件（component）**，不是"文件夹里的 .c"。
- `main/CMakeLists.txt` 里的 `idf_component_register(...)` 相当于告诉构建系统：
  - `SRCS`：编译哪些 .c
  - `INCLUDE_DIRS`：头文件目录（类似 STM32 里的 Include Paths）
  - `REQUIRES`：依赖哪些组件（类似手动加 lib + inc，但由工具链自动解析）
- `Kconfig.projbuild` 定义 menuconfig 菜单项；每个 `config XXX` 会生成宏 `CONFIG_XXX` 到 `build/config/sdkconfig.h`。
- `sdkconfig` 是**当前生效**的配置（含明文密钥，已 gitignore）；`sdkconfig.defaults` 是"出厂默认值"，新生成 sdkconfig 时套用。

### 2.2 代码走读

根 `CMakeLists.txt` 只有三行有效内容：

```cmake
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(headphone)
```

`project()` 会自动扫描 `components/`、`main/` 并组织构建。

`main/CMakeLists.txt`：

```cmake
idf_component_register(
    SRCS "main.c" "wifi_sta.c" "deepseek_client.c" "json_util.c"
    INCLUDE_DIRS "."
    REQUIRES esp_http_client mbedtls esp_wifi esp_netif esp_event nvs_flash spi_flash esp_timer esp_driver_uart
)
```

`REQUIRES` 列表就是"我用到了哪些官方组件"：`esp_http_client` 内部又依赖 `lwip`、`mbedtls`，不用你手动声明。

`Kconfig.projbuild` 定义了一个 "DeepSeek prototype" 菜单，里面是 SSID、密码、API Key、模型名等。改法：`idf.py menuconfig` → DeepSeek prototype。

### 2.3 动手实验

```sh
idf.py menuconfig                       # 改 Max response tokens 为 300
grep DEEPSEEK_MAX_TOKENS sdkconfig      # 看到 300
idf.py build                            # 重新编译
grep DEEPSEEK_MAX_TOKENS build/config/sdkconfig.h
```

最后一条命令让你亲眼看到"menuconfig → sdkconfig → sdkconfig.h 宏"的链路。

### 2.4 自测

1. 删掉 `REQUIRES` 里的 `esp_http_client` 会怎样？为什么？
2. `sdkconfig` 和 `sdkconfig.defaults` 各在什么时候被读取？
3. 为什么 `idf.py set-target` 前必须备份 `sdkconfig`？

---

## 3. 模块二：启动流程与烧录

### 3.1 ESP32 的启动链

```text
ROM Bootloader（芯片掩膜，不可改）
   ↓ 读 strapping 引脚，决定从 Flash 启动
二级 Bootloader（0x1000）
   ↓ 初始化 Flash/PSRAM/时钟，读分区表（0x8000）
应用（0x10000）
   ↓ 初始化堆、启动 FreeRTOS、创建 main 任务
app_main()
```

与 STM32 的关键区别：

- STM32 整片固件一个 bin，Flash 起始地址固定，中断向量表在 0x08000000。
- ESP32 固件被拆成 **bootloader.bin + partition-table.bin + app.bin** 三段，分别烧到不同偏移。
- 芯片不同，bootloader 偏移不同：

| 芯片 | bootloader | 分区表 | app |
|---|---|---|---|
| ESP32（经典版） | 0x1000 | 0x8000 | 0x10000 |
| ESP32-S3 | 0x0 | 0x8000 | 0x10000 |

这就是烧录命令里 `0x1000 bootloader/bootloader.bin` 的来历。

### 3.2 分区表

`partitions.csv` 当前内容：

```csv
# Name,   Type, SubType, Offset,   Size,     Flags
nvs,      data, nvs,     0x9000,   0x6000,
phy_init, data, phy,     0xf000,   0x1000,
factory,  app,  factory, 0x10000,  0x400000,
```

- `nvs`：键值存储，Wi-Fi 驱动存校准数据，也适合存用户配置。
- `phy_init`：RF 校准数据。
- `factory`：应用分区。**4MB Flash 板必须改成 `0x300000`**，否则分区表超出 Flash。

### 3.3 烧录

```sh
idf.py -p /dev/ttyACM0 erase-flash     # 换芯片后建议整片擦一次
idf.py -p /dev/ttyACM0 flash monitor
```

- `erase-flash`：清掉旧芯片留下的 bootloader/NVS/分区表。
- `monitor`：串口日志，`Ctrl+]` 退出。
- 板载 USB 转串口芯片决定端口名：CH340/CP210x → `/dev/ttyUSB0`，CH343 → `/dev/ttyACM0`。

### 3.4 自测

1. 为什么 app 不烧到 0x0，而是 0x10000？
2. NVS 分区被擦掉后，设备会有什么表现？
3. `idf.py erase-flash` 和 `idf.py fullclean` 清的是同一个东西吗？

---

## 4. 模块三：FreeRTOS 与事件模型（本工程的核心）

### 4.1 app_main 是什么

ESP-IDF 启动到最后会创建一个叫 `main` 的任务执行 `app_main()`。
栈大小由 `CONFIG_ESP_MAIN_TASK_STACK_SIZE=16384` 决定（TLS 握手需要深栈）。
**`app_main()` 返回 = 这个任务结束**，所以本工程末尾是一个 REPL 死循环。

### 4.2 STM32 思维迁移

| STM32 裸机 | FreeRTOS | 本工程用法 |
|---|---|---|
| `while(1)` 主循环 | 任务函数里的 `for(;;)` | `repl_loop()` |
| 标志位 + 轮询 | 事件组 `xEventGroupWaitBits`（阻塞等待，不占 CPU） | `wifi_sta_connect()` |
| `HAL_Delay` | `vTaskDelay`（让出 CPU） | 重连退避 |
| 中断回调 | **不是中断**：`esp_event` 在事件循环任务里串行分发 | `wifi_event_handler()` |
| 中断里不能干重活 | 事件回调里也**不该阻塞** | 见 4.4 的问题 |

### 4.3 连接时序

```text
app_main
  ├─ wifi_sta_init()
  │    ├─ esp_netif_init / event_loop_create_default
  │    ├─ esp_wifi_init / set_mode / set_config / start
  │    └─ esp_wifi_connect()            ← 发起连接后立即返回
  └─ wifi_sta_connect(60000)
       └─ xEventGroupWaitBits(BIT_CONNECTED)   ← 阻塞等待

（另一个任务）事件循环
  ├─ WIFI_EVENT_STA_DISCONNECTED → 清标志、算退避、延迟、重连
  └─ IP_EVENT_STA_GOT_IP          → 打印 IP、置位 BIT_CONNECTED
```

### 4.4 像工程师一样挑问题

- `BIT_FAILED` 定义了但从未被置位，`wifi_sta_connect()` 的 `ESP_FAIL` 分支永远走不到——它是"预留接口"。
- `WIFI_EVENT_STA_DISCONNECTED` 回调里调用 `vTaskDelay()`，**会阻塞整个默认事件循环**（其他事件也被推迟）。更规范的写法是：回调里只发通知/开一次性定时器，重连动作放到别的任务执行。

### 4.5 动手实验

1. 在 `print_board_info()` 后加 `vTaskList()` 打印所有任务（需开 `CONFIG_FREERTOS_USE_TRACE_FACILITY` 和 `CONFIG_FREERTOS_VTASKLIST_INCLUDE_COREID`）。
2. 把退避公式 `1000u << s_retry` 改掉，观察日志里的重连间隔。

### 4.6 自测

1. 为什么 `esp_wifi_connect()` 之后不能马上读 IP？
2. 事件回调运行在哪个任务？在里面 `vTaskDelay(30s)` 会发生什么？
3. 如果 `app_main` 只调用一次 `ask_and_print()` 然后 return，设备会怎样？

---

## 5. 模块四：Wi-Fi 与网络栈

### 5.1 分层

```text
你的代码 (wifi_sta.c)
   ↓
esp_wifi（Wi-Fi 驱动 API）
   ↓
esp_netif（把 Wi-Fi 接口接到 lwIP，处理 DHCP）
   ↓
lwIP（TCP/IP 协议栈）
   ↓
Wi-Fi 硬件
```

STM32 上做同样的事，你要么外挂 ESP8266 发 AT 指令，要么 ENC28J60 + 自己移植 LwIP；这里是片内一体，且**事件驱动**。

### 5.2 STA 初始化九步（`wifi_sta_init`）

1. `esp_netif_init()`：初始化网络接口层
2. `esp_event_loop_create_default()`：创建默认事件循环
3. `esp_netif_create_default_wifi_sta()`：创建 STA 网卡并绑定 lwIP/DHCP
4. `esp_wifi_init()`：初始化 Wi-Fi 驱动
5. `esp_wifi_set_country_code("CN", true)`：允许 1–13 信道（"01" 世界安全模式只有 1–11）
6. 注册 `WIFI_EVENT` / `IP_EVENT` 回调
7. `esp_wifi_set_mode(WIFI_MODE_STA)` + `esp_wifi_set_config()`
8. `esp_wifi_set_ps(WIFI_PS_NONE)`：关 modem sleep，降低 TLS 握手延迟（费电）
9. `esp_wifi_start()` → `esp_wifi_connect()`

### 5.3 关键配置

- `threshold.authmode = WIFI_AUTH_WPA2_PSK`：AP 安全性低于 WPA2 就不连。
- `pmf_cfg.capable = true, required = false`：兼容 WPA3 的 PMF。
- 扫描 `esp_wifi_scan_start(&cfg, true)`：第二个参数 `true` = 阻塞直到扫完。
- 重连：`s_retry` 递增，`1000 << s_retry` 毫秒 → 2/4/8/16/32 秒，最多 5 次。

### 5.4 日志怎么看

- `NO_AP_FOUND` → 热点是 5GHz / 隐藏 / 信道 12–13 / 太远
- `AUTH_FAIL`、`4WAY_HANDSHAKE_TIMEOUT` → 密码错或 WPA3 不兼容
- `BEACON_TIMEOUT` → 信号弱或 AP 掉线

### 5.5 自测

1. 为什么必须先 `esp_netif_init` 再 `esp_wifi_init`？
2. `IP_EVENT_STA_GOT_IP` 和 `WIFI_EVENT_STA_CONNECTED` 的区别是什么？（提示：DHCP）
3. 手机热点开 5GHz 时，日志会是什么？为什么扫描结果里看不到？

---

## 6. 模块五：HTTPS / TLS / HTTP 客户端

### 6.1 TLS 在干什么（简化）

```text
1. TCP 三次握手
2. TLS 握手：ClientHello / ServerHello
   - 服务器出示证书链
   - 客户端用内置根证书验证（ESP 的证书包）
   - 协商出对称会话密钥
3. 之后的 HTTP 报文用对称加密传输
```

`esp_crt_bundle_attach` 表示使用 IDF 内置根证书包（`CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_FULL`），所以你不需要手动存 `.pem`。

### 6.2 esp_http_client 生命周期

```c
client = esp_http_client_init(&cfg);      // 配置 URL/timeout/证书
esp_http_client_set_header(client, ...);  // 加头部
esp_http_client_open(client, body_len);   // 建立 TCP + TLS
esp_http_client_write(client, ...);       // 发请求体（POST）
esp_http_client_fetch_headers(client);    // 读响应头
esp_http_client_get_status_code(client);  // 200 / 401 / ...
esp_http_client_read(client, ...);        // 循环读 body 直到返回 0
esp_http_client_cleanup(client);          // 释放
```

`deepseek_preflight()` 就是 GET `/models`，只验证 DNS/TLS/鉴权，不解析内容。

### 6.3 本工程的两个设计点

- **请求体**：`build_request_body()` 先 `snprintf(NULL, 0, ...)` 算长度，再分配；上限 16 KB。
- **响应体**：`read_body()` 从 2 KB 起倍增 `realloc`，上限 256 KB；超限截断。
- **栈**：TLS 握手在调用任务（main 任务）栈上执行，所以 `CONFIG_ESP_MAIN_TASK_STACK_SIZE=16384`。

### 6.4 错误定位顺序

1. `esp_err_t` 非 0 → 网络层问题（DNS、TCP、TLS），看 `esp_err_to_name()`。
2. HTTP 状态码非 200 → 应用层问题（Key 无效、欠费、模型名错）。
3. 200 但解析失败 → 响应格式问题（看 `choices[0].message.content` 是否存在）。

### 6.5 自测

1. 为什么 `esp_http_client_open()` 需要传 `body_len`，而 GET 传 0？
2. `fetch_headers()` 的返回值是什么？和 `get_status_code()` 的区别？
3. API Key 目前放在哪里？如果固件被读出会有什么后果？正式产品该怎么改？

---

## 7. 模块六：手写 JSON 解析器（`json_util.c`）

### 7.1 为什么不用 cJSON

- cJSON 要建整棵 DOM 树，响应 4 KB 也要几十上百次 malloc；
- 本工程只关心少数几个字段，**扫描定位 + 按需解码**更省 RAM 和代码体积；
- 代价是只实现了需要的子集（不能遍历任意结构）。

### 7.2 两阶段设计

**阶段一：定位**（返回原始字符串里的指针，不复制内容）

- `skip_ws`：跳过空白
- `skip_string`：从 `"` 开始，处理 `\"` 等转义，返回结束引号之后
- `skip_value`：字符串/对象/数组/标量都能整段跳过；对象和数组用**括号深度**匹配
- `json_find_key`：只遍历当前对象的**直接成员**，找到 key 后返回"值的起点"指针

**阶段二：解码**（只有真正需要内容时才做）

- `json_decode_string`：处理 `\n` `\t` `\"` 等转义、`\uXXXX`、UTF-16 代理对 → UTF-8
- `json_get_int`：`strtol` 读数字

### 7.3 调用示例（`deepseek_client.c`）

```c
const char *choices = json_find_key(resp, "choices");   // 指向 '['
const char *message = json_find_key(choices + 1, "message");  // 跳过 '['
const char *content = json_find_key(message, "content");      // 指向 '"'
json_decode_string(content, reply, reply_len, NULL);          // 解码到 reply
```

### 7.4 风险点（进阶练习）

- `json_find_key(resp, "error")` 假设 `error` 的值是对象；如果是字符串就解析不出 message。
- `choices` 可能是空数组，`choices + 1` 会指向 `]`，`json_find_key` 返回 NULL——代码已处理，但要能看出来。
- 深度计数只统计同种括号，混合嵌套靠字符串跳过保证不误判——可以用测试用例验证。

### 7.5 自测

1. `json_find_key` 返回的指针指向什么？调用者为什么必须自己解码？
2. 字符串内容里出现 `}` 会不会让 `skip_value` 提前结束？为什么？
3. 手写一个 JSON：`{"a":{"b":"x\"y"}}`，跟踪 `json_find_key(p,"a")` 的每一步指针。

---

## 8. 模块七：串口 REPL 与可观测性

### 8.1 控制台

- UART0，115200 8N1；`ESP_LOGx` 默认输出到 UART0。
- ESP32 经典版控制台引脚：**GPIO1 (TX) / GPIO3 (RX)**；S3 是 GPIO43/44。
- `idf.py monitor` 的 `Ctrl+]` 退出。

### 8.2 为什么不用 `fgets(stdin)`

IDF 6 的 stdio 层在没有数据时 `fgets(stdin)` 直接返回 EOF，会杀死 REPL。所以代码直接装 UART 驱动，用 `uart_read_bytes(UART_NUM_0, &ch, 1, timeout)` 逐字节读。

### 8.3 read_line 的三个细节

1. 遇 `\r`/`\n` 结束；空行忽略（吞掉 CRLF 里的 CR）。
2. 退格 `0x7f/0x08` 按 **UTF-8 多字节字符** 整体删除（`(buf[len] & 0xC0) == 0x80` 判断续字节）。
3. 忽略其他控制字符。

### 8.4 内存诊断

`print_board_info()` 用 `heap_caps_get_*` 分别看 PSRAM 和内部 RAM；`ask_and_print()` 在内部堆低于 20 KB 时告警——这是判断"会不会 OOM"的第一手数据。

### 8.5 动手实验

给 REPL 加一条命令：

```c
if (strcmp(line, "/heap") == 0) {
    printf("internal free: %u\n", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    continue;
}
```

### 8.6 自测

1. `uart_read_bytes` 的超时参数为 200 ms 时，`read_line` 的行为是什么？
2. 为什么日志用 `ESP_LOGI(TAG, ...)` 而不是 `printf`？
3. 内部 RAM 快耗尽时，最可能先失败的是哪一步？

---

## 9. 常用命令速查

```sh
. ~/.espressif/tools/activate_idf_v6.1.1.sh   # 每个新终端激活环境
idf.py set-target esp32                       # 切换目标芯片（会删 sdkconfig + build）
idf.py menuconfig                             # 图形化配置
idf.py build                                  # 编译
idf.py -p /dev/ttyACM0 flash                  # 烧录
idf.py -p /dev/ttyACM0 monitor                # 串口日志（Ctrl+] 退出）
idf.py -p /dev/ttyACM0 flash monitor          # 烧录后直接看日志
idf.py erase-flash                            # 整片擦除
idf.py size / size-components                 # 查看 Flash/RAM 占用
python -m esptool --chip esp32 -p /dev/ttyACM0 flash_id   # 查芯片和 Flash 容量
```

## 10. 推荐外部资料

- ESP-IDF 编程指南（与版本对应）：<https://docs.espressif.com/projects/esp-idf/zh_CN/latest/esp32/>
- FreeRTOS 官方书《Mastering the FreeRTOS Real Time Kernel》
- lwIP / mbedTLS 只需理解分层，不必读源码
- 本仓库 `README.md`（当前状态）与 `doc/wearable-prototype-handoff.md`（方案背景）

---

## 11. 两周计划（建议）

| 天 | 内容 | 产出 |
|---|---|---|
| 1 | 模块 1 + 2 | 能独立编译、擦除、烧录，讲清分区和偏移 |
| 2 | 模块 3 | 画出连接时序图，指出代码里的两个问题 |
| 3 | 模块 4 | 改 SSID / 重连参数，用日志解释每一次失败原因 |
| 4 | 模块 5 | 加一个 GET 请求打印服务器时间或模型列表 |
| 5 | 模块 6 | 给 json_util 写 5 个边界测试用例 |
| 6 | 模块 7 | 给 REPL 加 `/heap`、`/quit` 之外的命令 |
| 7 | 复盘 | 用自己的话写一页"这个工程怎么跑起来的" |
| 8–14 | 扩展 | 接 I2S 麦克风 / TF 卡 / TTS，按 `doc/wearable-prototype-handoff.md` 推进 |

---

## 12. 学习时的三条纪律

1. **每行代码都能说出"它在哪个任务/哪个上下文里执行"**——这是从裸机转向 RTOS 最关键的一步。
2. **先看日志再改代码**——`ESP_LOGE` 的错误码比猜快十倍。
3. **改动一次只动一个变量**——尤其是 Wi-Fi 和 TLS，同时改两处会无法归因。
