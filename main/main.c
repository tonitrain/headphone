#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"

#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include "driver/uart.h"

#include "asr_client.h"
#include "deepseek_client.h"
#include "bt_headset.h"
#include "wav_player.h"
#include "wifi_sta.h"

static const char *TAG = "app";

#define REPLY_BUF_SIZE 8192
#define LINE_BUF_SIZE  1024

static void print_board_info(void)
{
    uint32_t flash_size = 0;
    esp_flash_get_size(NULL, &flash_size);

    ESP_LOGI(TAG, "ESP-IDF %s", esp_get_idf_version());
    ESP_LOGI(TAG, "flash: %u KB (%.0f MB)", (unsigned)(flash_size / 1024),
             (double)flash_size / (1024.0 * 1024.0));

    size_t psram_total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    if (psram_total > 0) {
        ESP_LOGI(TAG, "PSRAM: %u KB total, %u KB free",
                 (unsigned)(psram_total / 1024),
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    }

    ESP_LOGI(TAG, "internal heap: %u KB free, largest block %u KB",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024));
}

static void ask_and_print(const char *question)
{
    if (!CONFIG_DEEPSEEK_API_KEY[0]) {
        ESP_LOGW(TAG, "DeepSeek Key 为空；可用 /play 或 /tts 播放局域网语音");
        return;
    }
    char *reply = malloc(REPLY_BUF_SIZE);
    if (reply == NULL) {
        ESP_LOGE(TAG, "out of memory for reply buffer");
        return;
    }

    ESP_LOGI(TAG, "Q: %s", question);
    int64_t t0 = esp_timer_get_time();
    esp_err_t err = deepseek_chat(question, reply, REPLY_BUF_SIZE);
    int64_t elapsed_ms = (esp_timer_get_time() - t0) / 1000;

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "A (%lld ms): %s", elapsed_ms, reply);

        if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) < 20 * 1024) {
            ESP_LOGW(TAG, "internal heap below 20 KB: %u bytes",
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        }
    } else {
        ESP_LOGE(TAG, "request failed after %lld ms: %s", elapsed_ms, esp_err_to_name(err));
    }

    free(reply);
}

#if CONFIG_DEEPSEEK_ENABLE_REPL
/* The console is UART0 (GPIO43/44). Read it directly instead of through
 * stdin: with the IDF 6 stdio layer, fgets(stdin) returns EOF immediately
 * when no data is pending, which kills the REPL on the first call. */
static void console_input_init(void)
{
    if (!uart_is_driver_installed(UART_NUM_0)) {
        esp_err_t err = uart_driver_install(UART_NUM_0, 2048, 0, 0, NULL, 0);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "UART0 driver install failed (%s), serial input disabled",
                     esp_err_to_name(err));
        }
    }
}

/* Blocking line reader with echo. Handles backspace on whole UTF-8 chars. */
static int read_line(char *buf, int max_len)
{
    int len = 0;
    bool overflow = false;

    for (;;) {
        uint8_t ch;
        if (uart_read_bytes(UART_NUM_0, &ch, 1, pdMS_TO_TICKS(200)) <= 0) {
            continue;
        }

        if (ch == '\r' || ch == '\n') {
            if (overflow) {
                printf("\r\n输入过长（最多 %d 字节），请重新输入。\n", max_len - 1);
                return 0;
            }
            if (len == 0) {
                continue;   /* swallow the CR of CRLF */
            }
            break;
        }

        if (overflow) {
            continue;
        }
        if (ch == 0x7f || ch == 0x08) {
            if (len > 0) {
                do {
                    len--;
                    fputs("\b \b", stdout);
                } while (len > 0 && ((unsigned char)buf[len] & 0xC0) == 0x80);
            }
            continue;
        }

        if (ch < 0x20) {
            continue;       /* ignore control chars */
        }
        if (len == max_len - 1) {
            overflow = true;  /* consume the whole line, including the rest of a URL */
            continue;
        }

        buf[len++] = (char)ch;
        fputc(ch, stdout);
    }

    buf[len] = '\0';
    fputs("\r\n", stdout);
    return len;
}

static bool recording_stop_key(void)
{
    uint8_t key;
    while (uart_read_bytes(UART_NUM_0, &key, 1, 0) > 0) {
        if (key == ' ') {
            return true;
        }
    }
    return false;
}

static void print_bt_devices(void)
{
    int n = bt_headset_device_count();
    if (n == 0) {
        printf("没有扫描结果。先执行 /bt scan\n");
        return;
    }

    printf("  #   RSSI   地址                名称\n");
    for (int i = 0; i < n; i++) {
        char name[64];
        char bda[18];
        int8_t rssi;
        if (bt_headset_device_info(i, name, sizeof(name), bda, sizeof(bda), &rssi)) {
            printf("  %d  %4d   %s  %s\n", i, rssi, bda, name);
        }
    }
}

static bool handle_slash_command(const char *line)
{
    if (line[0] != '/') {
        return false;
    }

    if (strcmp(line, "/help") == 0) {
        printf("命令:\n"
               "  /bt            蓝牙状态\n"
               "  /bt scan       扫描 10 秒\n"
               "  /bt list       列出扫描结果\n"
               "  /bt pair N     连接第 N 个（先 scan，ESP32 主动发起）\n"
               "  /bt bond N     只配对不连接，之后重启耳机让它主动连\n"
               "  /bt connect    连接已配对的耳机\n"
               "  /bt audio on   建立语音链路（麦克风开始上传）\n"
               "  /bt audio off  断开语音链路\n"
               "  /bt loopback on|off  麦克风回放测试（对着耳机说话能听到自己）\n"
               "  /bt tone       播放 1 秒 440 Hz 测试音\n"
               "  /bt stats      音频收发字节数\n"
               "  /play URL      从局域网获取 WAV 并播放\n"
               "  /tts 文本      向已配置的 TTS 接口提交文字并播放返回的 WAV\n"
               "  /asr [URL]     录制耳机语音，按空格结束并显示转写文字\n"
               "  /wifi off      关闭 Wi-Fi（排查蓝牙链路冲突用）\n"
               "  /wifi on       重新打开 Wi-Fi\n"
               "  /quit          退出\n"
               "  （其它文字直接发给 DeepSeek）\n");
        return true;
    }

    if (strcmp(line, "/bt") == 0 || strcmp(line, "/bt status") == 0) {
        uint32_t rx = 0, tx = 0;
        bt_headset_get_stats(&rx, &tx);
        printf("蓝牙: SLC=%s  音频=%s  对端=%s\n",
               bt_headset_slc_connected() ? "已连接" : "未连接",
               bt_headset_audio_connected() ? "已建立" : "未建立",
               bt_headset_peer());
        printf("      收 %u 字节 / 发 %u 字节\n", (unsigned)rx, (unsigned)tx);

        int slc = -1, sync = -1;
        bt_headset_profile_status(&slc, &sync);
        printf("      协议栈: SLC 连接 %d 个, SCO 连接 %d 个\n", slc, sync);
        return true;
    }

    if (strcmp(line, "/wifi off") == 0) {
        esp_wifi_stop();
        printf("Wi-Fi 已关闭。现在蓝牙独占射频，重试 /bt pair 0 看是否还断。\n");
        return true;
    }

    if (strcmp(line, "/wifi on") == 0) {
        esp_wifi_start();
        printf("Wi-Fi 正在重新启动（会自动重连热点）\n");
        return true;
    }

    if (strcmp(line, "/asr") == 0 || strncmp(line, "/asr ", 5) == 0) {
        const char *url = line + 4;
        while (*url == ' ') {
            url++;
        }
        esp_err_t err = asr_transcribe(*url ? url : CONFIG_LAN_ASR_URL, recording_stop_key);
        if (err != ESP_OK) {
            printf("识别失败: %s\n", esp_err_to_name(err));
        }
        return true;
    }

    bool play_url = strcmp(line, "/play") == 0 || strncmp(line, "/play ", 6) == 0;
    bool speak = strcmp(line, "/tts") == 0 || strncmp(line, "/tts ", 5) == 0;
    if (play_url || speak) {
        const char *arg = line + (play_url ? 5 : 4);
        while (*arg == ' ') {
            arg++;
        }
        if (!*arg) {
            puts(play_url ? "用法: /play http://服务器地址/文件.wav" : "用法: /tts 要朗读的文字");
        } else if (speak && !CONFIG_IRODORI_TTS_URL[0]) {
            puts("请在 menuconfig → DeepSeek prototype → LAN TTS URL 填入合成接口");
        } else {
            esp_err_t err = wav_player_play(play_url ? arg : CONFIG_IRODORI_TTS_URL,
                                            speak ? arg : NULL);
            if (err == ESP_OK) {
                puts("WAV 播放完成");
            } else {
                printf("WAV 播放失败: %s\n", esp_err_to_name(err));
            }
        }
        return true;
    }

    if (strcmp(line, "/bt scan") == 0) {
        printf("扫描 10 秒，请让耳机处于配对模式…\n");
        fflush(stdout);
        esp_err_t err = bt_headset_scan(10);
        if (err != ESP_OK) {
            printf("扫描失败: %s\n", esp_err_to_name(err));
            return true;
        }
        print_bt_devices();
        return true;
    }

    if (strcmp(line, "/bt list") == 0) {
        print_bt_devices();
        return true;
    }

    if (strncmp(line, "/bt pair", 8) == 0) {
        const char *arg = line + 8;
        while (*arg == ' ') {
            arg++;
        }
        if (*arg == '\0') {
            printf("用法: /bt pair N（N 来自 /bt list 的编号）\n");
            return true;
        }
        int idx = atoi(arg);
        esp_err_t err = bt_headset_pair(idx);
        if (err != ESP_OK) {
            printf("连接请求失败: %s\n", esp_err_to_name(err));
        } else {
            printf("已发起配对/连接，观察日志…\n");
        }
        return true;
    }

    if (strncmp(line, "/bt bond", 8) == 0) {
        const char *arg = line + 8;
        while (*arg == ' ') {
            arg++;
        }
        if (*arg == '\0') {
            printf("用法: /bt bond N（N 来自 /bt list 的编号）\n");
            return true;
        }
        esp_err_t err = bt_headset_bond(atoi(arg));
        printf(err == ESP_OK ? "配对中。完成后请重启耳机，让它主动连回来\n"
                             : "失败: %s\n",
               esp_err_to_name(err));
        return true;
    }

    if (strcmp(line, "/bt connect") == 0) {
        esp_err_t err = bt_headset_connect_bonded();
        printf(err == ESP_OK ? "正在连接已配对设备…\n" : "没有已配对设备 (%s)\n",
               esp_err_to_name(err));
        return true;
    }

    if (strcmp(line, "/bt audio on") == 0) {
        esp_err_t err = bt_headset_audio_open();
        printf(err == ESP_OK ? "正在建立语音链路…\n" : "失败: %s\n", esp_err_to_name(err));
        return true;
    }

    if (strcmp(line, "/bt audio off") == 0) {
        esp_err_t err = bt_headset_audio_close();
        printf(err == ESP_OK ? "正在断开语音链路…\n" : "失败: %s\n", esp_err_to_name(err));
        return true;
    }

    if (strncmp(line, "/bt loopback", 12) == 0) {
        const char *arg = line + 12;
        while (*arg == ' ') {
            arg++;
        }
        if (strcmp(arg, "on") == 0) {
            bt_headset_set_loopback(true);
            printf("回环已开启。对着耳机说话，应能从耳机里听到自己。\n");
        } else if (strcmp(arg, "off") == 0) {
            bt_headset_set_loopback(false);
            printf("回环已关闭。\n");
        } else {
            printf("用法: /bt loopback on|off\n");
        }
        return true;
    }

    if (strcmp(line, "/bt tone") == 0) {
        bt_headset_play_tone(1000);
        printf("已排入 1 秒测试音（需要先 /bt audio on）。\n");
        return true;
    }

    if (strcmp(line, "/bt stats") == 0) {
        uint32_t rx = 0, tx = 0;
        bt_headset_get_stats(&rx, &tx);
        printf("麦克风 %u 字节，播放 %u 字节\n", (unsigned)rx, (unsigned)tx);
        return true;
    }

    printf("未知命令 %s，输入 /help\n", line);
    return true;
}

static void repl_loop(void)
{
    static char line[LINE_BUF_SIZE];

    console_input_init();

    printf("\n=== 输入问题后回车发送给 DeepSeek（Ctrl+] 退出 monitor）===\n");
    printf("=== 蓝牙：/bt scan | /bt pair N | /bt audio on | /bt tone | /bt loopback on ===\n");
    printf("=== 局域网语音：/asr [识别地址] | /play WAV地址 | /tts 文本 ===\n");
    fflush(stdout);

    for (;;) {
        printf("> ");
        fflush(stdout);

        if (read_line(line, sizeof(line)) == 0) {
            continue;
        }
        if (strcmp(line, "/quit") == 0) {
            printf("bye\n");
            break;
        }
        if (handle_slash_command(line)) {
            continue;
        }

        ask_and_print(line);
    }
}
#endif

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    print_board_info();

    /* Classic BT audio gateway. Independent of Wi-Fi/DeepSeek: a failure
     * here must not take the AI path down. */
    if (bt_headset_init() != ESP_OK) {
        ESP_LOGW(TAG, "蓝牙初始化失败，继续运行（/bt 命令不可用）");
    }

    if (strlen(CONFIG_PROTOTYPE_WIFI_SSID) == 0 ||
        strcmp(CONFIG_PROTOTYPE_WIFI_SSID, "change-me") == 0) {
        ESP_LOGE(TAG, "Wi-Fi 未配置：运行 idf.py menuconfig -> DeepSeek prototype");
        return;
    }
    ESP_ERROR_CHECK(wifi_sta_init());
    while (wifi_sta_connect(60000) != ESP_OK) {
        ESP_LOGW(TAG, "仍在等待 Wi-Fi…… 改完手机热点后会自动连上，不必重启板子");
    }

    if (CONFIG_DEEPSEEK_API_KEY[0]) {
        ESP_LOGI(TAG, "model: %s", CONFIG_DEEPSEEK_MODEL);
        int status = deepseek_preflight();
        if (status == 200) {
            ESP_LOGI(TAG, "preflight OK (TLS + auth)");
        } else if (status < 0) {
            ESP_LOGE(TAG, "preflight failed: DNS/TLS 不通，检查网络与证书");
        } else {
            ESP_LOGE(TAG, "preflight http %d: 多半是 API Key 无效或欠费", status);
        }
        ask_and_print("用一句话介绍你自己。");
    } else {
        ESP_LOGI(TAG, "DeepSeek Key 为空，进入局域网语音模式");
    }

#if CONFIG_DEEPSEEK_ENABLE_REPL
    repl_loop();
#endif
}
