#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include "driver/uart.h"

#include "deepseek_client.h"
#include "wifi_sta.h"

static const char *TAG = "app";

#define REPLY_BUF_SIZE 8192
#define LINE_BUF_SIZE  512

static void print_board_info(void)
{
    uint32_t flash_size = 0;
    esp_flash_get_size(NULL, &flash_size);

    ESP_LOGI(TAG, "ESP-IDF %s", esp_get_idf_version());
    ESP_LOGI(TAG, "flash: %u KB (%.0f MB)", (unsigned)(flash_size / 1024),
             (double)flash_size / (1024.0 * 1024.0));

    size_t psram_total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    size_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    if (psram_total == 0) {
        ESP_LOGW(TAG, "PSRAM: not detected! check CONFIG_SPIRAM_MODE_OCT / board config");
    } else {
        ESP_LOGI(TAG, "PSRAM: %u KB total, %u KB free", (unsigned)(psram_total / 1024),
                 (unsigned)(psram_free / 1024));
    }

    ESP_LOGI(TAG, "internal heap: %u KB free, largest block %u KB",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024));
}

static void ask_and_print(const char *question)
{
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

    while (len < max_len - 1) {
        uint8_t ch;
        if (uart_read_bytes(UART_NUM_0, &ch, 1, pdMS_TO_TICKS(200)) <= 0) {
            continue;
        }

        if (ch == '\r' || ch == '\n') {
            if (len == 0) {
                continue;   /* swallow the CR of CRLF */
            }
            break;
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

        buf[len++] = (char)ch;
        fputc(ch, stdout);
    }

    buf[len] = '\0';
    fputs("\r\n", stdout);
    return len;
}

static void repl_loop(void)
{
    static char line[LINE_BUF_SIZE];

    console_input_init();

    printf("\n=== 输入问题后回车发送给 DeepSeek（Ctrl+] 退出 monitor）===\n");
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

    if (strlen(CONFIG_PROTOTYPE_WIFI_SSID) == 0 ||
        strcmp(CONFIG_PROTOTYPE_WIFI_SSID, "change-me") == 0) {
        ESP_LOGE(TAG, "Wi-Fi 未配置：运行 idf.py menuconfig -> DeepSeek prototype");
        return;
    }
    if (strlen(CONFIG_DEEPSEEK_API_KEY) == 0) {
        ESP_LOGE(TAG, "DeepSeek API Key 未配置：运行 idf.py menuconfig -> DeepSeek prototype");
        return;
    }

    ESP_LOGI(TAG, "model: %s", CONFIG_DEEPSEEK_MODEL);

    ESP_ERROR_CHECK(wifi_sta_init());
    while (wifi_sta_connect(60000) != ESP_OK) {
        ESP_LOGW(TAG, "仍在等待 Wi-Fi…… 改完手机热点后会自动连上，不必重启板子");
    }

    int status = deepseek_preflight();
    if (status == 200) {
        ESP_LOGI(TAG, "preflight OK (TLS + auth)");
    } else if (status < 0) {
        ESP_LOGE(TAG, "preflight failed: DNS/TLS 不通，检查网络与证书");
    } else {
        ESP_LOGE(TAG, "preflight http %d: 多半是 API Key 无效或欠费", status);
    }

    ask_and_print("用一句话介绍你自己。");

#if CONFIG_DEEPSEEK_ENABLE_REPL
    repl_loop();
#endif
}
