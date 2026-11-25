# ESP32-S3 N16R8 · DeepSeek 联网原型

第一阶段验证链路：**连手机 2.4GHz 热点 → HTTPS → DeepSeek 对话 → 串口打印回复**。
没有麦克风、TF 卡、TTS、摄像头参与，先把「联网 + 云端 AI」这条链路单独跑通。

## 目录

```
CMakeLists.txt
partitions.csv          4MB app，给后续 TTS 模型留空间
sdkconfig.defaults      16MB Flash / Octal PSRAM / 证书包 / 主任务栈
main/
  main.c                启动流程：NVS → 硬件信息 → Wi-Fi → preflight → 提问 → REPL
  wifi_sta.c/.h         STA 连接、断线重连
  deepseek_client.c/.h  HTTPS + 认证 + 请求/响应解析
  json_util.c/.h        极简 JSON 读取（不依赖 cJSON / 组件管理器）
  Kconfig.projbuild     SSID、密码、API Key、模型名等
```

## 1. 配置

```sh
. ~/.espressif/tools/activate_idf_v6.1.1.sh   # EIM 安装的 IDF 用这个，不是 esp-idf/export.sh
cd ~/Project/MCU/headphone
idf.py set-target esp32s3
idf.py menuconfig
```

在 `DeepSeek prototype` 菜单里填：

| 项 | 说明 |
|---|---|
| Wi-Fi SSID | 手机热点名，**必须 2.4GHz** |
| Wi-Fi password | 热点密码 |
| DeepSeek API key | `sk-...` |
| Model name | 默认 `deepseek-chat`，可改 `deepseek-reasoner` |

配置保存在 `sdkconfig`（已在 `.gitignore` 中，别提交）。也可以不做 menuconfig，直接改
`sdkconfig.defaults` 后再 build。

## 2. 编译烧录

当前用户不在 `dialout` 组，串口是 root:dialout 660，所以要么加组要么用 sudo：

```sh
sudo usermod -aG dialout $USER    # 之后重新登录一次
# 或者临时：sudo chmod 666 /dev/ttyUSB0
```

```sh
idf.py build
idf.py -p /dev/ttyUSB0 flash monitor
```

## 3. 预期输出

```
I (312) app: ESP-IDF v6.1.1
I (322) app: flash: 16384 KB (16 MB)
I (332) app: PSRAM: 8192 KB total, 8192 KB free
I (342) app: internal heap: 380 KB free, largest block 110 KB
I (352) wifi: sta started, connecting to "my-hotspot"
I (1980) wifi: got ip: 192.168.43.23  mask: 255.255.255.0  gw: 192.168.43.1
I (1980) wifi: ap: my-hotspot  rssi: -48 dBm  channel: 6
I (1990) app: model: deepseek-chat
I (4350) deepseek: POST https://api.deepseek.com/chat/completions -> 200 (content-length 512)
I (4350) deepseek: tokens: prompt=32 completion=18 total=50
I (4360) app: A (2380 ms): 我是一个 AI 助手，可以回答问题、帮你处理文字任务。
=== 输入问题后回车发送给 DeepSeek（Ctrl+] 退出 monitor）===
>
```

`>` 后面直接输入问题回车即可，回复会在串口打印。这一步已经可以用来看中文输出是否正常——
后续接 TTS 时，返回的就是这段文本。

## 4. 验收点

- [ ] `PSRAM: 8192 KB`（不是 0、不是 4096 → `CONFIG_SPIRAM_MODE_OCT` 没生效）
- [ ] `flash: 16384 KB`
- [ ] 获取到 192.168.x.x 的 IP
- [ ] preflight 返回 200（TLS + 证书 + Key 都对）
- [ ] 固定问题拿到中文回复，`tokens` 行有数字

## 5. 排错

| 现象 | 原因 / 处理 |
|---|---|
| `PSRAM: not detected` | N16R8 是 **Octal** PSRAM，确认 `CONFIG_SPIRAM_MODE_OCT=y`；部分板子 80MHz 不稳，把 `CONFIG_SPIRAM_SPEED_80M` 改 40M |
| 一直 `disconnected, reason=201` | 201 = NO_AP_FOUND，热点不是 2.4GHz 或 SSID 不对 |
| `reason=15` / `4WAY_HANDSHAKE_TIMEOUT` | 密码错；或热点是 WPA3-only，把 `wifi_sta.c` 里 `threshold.authmode` 改成 `WIFI_AUTH_WPA3_PSK` |
| `reason=204` | 热点连接数满了 |
| preflight `-1` | DNS 或 TLS 不通：先 `ping api.deepseek.com`；公司/校园网拦截出站时也会这样 |
| preflight 401/402 | Key 无效 / 余额不足 |
| 请求卡 60 秒后失败 | 手机热点上行慢或信号差；`menuconfig` 里加大 `DEEPSEEK_TIMEOUT_MS` |
| 回复被截断 | 调大 `DEEPSEEK_MAX_TOKENS`（默认 512） |

## 6. 下一阶段接什么

- **录音**：INMP441 → I2S → WAV 到 TF 卡（交接文档第 6 节）
- **TTS**：DeepSeek 返回的这段文本直接喂 ESP-TTS（第 7 节）
- **ASR**：把 WAV 上传到自己的后端，后端转文字后再调 DeepSeek（第 8 节）

注意：现在 `deepseek_client.c` 直接把 Key 放在设备里，只适合原型。接后端时改成
设备向后端认证、由后端持有 Key。
