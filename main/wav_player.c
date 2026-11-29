#include "wav_player.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bt_headset.h"
#include "esp_check.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "json_util.h"
#include "sdkconfig.h"

static const char *TAG = "wav";

typedef struct {
    uint32_t rate;
    unsigned channels;
    uint32_t data_bytes;
} wav_format_t;

static uint16_t le16(const uint8_t *p)
{
    return p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t le32(const uint8_t *p)
{
    return le16(p) | ((uint32_t)le16(p + 2) << 16);
}

static esp_err_t read_exact(esp_http_client_handle_t http, uint8_t *buf, size_t len)
{
    while (len > 0) {
        int n = esp_http_client_read(http, (char *)buf, len);
        if (n <= 0) {
            return n == -ESP_ERR_HTTP_EAGAIN ? ESP_ERR_TIMEOUT : ESP_ERR_INVALID_RESPONSE;
        }
        buf += n;
        len -= n;
    }
    return ESP_OK;
}

static esp_err_t read_wav_header(esp_http_client_handle_t http, wav_format_t *fmt)
{
    uint8_t buf[256];
    ESP_RETURN_ON_ERROR(read_exact(http, buf, 12), TAG, "无法读取 WAV 文件头");
    if (memcmp(buf, "RIFF", 4) || memcmp(buf + 8, "WAVE", 4) || le32(buf + 4) < 4) {
        ESP_LOGE(TAG, "响应体需要是 RIFF/WAVE 音频");
        return ESP_ERR_INVALID_RESPONSE;
    }
    uint32_t remaining = le32(buf + 4) - 4;  /* WAVE already consumed */
    while (remaining >= 8) {
        ESP_RETURN_ON_ERROR(read_exact(http, buf, 8), TAG, "WAV 块头不完整");
        uint32_t size = le32(buf + 4);
        remaining -= 8;
        if (size > remaining || (size & 1) > remaining - size) {
            return ESP_ERR_INVALID_SIZE;
        }
        uint32_t skip = size + (size & 1);  /* chunks are word-aligned */
        remaining -= skip;
        if (memcmp(buf, "data", 4) == 0) {
            if (!fmt->channels || !size || size % (2 * fmt->channels)) {
                return ESP_ERR_INVALID_SIZE;
            }
            fmt->data_bytes = size;
            return ESP_OK;
        }
        if (memcmp(buf, "fmt ", 4) == 0) {
            if (size < 16) {
                return ESP_ERR_INVALID_SIZE;
            }
            ESP_RETURN_ON_ERROR(read_exact(http, buf, 16), TAG, "WAV fmt 不完整");
            fmt->channels = le16(buf + 2);
            fmt->rate = le32(buf + 4);
            if (le16(buf) != 1 || le16(buf + 14) != 16 ||
                (fmt->channels != 1 && fmt->channels != 2) ||
                le16(buf + 12) != 2 * fmt->channels || fmt->rate < 8000 || fmt->rate > 48000) {
                ESP_LOGE(TAG, "需要 8–48 kHz、16 位 PCM、单声道或双声道的 WAV");
                return ESP_ERR_NOT_SUPPORTED;
            }
            skip -= 16;
        }
        while (skip > 0) {
            size_t n = skip < sizeof(buf) ? skip : sizeof(buf);
            ESP_RETURN_ON_ERROR(read_exact(http, buf, n), TAG, "WAV 块不完整");
            skip -= n;
        }
    }
    return ESP_ERR_INVALID_RESPONSE;
}

static esp_err_t play_samples(esp_http_client_handle_t http, const wav_format_t *fmt,
                              unsigned out_rate)
{
    uint8_t input[1024];
    int16_t output[256];
    size_t used = 0;
    unsigned frame_bytes = 2 * fmt->channels;
    uint32_t remaining = fmt->data_bytes;
    unsigned weight = 0;
    int32_t sum = 0;
    while (remaining > 0) {
        size_t n = remaining < sizeof(input) ? remaining : sizeof(input);
        ESP_RETURN_ON_ERROR(read_exact(http, input, n), TAG, "WAV 音频中断");
        remaining -= n;
        for (size_t i = 0; i < n; i += frame_bytes) {
            int32_t mono = (int16_t)le16(input + i);
            if (fmt->channels == 2) {
                mono = (mono + (int16_t)le16(input + i + 2)) / 2;
            }
            /* Average over each output sample's time interval. Fractional
             * input samples at its edges contribute to both adjacent outputs.
             * The weighted sum fits in int32_t (32768 * 48000). */
            unsigned left = out_rate;
            while (left > 0) {
                unsigned take = fmt->rate - weight;
                if (take > left) {
                    take = left;
                }
                sum += mono * (int32_t)take;
                weight += take;
                left -= take;
                if (weight == fmt->rate) {
                    output[used++] = sum / (int32_t)weight;
                    sum = 0;
                    weight = 0;
                    if (used == sizeof(output) / sizeof(output[0])) {
                        ESP_RETURN_ON_ERROR(bt_headset_stream_write(output, used), TAG, "耳机发送中断");
                        used = 0;
                    }
                }
            }
        }
    }
    if (weight) {
        output[used++] = sum / (int32_t)weight;
    }
    return used ? bt_headset_stream_write(output, used) : ESP_OK;
}

static esp_err_t request_wav(esp_http_client_handle_t http, const char *text)
{
    if (text) {
        char *escaped = json_escape(text);
        if (!escaped) {
            return ESP_ERR_NO_MEM;
        }
        char *body = NULL;
        int len = asprintf(&body, "{\"text\":\"%s\"}", escaped);
        free(escaped);
        if (len < 0) {
            return ESP_ERR_NO_MEM;
        }
        esp_err_t err = esp_http_client_set_header(http, "Content-Type", "application/json");
        if (err == ESP_OK) {
            err = esp_http_client_open(http, len);
        }
        int sent = 0;
        while (err == ESP_OK && sent < len) {
            int n = esp_http_client_write(http, body + sent, len - sent);
            if (n <= 0) {
                err = ESP_ERR_HTTP_WRITE_DATA;
                break;
            }
            sent += n;
        }
        free(body);
        return err;
    }
    return esp_http_client_open(http, 0);
}

esp_err_t wav_player_play(const char *url, const char *text)
{
    if (!url || (strncmp(url, "http://", 7) && strncmp(url, "https://", 8))) {
        ESP_LOGE(TAG, "需要完整的 HTTP(S) 地址");
        return ESP_ERR_INVALID_ARG;
    }
    unsigned rate = bt_headset_stream_begin();
    if (!rate) {
        ESP_LOGE(TAG, "语音链路未就绪，请先连接耳机并执行 /bt audio on");
        return ESP_ERR_INVALID_STATE;
    }
    esp_http_client_config_t cfg = {
        .url = url,
        .method = text ? HTTP_METHOD_POST : HTTP_METHOD_GET,
        .timeout_ms = CONFIG_IRODORI_TIMEOUT_MS,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t http = esp_http_client_init(&cfg);
    esp_err_t err = ESP_ERR_NO_MEM;
    if (http) {
        err = request_wav(http, text);
        if (err == ESP_OK) {
            int64_t length = esp_http_client_fetch_headers(http);
            int status = esp_http_client_get_status_code(http);
            if (length < 0) {
                err = length == -ESP_ERR_HTTP_EAGAIN ? ESP_ERR_TIMEOUT : ESP_ERR_HTTP_FETCH_HEADER;
            } else if (status != 200) {
                ESP_LOGE(TAG, "服务器返回 HTTP %d", status);
                err = ESP_ERR_INVALID_RESPONSE;
            }
        }
        wav_format_t fmt = {0};
        if (err == ESP_OK) {
            err = read_wav_header(http, &fmt);
        }
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "WAV %" PRIu32 " Hz / %u 声道 → HFP %u Hz", fmt.rate, fmt.channels, rate);
            err = play_samples(http, &fmt, rate);
        }
        esp_http_client_cleanup(http);
    }
    esp_err_t end = bt_headset_stream_end(err == ESP_OK);
    return err == ESP_OK ? end : err;
}
