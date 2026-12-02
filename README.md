# ESP32 · DeepSeek 联网 + 蓝牙耳机原型

验证智能穿戴设备的两条核心链路：**Wi-Fi → HTTPS → DeepSeek 对话**，以及
**经典蓝牙 HFP → 耳机麦克风 / 喇叭**。
麦克风回环和测试音已经在实物上跑通。固件也支持通过 Wi-Fi 播放局域网 Irodori 服务生成的 WAV，操作见第 4.2 节。

> 想从零理解代码，读 [doc/esp32-bluetooth-guide.md](doc/esp32-bluetooth-guide.md)。

## 当前状态

**已在实物板上跑通**（ESP32-D0WD-V3，16 MB Flash，ESP-IDF v6.1.1）：

| 项目 | 结果 |
|---|---|
| 芯片 | ESP32-D0WD-V3 (rev v3.1)，无 PSRAM |
| Wi-Fi 连接 | 2.4 GHz 手机热点，WPA2 |
| TLS + 鉴权 | `GET /models` → 200 |
| 对话请求 | `POST /chat/completions` → 200，端到端约 5 秒 |
| 蓝牙 HFP | SLC 已建立，SCO 语音链路 CVSD 8 kHz |
| 麦克风上行 | 约 16 KB/s，累计计数正常 |
| 喇叭下行 | 1 秒测试音、麦克风回环 |
| 应用体积 | 约 1.47 MB / 4 MB 分区 |

固件支持局域网 WAV 播放和中文语音识别，两项都待耳机实物联调。TF 卡、摄像头和 A2DP 音乐仍在计划中。

> 原型阶段 `deepseek_client.c` 直接持有 API Key。接入正式后端后改为设备向后端认证、Key 只存在服务端。

---

## 1. 硬件与环境

- **开发板**：ESP32（ESP32-D0WD-V3，16 MB Flash，无 PSRAM）
  - **必须有经典蓝牙**。ESP32-S3 / C3 / C6 只有 BLE，连不了 HFP 耳机。
- **串口**：`/dev/ttyACM0` 或 `/dev/ttyUSB0`（按实际），115200 8N1
- **控制台**：UART0（ESP32 上是 GPIO1 TX / GPIO3 RX）
- **ESP-IDF**：v6.1.1（EIM 安装）

激活环境（每个新终端一次，**不是** `esp-idf/export.sh`）：

```sh
. ~/.espressif/tools/activate_idf_v6.1.1.sh
```

串口权限（当前用户不在 `dialout` 组时需要）：

```sh
sudo usermod -aG dialout $USER      # 之后重新登录
# 或者临时：sudo chmod 666 /dev/ttyUSB0
```

---

## 2. 目录结构

```
.
├── CMakeLists.txt
├── partitions.csv              4 MB app 分区，给后续 TTS 模型留空间
├── sdkconfig.defaults          16 MB Flash / 经典蓝牙 + HFP AG / 证书包 / 主任务栈
├── sdkconfig                   实际配置（含明文 Key，已 gitignore，勿提交）
├── server/asr_server.py         局域网中文转写服务
├── doc/
│   ├── wearable-prototype-handoff.md   整体方案交接文档
│   └── esp32-bluetooth-guide.md        从零理解本固件（Wi-Fi/蓝牙/音频）
└── main/
    ├── main.c                  启动流程 + 串口 REPL
    ├── bt_headset.c/.h         经典蓝牙 HFP AG、扫描/配对、音频收发
    ├── asr_client.c/.h         录制耳机麦克风、分块上传、打印识别结果
    ├── wav_player.c/.h         HTTP 获取 WAV、混为单声道、重采样到 HFP
    ├── wifi_sta.c/.h           STA 连接、开机扫描、指数退避重连
    ├── deepseek_client.c/.h    HTTPS、Bearer 鉴权、请求/响应解析
    ├── json_util.c/.h          极简 JSON 读取（不依赖 cJSON）
    └── Kconfig.projbuild       SSID / 密码 / Key / 蓝牙名 等配置项
```

启动后初始化 NVS、蓝牙和 Wi-Fi，随后进入串口 REPL。配置了 DeepSeek Key 时，固件会在进入 REPL 前执行鉴权和首问。

---

## 3. 快速开始

### 3.1 配置

```sh
cd ~/Project/MCU/headphone
# 目标已经是 esp32，不需要再 set-target
idf.py menuconfig
```

进入 **`DeepSeek prototype`** 菜单：

| 配置项 | 默认值 | 说明 |
|---|---|---|
| `Wi-Fi SSID` | `change-me` | 手机热点名，**必须 2.4 GHz** |
| `Wi-Fi password` | 空 | |
| `Wi-Fi scan on boot` | 开 | 开机打印周围所有 AP，排错用 |
| `DeepSeek API key` | 空 | 仅用于云端对话，留空可直接使用局域网音频 |
| `LAN TTS URL` | 空 | `/tts` 使用的完整 POST 地址，按实际服务填写 |
| `LAN TTS HTTP timeout` | 120000 ms | 等待局域网服务器生成语音或返回数据的超时 |
| `LAN ASR URL` | 空 | `/asr` 的默认地址，也可在串口临时指定 |
| `Chat completions URL` | `https://api.deepseek.com/chat/completions` | |
| `Model name` | `deepseek-chat` | 可改 `deepseek-reasoner` |
| `System prompt` | 空 | 留空则用内置中文提示词（要求两句话内回答） |
| `Max response tokens` | 512 | 回复被截断就调大 |
| `HTTP timeout` | 60000 ms | |
| `Enable serial REPL` | 开 | 关掉则只跑一次首问 |

配置写入 `sdkconfig`（**明文**，已在 `.gitignore`）。

### 3.2 编译烧录

```sh
idf.py build
idf.py -p /dev/ttyACM0 flash monitor   # 按实际串口改
```

烧录 + 监控一条命令搞定。退出 monitor：**`Ctrl+]`**（`Ctrl+C` 没用，它被转发给板子）。

---

## 4. 交互方式

烧录后等 Wi-Fi 连上、首问回答完，会出现：

```
=== 输入问题后回车发送给 DeepSeek（Ctrl+] 退出 monitor）===
> _
```

**直接打字，回车发送**。中文直接输入（终端支持 UTF-8 即可）：

```
> 用三句话讲讲 ESP32-S3 的 PSRAM 有什么用
I (41200) app: Q: 用三句话讲讲 ESP32-S3 的 PSRAM 有什么用
I (44800) deepseek: tokens: prompt=45 completion=68 total=113
I (44810) app: A (3610 ms): ESP32-S3 的 PSRAM 是外挂的伪静态内存...
> _
```

| 按键 | 作用 |
|---|---|
| 回车 | 发送 |
| 退格 | 删一个字（中文按整字删除） |
| `/quit` | 退出 REPL（串口仍在 monitor 里） |
| `Ctrl+]` | 断开 monitor，释放串口 |
| `Ctrl+T` `Ctrl+X` | 同上（备用） |
| `Ctrl+T` `Ctrl+E` | 切换 monitor 回显。**字符显示两遍**时按这个关掉 |

也可以用任意串口工具接 `/dev/ttyUSB0`（115200 8N1），例如 `screen /dev/ttyUSB0 115200`（退出 `Ctrl+A` 然后 `K`）。

### 4.1 蓝牙耳机

耳机先进入配对模式，然后：

```
/bt scan          # 扫描 10 秒，列出编号/地址/名称/RSSI
/bt pair 1        # 连接第 1 个，自动建立 HFP 控制通道（SLC）
/bt audio on      # 建立 SCO 语音链路
/bt tone          # 播 1 秒 440 Hz 测试音
/bt loopback on   # 对着耳机说话，从耳机里听到自己
/bt stats         # 看麦克风/播放累计字节
```

全部命令和原理见 [doc/esp32-bluetooth-guide.md](doc/esp32-bluetooth-guide.md)。

### 4.2 播放 Irodori 生成的 WAV

让 ESP32 和服务器连接同一个可互访的局域网。在串口按第 4.1 节连接耳机，等到出现「语音链路已建立」。如果手头只有生成好的文件，可以把一段语音命名为 `test.wav`，在它所在的目录运行：

```sh
python3 -m http.server 8000
```

在 ESP32 串口中输入下面的命令，把 IP 换成服务器的局域网地址。已有 WAV 下载地址时可以直接使用。

```text
/play http://192.168.1.20:8000/test.wav
```

`/play` 使用 GET。固件读取 HTTP 200 响应体中的 RIFF/WAVE，支持有明确音频长度的 16 位小端 PCM，单声道或双声道，8–48 kHz。HTTP 可以使用 Content-Length 或分块传输。固件会边读边混音和重采样，按耳机协商的 CVSD 8 kHz 或 mSBC 16 kHz 播放。默认固件启用 CVSD。

如果现有合成接口支持 JSON POST 并直接返回 WAV，可在 `menuconfig → DeepSeek prototype → LAN TTS URL` 填写完整接口地址，重新编译烧录后输入：

```text
/tts 你好，这是一条来自局域网的语音。
```

`/tts` 会发送 `Content-Type: application/json` 和请求体 `{"text":"你好，这是一条来自局域网的语音。"}`。如果服务返回 JSON 下载链接，把其中的音频 URL 交给 `/play` 即可。

### 4.3 把耳机麦克风的中文语音转成文字

在运行 Irodori 的电脑或同一局域网内的另一台 Linux 主机上，从工程根目录启动 ASR 服务。以下命令使用 Python 3.10+ 和 CPU：

```sh
python3 -m venv ~/.venvs/headphone-asr
~/.venvs/headphone-asr/bin/pip install -r server/requirements.txt
~/.venvs/headphone-asr/bin/python server/asr_server.py
```

首次启动会下载 faster-whisper 的多语种 `base` 模型。离线主机可用 `--model /本地模型目录` 指定已下载的 CTranslate2 格式模型。服务默认监听 `0.0.0.0:8001`，看到 Uvicorn 的启动日志后即可使用。

烧录固件并连接耳机，执行 `/bt audio on`，等串口显示「语音链路已建立」。然后输入以下命令，把地址换成 ASR 主机的局域网 IP：

```text
/asr http://192.168.1.20:8001/asr
```

看到「开始说话」后对着耳机讲话。**按一次空格**结束录音，串口随后打印「识别结果」。每次最长 30 秒，到时自动提交。下一句可再次执行同一命令；在 menuconfig 填好 `LAN ASR URL` 并烧录后，直接输入 `/asr` 即可。局域网转写可将 DeepSeek Key 留空。

ESP32 在录音期间通过 HTTP 分块 POST 上传 16 位单声道小端 PCM，用 `X-Sample-Rate` 标注实际采样率（8000 或 16000）。服务端重采样、检测语音并返回 `{"text":"…"}`。板上只为麦克风保留 8 KB 环形缓冲；耳机断开或上传跟不上导致缓冲溢出时，串口会报错，恢复连接后可重新录制。

---

## 5. 预期日志

```
I (906) app: ESP-IDF v6.1.1
I (906) app: flash: 16384 KB (16 MB)
I (906) app: internal heap: 305 KB free, largest block 216 KB
I (916) app: model: deepseek-chat
I (1016) wifi:(2.4G)set country: cc=CN schan=1 nchan=13 policy=0
I (1076) wifi: sta started
I (3603) wifi: 扫描到 8 个 AP:
I (3603) wifi:   ch1    -36 dBm  iQOO Z9 Turbo+                WPA2
I (3603) wifi:   ch6    -54 dBm  5'-AGTCCTGG-3'                WPA2
I (3643) wifi: connecting to "iQOO Z9 Turbo+"
I (3993) wifi:connected with iQOO Z9 Turbo+, aid = 2, channel 1, BW20
I (3993) wifi:security: WPA2-PSK, phy: bgn, rssi: -34, cipher(pairwise:CCMP, group:CCMP)
I (5523) wifi: got ip: 10.123.0.220  mask: 255.255.255.0  gw: 10.123.0.167
I (5523) wifi: ap: iQOO Z9 Turbo+  rssi: -36 dBm  channel: 1
I (10023) app: preflight OK (TLS + auth)
I (10023) app: Q: 用一句话介绍你自己。
I (14433) deepseek: POST https://api.deepseek.com/chat/completions -> 200
I (14743) deepseek: tokens: prompt=28 completion=12 total=40
I (14753) app: A (4724 ms): 我是简洁的语音助手，随时为你快速解答问题。
```

### 验收点

- [ ] `flash: 16384 KB`
- [ ] 扫描列表里出现目标 SSID
- [ ] 拿到 IP，`rssi` 优于 -70 dBm
- [ ] `preflight OK (TLS + auth)`
- [ ] 中文回答完整，`tokens` 行有数字
- [ ] `/bt audio on` 后出现 `语音链路已建立 (CVSD 8 kHz, 帧 120 字节)`

---

## 6. 排错

### Wi-Fi

日志里的 reason 码已经翻译成中文，先看括号里的说明。

| reason | 含义 | 处理 |
|---|---|---|
| **201** NO_AP_FOUND | 射频扫不到这个 SSID | 见下方「201 专项」 |
| 15 / 4WAY_HANDSHAKE_TIMEOUT | 密码错，或热点是 WPA3-only | 改密码；或把 [wifi_sta.c](main/wifi_sta.c) 里 `threshold.authmode` 改成 `WIFI_AUTH_WPA3_PSK` |
| 202 AUTH_FAIL | 密码错 | |
| 204 | 热点已连满设备 | 踢掉别的设备 |
| 200 BEACON_TIMEOUT | 信号太弱或热点关了 | 靠近手机 |

**201 专项**（本项目实际踩过的坑，最初 SSID 是配对的，纯粹扫不到）：

1. **热点是 5 GHz** —— 最常见。ESP32-S3 只有 2.4 GHz，5 GHz 的 AP 在它眼里等于不存在，所以是 201 而不是密码错。手机：`设置 → 个人热点 → 热点配置 → AP 频段 → 2.4GHz`。
2. **热点当时关着** —— 安卓长时间无设备连接会自动关闭。
3. **信道 12/13** —— 固件已调用 `esp_wifi_set_country_code("CN", true)`，否则默认 `"01"`（world safe mode）只扫 1–11 信道。
4. **SSID 与手机显示不一致** —— 前后空格、全角/半角。

开机扫描会打印每个 AP 的信道、信号、加密方式；如果没找到目标 SSID 会额外警告一行，直接对照即可。

断线后固件**无限重连**，退避 2/4/8/16/32 秒。改完手机热点后板子会自己连上，不需要重启或重烧。

### HTTPS / API

| 现象 | 原因 |
|---|---|
| `preflight failed: DNS/TLS 不通`（status = -1） | DNS 或 TLS 失败。手机热点可能没给外网；校园网/公司网可能拦截出站 |
| `preflight http 401` | API Key 无效 |
| `preflight http 402` | 余额不足 |
| `api error (http xxx): ...` | 服务端返回的 `error.message`，会原样打印 |
| 请求卡 60 秒 | 热点上行慢。`menuconfig` 加大 `HTTP timeout` |
| 回复被截断 | 调大 `Max response tokens` |

### 其它

| 现象 | 处理 |
|---|---|
| `Permission denied: '/dev/ttyUSB0'` | 加 `dialout` 组或 `chmod 666` |
| monitor 退不出来 | `Ctrl+]`，不是 `Ctrl+C` |
| `Failed to connect to ESP32` | 按住 BOOT → 点一下 RST → 松开 BOOT，再烧 |
| `E BT_APPL: bta_dm_pm_btm_status hci_status=36` | 无害：协议栈切 sniff 省电被耳机超时拒绝，链路留在 active，不影响音频 |
| `W BT_BTM: BTM Remote does not support 3-EDR eSCO` | 耳机只支持 2-EV3，协议栈自动降级，正常 |
| `未知 AT: +VDBTY / +XAPL` | 耳机厂商私有 AT，已回空响应，正常 |

---

## 7. 实现说明

几个不那么显然的决定：

**没用 cJSON。** IDF 6.1.1 已把 `json` 组件移出 `components/`，用组件管理器拉 `espressif/cjson` 会让构建依赖网络。`json_util.c` 只做「按 key 找值 + 解码 JSON 字符串」，支持 `\uXXXX`、surrogate pair、字符串内伪 key 的跳过，够解析 OpenAI 兼容的响应，且离线可编译。

**preflight 先跑 `GET /models`。** 把 DNS、TLS、证书、鉴权四件事和「模型回答得好不好」分开。返回 `-1` 是网络层，`401/402` 是 Key，`200` 才继续花 token 发对话。

**REPL 直接读 UART0，不走 `stdin`。** IDF 6 的 stdio 层在无数据时 `fgets(stdin)` 会立即返回 EOF，导致 REPL 一进去就退出（本项目实际遇到过）。现在用 `uart_read_bytes` 阻塞读，带回显和按 UTF-8 整字删除的退格。

**关掉 Wi-Fi modem sleep**（`WIFI_PS_NONE`），TLS 握手明显更快。

**主任务栈 16 KB。** mbedTLS 握手在默认 3.5 KB 栈上会溢出。

---

## 8. 资源占用

| 项目 | 值 |
|---|---|
| Flash 分区 | `nvs` 24 KB @0x9000 / `phy_init` 4 KB @0xf000 / `factory` 4 MB @0x10000 |
| 应用体积 | 约 1.47 MB |
| 运行内存 | 内部堆空闲约 200–300 KB，无 PSRAM |
| 启动到拿到 IP | 约 5–6 秒（含 2–3 秒 AP 扫描） |
| 单次对话 | 4–5 秒（deepseek-chat，短回答） |
| 蓝牙语音 | CVSD 8 kHz，每 7.5 ms 一帧 120 字节，约 16 KB/s |

后续接 ESP-TTS 需要约 2.2 MB Flash + 20 KB RAM，当前 4 MB app 分区放得下；若要 OTA 需重新规划分区。

---

## 9. 下一步

| 阶段 | 内容 | 涉及模块 |
|---|---|---|
| 1 | 用 Irodori 服务联调 WAV 播放，验证耳机听感 | `wav_player`、`bt_headset` |
| 2 | 联调耳机麦克风的中文识别效果，后续接入 DeepSeek | `asr_client`、`asr_server.py` |
| 3 | 按键状态机：按下说话 → 松开上传 → 播报 | GPIO |
| 4 | 录音：把麦克风 PCM 存成 WAV 到 TF 卡 | `fatfs`、`sdmmc` |
| 5 | A2DP Source：放音乐而不是通话 | `bt` |

完整方案、硬件选型、无线耳机限制见 [doc/wearable-prototype-handoff.md](doc/wearable-prototype-handoff.md)。
从零理解本固件见 [doc/esp32-bluetooth-guide.md](doc/esp32-bluetooth-guide.md)。

主要待解决的外部依赖：TF 卡模块、开发板完整引脚图。耳机已经同时提供麦克风和扬声器，不再需要外接 INMP441 / MAX98357A。
