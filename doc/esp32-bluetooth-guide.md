# 从零理解这个 ESP32 固件

> 这份文档写给「没接触过 ESP32」的人。
> 读完你应该能回答三个问题：
> 1. 这块板子上到底跑着什么？
> 2. 蓝牙耳机是怎么被连上、声音是怎么进出的？
> 3. 代码里每个文件、每个关键函数在干什么？

---

## 0. 先用一句话说清楚这个项目

**ESP32 假装成一部手机，通过经典蓝牙连上你的耳机；同时它又能连 Wi-Fi，把你说的话（以后）发给 DeepSeek，再把回答读出来。**

目前已经跑通的是：

| 功能 | 状态 |
|---|---|
| 连 2.4GHz 手机热点，访问 DeepSeek HTTPS API | 已跑通 |
| 串口命令行（REPL），输入文字问 DeepSeek | 已跑通 |
| 扫描、配对、连接蓝牙耳机（HFP 免提协议） | 已跑通 |
| 耳机麦克风 → ESP32（上行语音） | 已跑通，约 16 KB/s |
| ESP32 → 耳机喇叭（下行语音） | 已实现：测试音 + 麦克风回环 |
| 把 DeepSeek 的文字转成语音播到耳机 | 还没做（下一步） |

---

## 1. 硬件和软件分别是什么

### 1.1 ESP32 是一块什么芯片

ESP32 不是「单片机 + 外挂 Wi-Fi 模块」，而是**把 Wi-Fi 和蓝牙都塞进同一块芯片**的微控制器。你可以把它理解成：

- 一个能跑 240 MHz 的小电脑；
- 自带 520 KB 左右的内部 RAM；
- 自带 2.4GHz Wi-Fi 和蓝牙射频；
- 用 Flash（你板子上是 16 MB）存程序和数据。

它和 STM32 最大的区别不是运算能力，而是**自带无线协议栈**：Wi-Fi、TCP/IP、TLS、蓝牙经典、BLE 都由芯片厂商的软件库提供，你只需要调用 API。

> 类比：STM32 像一块纯手工的木板，什么都要自己钉；ESP32 像一块已经装好 Wi-Fi 路由器和蓝牙音箱的木板，你主要是在「接线」和「配置」。

### 1.2 为什么之前那块 ESP32-S3 不行

ESP32 家族里不同型号的蓝牙能力不一样：

| 型号 | Wi-Fi | BLE（低功耗蓝牙） | 经典蓝牙（Classic） |
|---|---|---|---|
| ESP32（你现在这块） | 有 | 有 | **有** |
| ESP32-S3 | 有 | 有 | **没有** |
| ESP32-C3 / C6 | 有 | 有 | **没有** |

蓝牙耳机用的是**经典蓝牙**里的 HFP/A2DP 协议，不是 BLE。所以 S3 无论怎么写都连不上耳机——不是代码问题，是芯片里根本没有那套射频和协议栈。这就是换回原版 ESP32 的原因。

### 1.3 ESP-IDF 是什么

ESP-IDF 是乐鑫官方的开发框架，相当于 STM32 的 HAL/CubeMX，但大得多。它包含：

- **FreeRTOS**：实时操作系统，负责多任务调度；
- **Wi-Fi 协议栈**：扫描、连接、TCP/IP；
- **Bluedroid**：经典蓝牙 + BLE 协议栈；
- **mbedTLS**：HTTPS 加密；
- **esp_http_client**：HTTP 客户端；
- **各种 driver**：UART、GPIO、I2C、I2S……

你写的 `main/` 目录只是「应用层」，下面全是官方组件。

### 1.4 项目目录长什么样

```
headphone/
├── CMakeLists.txt              # 顶层构建脚本（项目名、include 路径）
├── partitions.csv              # Flash 分区表：程序放哪、NVS 放哪
├── sdkconfig.defaults          # 默认配置（menuconfig 的初始值）
├── sdkconfig                   # 你本机实际配置（含 Wi-Fi 密码/API Key，不要提交）
├── main/
│   ├── CMakeLists.txt          # 应用源文件列表
│   ├── Kconfig.projbuild       # menuconfig 里显示的自定义菜单项
│   ├── main.c                  # 开机流程 + 串口命令行
│   ├── bt_headset.c/.h         # 蓝牙耳机驱动（本次重点）
│   ├── wifi_sta.c/.h           # Wi-Fi 连接
│   ├── deepseek_client.c/.h    # 调 DeepSeek API
│   └── json_util.c/.h          # 手写的极简 JSON 解析
├── doc/                        # 文档
└── build/                      # 编译产物（可删，重新 build 会生成）
```

判断一个文件是不是「我们写的」：`main/` 下的是；其余是 ESP-IDF 官方组件，通过 `REQUIRES` 引用。

---

## 2. 开机之后发生了什么

入口在 [main.c](../main/main.c) 的 `app_main()`，顺序是：

```
上电
 │
 ├─ nvs_flash_init()
 │    初始化 NVS（一块专门存配置的小 Flash 区域）
 │    Wi-Fi 密码、蓝牙配对密钥都放在这里
 │
 ├─ print_board_info()
 │    打印 IDF 版本、Flash 大小、内存
 │
 ├─ bt_headset_init()
 │    启动蓝牙控制器 + Bluedroid + HFP AG
 │    设置设备名、设备类型（伪装成手机）、配对方式
 │
 ├─ 检查 Wi-Fi SSID / API Key 是否配置
 │
 ├─ wifi_sta_init() + wifi_sta_connect(60s)
 │    连热点，拿到 IP
 │
 ├─ deepseek_preflight()
 │    GET /models，验证 DNS + TLS + API Key
 │
 ├─ ask_and_print("用一句话介绍你自己。")
 │    问第一个问题，证明整条链路是通的
 │
 └─ repl_loop()
      串口命令行，等你输入
```

### 2.1 几个必须懂的名词

| 名词 | 大白话 |
|---|---|
| **NVS** | 芯片里一小块「断电不丢」的存储，类似 STM32 的 Flash 模拟 EEPROM。Wi-Fi 配置、蓝牙配对信息都存这里。 |
| **Task（任务）** | FreeRTOS 里的线程。每个任务有自己的栈，按优先级被调度。 |
| **Callback（回调）** | 你写一个函数交给协议栈，协议栈在合适的时候替你调用。比如「收到蓝牙数据时调用 `audio_in_cb`」。 |
| **Event group（事件组）** | 一组二进制标志位，任务可以阻塞等待某个标志被置位。Wi-Fi 拿 IP 就是用这个通知主任务的。 |
| **Semaphore（信号量）** | 任务间发信号的工具。定时器每 4 ms 给一次信号，发送任务收到就干活。 |
| **Ring buffer（环形缓冲区）** | 一个先进先出的字节队列。生产者往里塞，消费者从里取，两边速度不一致时用它缓冲。 |

---

## 3. Wi-Fi 部分

代码在 [wifi_sta.c](../main/wifi_sta.c)。ESP32 工作在 **STA 模式**（Station，客户端），也就是去连手机热点，而不是自己开热点（那是 AP 模式）。

### 3.1 为什么热点必须是 2.4GHz

ESP32 的 Wi-Fi 射频只支持 2.4GHz。手机热点如果开的是 5GHz，ESP32 根本扫不到，日志会报 `reason=201 (NO_AP_FOUND)`。解决办法：手机热点设置里选「2.4GHz 频段」。

### 3.2 为什么还要设置国家代码 `CN`

Wi-Fi 信道 1–13 里，信道 12/13 在中国可用，但 ESP-IDF 默认国家代码是 `"01"`（世界通用），只允许 1–11。手机热点如果自动选了 12/13 信道，ESP32 就会「扫不到」。

所以代码里有一行：

```c
esp_wifi_set_country_code("CN", true);
```

### 3.3 连接过程

1. `esp_netif_init()`：初始化网络接口；
2. `esp_event_loop_create_default()`：创建事件循环；
3. `esp_netif_create_default_wifi_sta()`：创建 STA 网络接口；
4. `esp_wifi_init()` / `esp_wifi_set_mode()` / `esp_wifi_set_config()`；
5. `esp_wifi_start()`；
6. `esp_wifi_connect()`；
7. 收到 `IP_EVENT_STA_GOT_IP` 事件后，把事件组的 `BIT_CONNECTED` 置位，主任务才继续往下走。

断线后会按 2s、4s、8s、16s、32s 退避重连，不会重启板子。日志里的 `reason=xxx` 会翻译成人话，比如：

- `201 NO_AP_FOUND`：扫不到这个 SSID（5GHz / 隐藏 / 信道 12-13 / 太远）；
- `AUTH_FAIL`：密码错；
- `4WAY_HANDSHAKE_TIMEOUT`：密码错或 WPA3 不兼容。

### 3.4 为什么关掉省电模式

```c
esp_wifi_set_ps(WIFI_PS_NONE);
```

Wi-Fi 默认会周期性休眠省电，但 TLS 握手和 HTTP 请求会被拖慢甚至超时。做原型阶段直接关掉，稳定优先。

---

## 4. DeepSeek 部分

代码在 [deepseek_client.c](../main/deepseek_client.c) 和 [json_util.c](../main/json_util.c)。

### 4.1 请求长什么样

就是一次 HTTPS POST：

```
POST https://api.deepseek.com/chat/completions
Authorization: Bearer sk-你的key
Content-Type: application/json

{
  "model": "deepseek-chat",
  "messages": [
    {"role": "system", "content": "你是一个简洁的语音助手"},
    {"role": "user",   "content": "你好"}
  ],
  "max_tokens": 512
}
```

返回的 JSON 里，`choices[0].message.content` 就是回答。

### 4.2 TLS 证书

HTTPS 需要验证服务器证书。代码用 `esp_crt_bundle_attach`，也就是把一份「常用根证书打包」编译进固件。这样不用手动放证书文件，代价是固件大一点。

### 4.3 为什么自己写 JSON 解析

ESP-IDF 可以引入 cJSON，但为了：

- 少一个依赖；
- 代码量小、行为可控；
- 顺便学习 JSON 转义、`\uXXXX`、代理对（surrogate pair）怎么处理；

就手写了 [json_util.c](../main/json_util.c)，只做三件事：

- `json_find_key`：在对象里找某个 key 的值；
- `json_decode_string`：把 JSON 字符串解码成 UTF-8；
- `json_get_int`：读整数。

### 4.4 串口命令行（REPL）

REPL = Read-Eval-Print Loop，读一行、执行、打印、再读。你输入普通文字，它发给 DeepSeek；输入 `/` 开头的，是本地命令。

注意一个 IDF 6 的坑：`fgets(stdin)` 在没有数据时会立刻返回 EOF，导致第一行就读不到。所以代码绕过 stdio，直接用 `uart_read_bytes()` 读 UART0。

---

## 5. 蓝牙部分（重点）

代码在 [bt_headset.c](../main/bt_headset.c)。这是整个项目最复杂、也最容易踩坑的部分。

### 5.1 经典蓝牙 vs BLE

| | 经典蓝牙（Classic / BR/EDR） | BLE（低功耗蓝牙） |
|---|---|---|
| 典型用途 | 耳机、音箱、车载、串口 | 手环、传感器、Beacon |
| 速率 | 较高，适合音频 | 低，适合小数据 |
| 本项目 | **用这个** | 不用 |

耳机走的是经典蓝牙。ESP32 上电时我们甚至主动把 BLE 那半边内存释放掉：

```c
esp_bt_controller_mem_release(ESP_BT_MODE_BLE);
```

### 5.2 角色：AG 和 HF

HFP（Hands-Free Profile，免提协议）里有两种角色：

- **AG（Audio Gateway，音频网关）**：通常是有 SIM 卡的手机，负责打电话、提供网络状态；
- **HF（Hands-Free，免提端）**：耳机、车载免提。

我们的 ESP32 扮演 **AG**，也就是「假装自己是手机」。这带来两个直接后果：

1. 耳机列表里会看到 ESP32 像一个电话设备；
2. 耳机发来的一堆 AT 命令（查信号、查电量、查运营商）必须由我们回答。

代码里还把设备类型（Class of Device）设成 Phone：

```c
cod.major = 0x02;   /* Phone */
cod.service = 0x300; /* Telephony | Audio */
```

有些耳机看到对端是「电脑」就不启用 HFP，伪装成手机能少很多麻烦。

### 5.3 HFP vs A2DP

| 协议 | 方向 | 音质 | 用途 |
|---|---|---|---|
| **HFP** | 双向 | 窄带 8 kHz（CVSD），可选宽带 16 kHz（mSBC） | 打电话、语音助手 |
| **A2DP** | 单向（手机→耳机） | 高质量立体声 | 听音乐 |

我们的目标是「麦克风 + 喇叭双向」，所以用 HFP。代价是音质只有电话级别，但做语音助手足够。

### 5.4 连接分三步

#### 第一步：发现和配对

- **Inquiry（查询）**：ESP32 主动扫周围可发现的设备，拿到地址、名称、RSSI（信号强度）；
- **Pairing（配对）**：双方交换密钥。我们的板子没有屏幕没有键盘，所以用 `Just Works`（IO Capability = None），旧式耳机则回 PIN `0000`；
- **Bonding（绑定）**：把配对密钥存进 NVS，下次不用再配对。

对应代码：

- `/bt scan` → `bt_headset_scan()` → `esp_bt_gap_start_discovery()`；
- `/bt pair N` → `bt_headset_pair()` → `esp_hf_ag_slc_connect()`（一步到位：寻呼 + SDP + RFCOMM + SLC）；
- `/bt bond N` → `bt_headset_bond()` → 只建立 ACL 并配对，之后重启耳机让它主动连回来；
- `/bt connect` → 从 NVS 里取第一个已绑定设备，主动发起 SLC。

#### 第二步：SLC（Service Level Connection，服务级连接）

SLC 是 HFP 的「控制通道」，跑在 **RFCOMM** 上（RFCOMM 可以理解成蓝牙上的串口）。建立过程中，耳机会发一串 AT 命令：

| 耳机发的 | 意思 | 我们必须调用 |
|---|---|---|
| `AT+CIND?` | 你支持哪些指标？信号、电量、通话状态？ | `esp_hf_ag_cind_response()` |
| `AT+COPS?` | 你的运营商是谁？ | `esp_hf_ag_cops_response()` |
| `AT+CLCC` | 当前有几通电话？ | `esp_hf_ag_clcc_response()` |
| `AT+CNUM` | 你的本机号码？ | `esp_hf_ag_cnum_response()` |
| `AT+CMER=...` | 打开指标上报 | `esp_hf_ag_ciev_report()` |
| 其他厂商私有 AT | 比如 `+VDBTY`、`+XAPL` | `esp_hf_ag_unknown_at_send()` |

**这是第一个大坑**：Bluedroid 的 AG 在 `BTA_AG_PARSE` 模式下**不会自己回答这些命令**，而是把事件转发给应用；应用不回，耳机就一直等，大约 5 秒后主动断开 RFCOMM（日志里是 `res: 19` 或 `res: 16`）。

我们一开始以为是 SDP 查错、信道错、Wi-Fi 干扰，折腾了很久。最后打开 RFCOMM 调试日志，看到 `PORT_ReadData()` 之后没有 `PORT_WriteData()`，才定位到「没人回 AT」。补上上面这些响应函数后，SLC 立刻到状态 3。

#### 第三步：SCO / eSCO 语音链路

SLC 通了只代表「控制通道」通了，还没有声音。要真正说话，还得建立 **SCO**（Synchronous Connection Oriented）链路，这是专门传语音的通道。

- `/bt audio on` → `esp_hf_ag_audio_connect()`；
- 成功后日志打印 `语音链路已建立 (CVSD 8 kHz, 帧 120 字节)`；
- 断开用 `/bt audio off`。

### 5.5 音频数据是怎么进出的

ESP32 支持两种音频路径：

1. **PCM/I2S 路径**：蓝牙控制器把 PCM 从 I2S 引脚送出去，外部接一个音频编解码芯片（比如 ES8311）；
2. **HCI 路径（Voice over HCI）**：PCM 通过 HCI 接口在「控制器」和「主机协议栈」之间传，主机拿到的是内存里的 PCM 数据。

我们的板子没有外接 codec，也没有 I2S 接线，所以必须用第 2 种：

```
CONFIG_BT_HFP_AUDIO_DATA_PATH_HCI=y
```

#### 上行（耳机麦克风 → ESP32）

```
耳机麦克风
   │  （空中，CVSD 编码）
   ▼
ESP32 蓝牙控制器
   │  （HCI 总线）
   ▼
Bluedroid 协议栈
   │  回调
   ▼
audio_in_cb(const uint8_t *buf, uint32_t len)
   ├─ 累加字节数，每 3 秒打印一次
   └─ 如果开了回环：bt_headset_play_pcm(buf, len/2)
```

数据格式：单声道、16 位有符号整数（int16）、8 kHz 采样。每 7.5 ms 一帧，120 字节（60 个采样点），速率约 16 KB/s。

#### 下行（ESP32 → 耳机喇叭）

```
局域网 WAV 转出的 PCM、麦克风回环或测试音
   │  写入
   ▼
s_tx_rb（4096 字节环形缓冲区）
   │  每 4 ms 检查一次是否有数据
   ▼
esp_hf_ag_outgoing_data_ready()   ← 关键！通知协议栈「有数据可取」
   │
   ▼
audio_out_cb(buf, len)   ← 协议栈来取数据
   │  按采样率供给 PCM，短帧补静音
   ▼
Bluedroid → HCI → 控制器 → 空中 → 耳机喇叭
```

**这是第二个大坑**：协议栈**不会主动来取**发送数据。你把 PCM 塞进环形缓冲区后，必须调用 `esp_hf_ag_outgoing_data_ready()` 告诉它「可以来拿了」，它才会回调 `audio_out_cb`。

我们之前只往缓冲区塞数据、没通知，所以日志里一直是「发 0 字节」，耳机自然没声音。修复方式是加了一个「泵」：

- 一个 `esp_timer` 每 4 ms 发一次信号量；
- 常驻任务在缓冲区有数据时调用 `esp_hf_ag_outgoing_data_ready()`，最后不足一帧的音频也会送出。
- 协议栈一次通知可以连续取多帧。回调按实际请求的字节数和协商的采样率计算下一帧时间，轮到下一帧前返回 0。

为什么是 4 ms / 7.5 ms 这种奇怪数字？因为蓝牙 SCO 的语音帧就是 7.5 ms 一帧，官方例程也是按这个节奏喂数据。

### 5.6 回环和测试音

为了在不接 TTS、不接音源的情况下验证「喇叭到底能不能响」，加了两个调试功能：

- `/bt tone`：生成 1 秒 440 Hz 方波，走完整条下行链路；
- `/bt loopback on`：把 `audio_in_cb` 收到的麦克风 PCM 直接塞回发送缓冲区，你对着耳机说话就能听到自己。

回环同时验证了上行和下行，是最直观的「链路通了」的证据。

### 5.7 关键函数一览

| 函数 | 作用 |
|---|---|
| `bt_headset_init()` | 初始化控制器、Bluedroid、HFP AG；设置设备名、CoD、配对方式、可发现模式 |
| `gap_cb()` | 处理扫描结果、配对、认证、链路模式变化 |
| `hf_cb()` | 处理 HFP 连接状态、音频状态、AT 命令响应、音量事件 |
| `audio_in_cb()` | 耳机麦克风数据到达；统计字节、可选回环 |
| `audio_out_cb()` | 协议栈来取播放数据；从环形缓冲区取，不够补静音 |
| `tx_timer_cb()` / `tx_task()` | 每 4 ms 泵一次，通知协议栈取数据 |
| `bt_headset_scan()` | 阻塞式扫描，结果存进 `s_devs[]` |
| `bt_headset_pair()` | 主动连接指定设备并建立 SLC |
| `bt_headset_bond()` | 只配对不建 SLC，等耳机自己连回来 |
| `bt_headset_audio_open()` | 建立 SCO 语音链路 |
| `bt_headset_play_pcm()` | 把 PCM 放进发送环形缓冲区 |
| `bt_headset_play_tone()` | 生成 440 Hz 测试音 |
| `bt_headset_set_loopback()` | 开关麦克风回环 |

---

## 6. 编译、烧录、看日志

### 6.1 先激活 ESP-IDF 环境

这台机器上 IDF 是用 EIM 装的，**不要**用 `export.sh`，用：

```bash
. ~/.espressif/tools/activate_idf_v6.1.1.sh
```

激活成功后，`idf.py` 才可用。

### 6.2 配置 Wi-Fi 和 API Key

```bash
idf.py menuconfig
```

进入 `DeepSeek prototype` 菜单，填：

- `Wi-Fi SSID`：手机热点名（必须是 2.4GHz）；
- `Wi-Fi password`；
- `DeepSeek API key`：`sk-...`；
- 可选：`Bluetooth name advertised to the headset`（默认 `ESP32-Audio`）；
- 可选：`Open the voice link automatically after HFP connects`（默认关闭）。

保存退出后，配置写进 `sdkconfig`。

### 6.3 编译和烧录

```bash
idf.py build
idf.py -p /dev/ttyACM0 flash monitor
```

串口名按你电脑实际显示选：`/dev/ttyACM0` 或 `/dev/ttyUSB0`。

`monitor` 里退出是 **Ctrl + ]**（不是 Ctrl+C）。

### 6.4 正常启动应该看到什么

```
I (xxx) app: ESP-IDF v6.1.1
I (xxx) app: flash: 16384 KB (16 MB)
I (xxx) bt: 蓝牙已启动，名称 "ESP32-Audio"
I (xxx) wifi: 扫描到 N 个 AP:
I (xxx) wifi: connected with 你的热点, ...
I (xxx) wifi: got ip: 10.x.x.x
I (xxx) app: preflight OK (TLS + auth)
I (xxx) app: A (xxxx ms): ...
```

看到 `preflight OK` 就说明 Wi-Fi + TLS + API Key 全部正常。

---

## 7. REPL 命令速查

| 命令 | 作用 | 预期结果 |
|---|---|---|
| `/help` | 显示帮助 | 命令列表 |
| `/bt` 或 `/bt status` | 蓝牙状态 | SLC/音频状态、收发字节、协议栈计数 |
| `/bt scan` | 扫描 10 秒 | 列出附近设备编号、地址、名称、RSSI |
| `/bt list` | 再列一次上次扫描结果 | 同上 |
| `/bt pair N` | 连接第 N 个设备并建立 SLC | 日志出现 `HFP 状态 3`、`服务级连接已建立` |
| `/bt bond N` | 只配对，不建 SLC | 配对成功后重启耳机，让它主动连回来 |
| `/bt connect` | 连接 NVS 里已配对的第一个设备 | 主动发起 SLC |
| `/bt audio on` | 建立语音链路 | `语音链路已建立 (CVSD 8 kHz, 帧 120 字节)` |
| `/bt audio off` | 断开语音链路 | `语音链路已断开` |
| `/bt tone` | 播 1 秒 440 Hz 测试音 | 耳机「嘀——」；`/bt stats` 的「发」开始增长 |
| `/bt loopback on` | 麦克风回环 | 对着耳机说话能听到自己 |
| `/bt loopback off` | 关闭回环 | 停止回放 |
| `/bt stats` | 只看字节数 | 麦克风/播放累计字节 |
| `/play URL` | 从局域网 GET 一段 WAV | 已建立语音链路的耳机播放该文件 |
| `/tts 文本` | 向配置的 LAN TTS URL 提交 JSON | 耳机播放接口返回的 WAV |
| `/asr [URL]` | 录制耳机麦克风并分块上传至局域网 | 按空格结束，串口显示识别文字 |
| `/wifi off` | 关闭 Wi-Fi | 蓝牙独占射频，排查干扰用 |
| `/wifi on` | 重新打开 Wi-Fi | 自动重连热点 |
| `/quit` | 退出 REPL | 程序继续运行，不再读串口 |

其他任何不带 `/` 的文字，都会作为问题发给 DeepSeek。

### 7.1 推荐的第一次测试顺序

```
/bt scan
/bt pair 1
/bt audio on
/bt tone
/bt stats
/bt loopback on
（对着耳机说话）
/bt loopback off
```

如果 `/bt stats` 里「发」在增长但听不到声音，先调大耳机音量（日志里耳机会自报音量，之前只报到 3/15）。

---

## 8. 日志怎么读

ESP-IDF 的日志格式：

```
I (475928) BT_HCI: hci cmd send: sniff: hdl 0x81, intv(400 800)
│    │        │
│    │        └─ TAG，哪个模块打的
│    └─ 开机后的毫秒数
└─ 级别：E 错误、W 警告、I 信息、D 调试、V 详细
```

我们自己代码的 TAG 是 `bt`、`app`、`wifi`、`deepseek`；`BT_*` 开头的是蓝牙协议栈。

### 8.1 那条红字到底是什么

```
W (475928) BT_HCI: hci cmd send: sniff: hdl 0x81, intv(400 800)
W (475948) BT_HCI: hcif mode change: hdl 0x81, mode 0, intv 0, status 0x24
E (475948) BT_APPL: bta_dm_pm_btm_status hci_status=36
```

翻译：

1. 协议栈空闲时想省电，请求把链路切到 **sniff** 模式（每 400–800 个时隙醒一次）；
2. 控制器回复：`mode 0`（仍是 active），`status 0x24`；
3. `0x24` 十进制是 36，含义是 **LMP Response Timeout**——耳机在超时内没回应这次 sniff 协商；
4. BTA 把这次失败按 error 级别记了一笔，然后清掉该设备的 sniff 标记，不再重试。

结论：**无害**。链路留在 active 模式，反而正是语音需要的状态；不影响 SLC/SCO，也不影响声音。

### 8.2 其他常见黄字

| 日志 | 含义 | 要不要管 |
|---|---|---|
| `BTM Remote does not support 3-EDR eSCO` | 耳机只支持 2-EV3，协议栈自动降级 | 不用 |
| `未知 AT: +VDBTY=...` | 耳机发来的厂商私有 AT（电量等） | 不用，已回空响应 |
| `未知 AT: +XAPL=...` / `+IPHONEACCEV=...` | 苹果配件相关 AT | 不用 |
| `BT_RFCOMM: PORT_ReadData()` | AT 通道读写流水账 | 已降到 WARN，不再刷屏 |

---

## 9. 每个文件负责什么

| 文件 | 职责 | 你可以从这里改什么 |
|---|---|---|
| [main.c](../main/main.c) | 开机流程、串口 REPL、命令分发 | 加新命令、改启动顺序 |
| [bt_headset.c](../main/bt_headset.c) | 蓝牙初始化、扫描、配对、HFP 事件、音频收发 | 改设备名、回环、测试音、音量 |
| [bt_headset.h](../main/bt_headset.h) | 蓝牙驱动的对外接口 | 看有哪些能力可调 |
| [wifi_sta.c](../main/wifi_sta.c) | Wi-Fi STA 连接、扫描打印、断线重连 | 改重连策略、加静态 IP |
| [deepseek_client.c](../main/deepseek_client.c) | HTTPS 请求 DeepSeek、解析回答 | 改模型、system prompt、超时 |
| [json_util.c](../main/json_util.c) | 极简 JSON 解析 | 学 JSON 转义/UTF-8 |
| [Kconfig.projbuild](../main/Kconfig.projbuild) | menuconfig 菜单定义 | 加新的配置项 |
| [sdkconfig.defaults](../sdkconfig.defaults) | 默认编译配置 | 改 Flash、分区、蓝牙开关 |
| [partitions.csv](../partitions.csv) | Flash 分区 | 调 app/NVS 大小 |

---

## 10. 名词表

| 缩写 | 全称 | 一句话解释 |
|---|---|---|
| **AG** | Audio Gateway | 音频网关，通常是手机；本项目里是 ESP32 |
| **HF** | Hands-Free | 免提端，通常是耳机/车载 |
| **HFP** | Hands-Free Profile | 蓝牙免提协议，双向电话音质 |
| **A2DP** | Advanced Audio Distribution Profile | 蓝牙高质量音乐协议，单向 |
| **AVRCP** | Audio/Video Remote Control Profile | 蓝牙播放控制（暂停/下一首） |
| **SLC** | Service Level Connection | HFP 的控制通道，跑 AT 命令 |
| **SCO** | Synchronous Connection Oriented | 蓝牙同步语音通道 |
| **eSCO** | extended SCO | 增强版 SCO，支持重传 |
| **RFCOMM** | - | 蓝牙上的「串口」，SLC 的载体 |
| **HCI** | Host Controller Interface | 主机协议栈与蓝牙控制器之间的接口 |
| **CVSD** | Continuous Variable Slope Delta | 窄带语音编码，8 kHz |
| **mSBC** | modified SBC | 宽带语音编码，16 kHz |
| **NVS** | Non-Volatile Storage | 断电不丢的键值存储 |
| **STA** | Station | Wi-Fi 客户端模式 |
| **AP** | Access Point | Wi-Fi 热点模式 |
| **RSSI** | Received Signal Strength Indicator | 信号强度，单位 dBm，越接近 0 越强 |
| **TLS** | Transport Layer Security | HTTPS 的加密层 |
| **REPL** | Read-Eval-Print Loop | 交互式命令行 |
| **CoD** | Class of Device | 蓝牙设备类型标识，决定对方把你当手机还是电脑 |

---

## 11. 这次清理掉了什么

按「没人用、会误导」的标准删了这些：

| 删掉的东西 | 原因 |
|---|---|
| `s_hfp_state` | 只赋值、从不读取 |
| `bt_headset_set_mic_cb()` 及回调类型 | 没有任何调用者；麦克风数据目前只用于统计和回环 |
| `bt_headset_loopback()` | 只声明/定义，没有调用者 |
| `wifi_sta_is_connected()` 和 `s_connected` | 没有调用者 |
| `BIT_FAILED` | 从未被置位，等待它的分支是死逻辑 |
| `bt_headset.c` 里的 `<stdlib.h>`、`esp_bt_device.h` | 没有用到 |
| `main.c` 里的 `freertos/task.h` | 没有用到 |
| PSRAM 未检测到的 WARNING | 这块板子本来就没有 PSRAM，每次开机吓人一跳 |

保留的东西都是「现在就在用」或「对外接口」：扫描、配对、bond、SLC、SCO、播放、回环、测试音、状态查询。

---

## 12. 下一步可以做什么

按难度从低到高：

1. **改测试音**：把 440 Hz 方波换成一段旋律，熟悉 `bt_headset_play_pcm()`。
2. **录音到 Flash/TF 卡**：在 `audio_in_cb` 里把 PCM 写进文件，验证上行音质。
3. **ESP-TTS 播报**：把 DeepSeek 的回答用本地 TTS 合成 PCM，再 `bt_headset_play_pcm()` 播到耳机。
4. **云端 ASR**：把麦克风 PCM 上传到语音识别服务，接上 DeepSeek，形成「说 → 答 → 说」的闭环。
5. **A2DP Source**：如果以后想放音乐而不是打电话，需要换成 A2DP 协议（ESP32 支持 A2DP Source）。
6. **音量控制**：`esp_hf_ag_volume_control()` 可以主动设置耳机扬声器音量。
7. **电量上报**：把电池 ADC 读数通过 `esp_hf_ag_ciev_report()` 报给耳机。

---

## 13. 遇到问题先看这里

| 现象 | 最可能的原因 | 怎么办 |
|---|---|---|
| Wi-Fi 一直 `NO_AP_FOUND` | 热点是 5GHz / 信道 12-13 / SSID 写错 | 手机热点切 2.4GHz；看启动时的 AP 扫描列表 |
| `preflight http 401` | API Key 错/欠费 | 重新填 key |
| 扫描不到耳机 | 耳机没进配对模式 | 长按耳机配对键，再 `/bt scan` |
| `/bt pair` 后 5 秒断开，`res: 19` | AT 命令没人回 / 协议栈状态异常 | 看是否有 `AT+CIND?` 日志和对应响应 |
| SLC 建了但 `/bt audio on` 失败 | 耳机不支持 eSCO 或链路忙 | 重试；关 Wi-Fi 排除共存干扰 |
| `/bt stats` 收在涨、发为 0 | 发送泵没启动 / 帧大小未知 | 看是否有 `帧 xxx 字节` 日志 |
| 发在涨但没声音 | 耳机音量太低 / 耳机没切到通话模式 | 调大音量；重新 `/bt audio off/on` |
| 回环有延迟 | SCO 缓冲 + 环形缓冲区 | 正常，几十毫秒；不是故障 |

---

## 14. 一张总图

```
                    ┌──────────────────────────── ESP32 ────────────────────────────┐
                    │                                                                │
  手机热点 ◄──Wi-Fi──┤ wifi_sta.c ──► deepseek_client.c ──HTTPS──► api.deepseek.com  │
                    │      │                                                         │
                    │      └──► main.c: REPL（串口输入/输出）                        │
                    │                                                                │
                    │ bt_headset.c                                                   │
   耳机 ◄──经典蓝牙──┤   GAP：扫描/配对/绑定                                          │
        （HFP）      │   HFP AG：SLC（AT 命令） + SCO（语音）                         │
                    │        │                                                       │
                    │        ├─ audio_in_cb  ◄── HCI ◄── 控制器 ◄── 耳机麦克风        │
                    │        │      ├─ 统计字节                                       │
                    │        │      └─ 回环 ──► s_tx_rb                              │
                    │        │                                                       │
                    │        └─ audio_out_cb ◄── esp_hf_ag_outgoing_data_ready()     │
                    │               ▲                 ▲                              │
                    │               │           tx_task（每 4 ms）                    │
                    │               └── s_tx_rb ◄── bt_headset_play_pcm()/测试音     │
                    └────────────────────────────────────────────────────────────────┘
```

看懂这张图，就看懂了整个项目的数据流。
