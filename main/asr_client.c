#include "asr_client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>

#include "bt_headset.h"
#include "esp_check.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "json_util.h"

static const char *TAG = "asr";

#define RECORD_SECONDS 30
#define RESULT_BYTES 4096

static esp_err_t upload_audio(esp_http_client_handle_t http, unsigned rate,
                              bool (*stop_requested)(void))
{
    uint8_t pcm[1024];
    size_t sent = 0;
    size_t limit = rate * sizeof(int16_t) * RECORD_SECONDS;
    int64_t last_audio = esp_timer_get_time();
    int64_t deadline = last_audio + RECORD_SECONDS * 1000000LL;
    bool finish = false;
    printf("开始说话，按空格结束（最多 %d 秒）。\n", RECORD_SECONDS);
    fflush(stdout);
    while (sent < limit) {
        int64_t now = esp_timer_get_time();
        finish = finish || stop_requested() || now >= deadline;
        size_t n;
        esp_err_t err = bt_headset_mic_read(pcm, MIN(sizeof(pcm), limit - sent), &n, finish);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "%s", err == ESP_ERR_INVALID_SIZE ? "录音缓冲溢出或帧格式错误" : "耳机连接中断");
            return err;
        }
        if (n) {
            if (esp_http_client_chunk_write_begin(http, n) < 0 ||
                esp_http_client_write(http, (const char *)pcm, n) != (int)n ||
                esp_http_client_chunk_write_end(http, false) < 0) {
                return ESP_ERR_HTTP_WRITE_DATA;
            }
            sent += n;
            last_audio = now;
        } else if (finish) {
            break;
        } else if (now - last_audio >= 3000000) {
            ESP_LOGE(TAG, "3 秒内未收到耳机麦克风数据");
            return ESP_ERR_TIMEOUT;
        }
        if (!finish && n < sizeof(pcm)) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
    if (!sent) {
        ESP_LOGW(TAG, "没有录到音频");
        return ESP_ERR_INVALID_SIZE;
    }
    /* All data chunks already have their trailing CRLF. */
    if (esp_http_client_write(http, "0\r\n\r\n", 5) != 5) {
        return ESP_ERR_HTTP_WRITE_DATA;
    }
    printf("录音 %.1f 秒，等待识别…\n", (double)sent / (rate * sizeof(int16_t)));
    return ESP_OK;
}

static esp_err_t print_result(esp_http_client_handle_t http)
{
    ESP_RETURN_ON_ERROR(esp_http_client_set_timeout_ms(http, 120000), TAG, "设置识别超时失败");
    int64_t length = esp_http_client_fetch_headers(http);
    if (length < 0) {
        return length == -ESP_ERR_HTTP_EAGAIN ? ESP_ERR_TIMEOUT : ESP_ERR_HTTP_FETCH_HEADER;
    }
    int status = esp_http_client_get_status_code(http);
    if (status != 200) {
        ESP_LOGE(TAG, "ASR 服务器返回 HTTP %d", status);
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (length >= RESULT_BYTES) {
        return ESP_ERR_INVALID_SIZE;
    }
    char *body = malloc(RESULT_BYTES);
    if (!body) {
        return ESP_ERR_NO_MEM;
    }
    int used = 0;
    int n = 0;
    while (used < RESULT_BYTES && (n = esp_http_client_read(http, body + used, RESULT_BYTES - used)) > 0) {
        used += n;
    }
    esp_err_t err = ESP_ERR_INVALID_RESPONSE;
    if (used == RESULT_BYTES) {
        err = ESP_ERR_INVALID_SIZE;
    } else if (n == -ESP_ERR_HTTP_EAGAIN) {
        err = ESP_ERR_TIMEOUT;
    } else if (n == 0 && esp_http_client_is_complete_data_received(http)) {
        body[used] = '\0';
        const char *value = json_find_key(body, "text");
        /* Decoded UTF-8 always fits before the unread part of the JSON. */
        if (json_decode_string(value, body, RESULT_BYTES, NULL)) {
            printf("识别结果：%s\n", body[0] ? body : "（未检测到语音）");
            err = ESP_OK;
        }
    }
    free(body);
    return err;
}

esp_err_t asr_transcribe(const char *url, bool (*stop_requested)(void))
{
    if (!url || (strncmp(url, "http://", 7) && strncmp(url, "https://", 8))) {
        ESP_LOGE(TAG, "请配置 LAN ASR URL 或输入 /asr http://服务器地址:8001/asr");
        return ESP_ERR_INVALID_ARG;
    }
    unsigned rate = bt_headset_mic_rate();
    if (!rate) {
        ESP_LOGE(TAG, "先连接耳机并执行 /bt audio on");
        return ESP_ERR_INVALID_STATE;
    }
    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 5000,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t http = esp_http_client_init(&cfg);
    if (!http) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = esp_http_client_set_header(http, "Content-Type", "application/octet-stream");
    if (err == ESP_OK) {
        err = esp_http_client_set_header(http, "X-Sample-Rate", rate == 16000 ? "16000" : "8000");
    }
    if (err == ESP_OK) {
        err = esp_http_client_open(http, -1);  /* chunked until the user finishes */
    }
    if (err == ESP_OK) {
        err = bt_headset_mic_begin(rate);
    }
    if (err == ESP_OK) {
        err = upload_audio(http, rate, stop_requested);
        bt_headset_mic_end();
    }
    if (err == ESP_OK) {
        err = print_result(http);
    }
    esp_http_client_cleanup(http);
    return err;
}
