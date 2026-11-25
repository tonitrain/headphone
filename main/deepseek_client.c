#include "deepseek_client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_crt_bundle.h"
#include "esp_err.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "sdkconfig.h"

#include "json_util.h"

static const char *TAG = "deepseek";

/* Used when CONFIG_DEEPSEEK_SYSTEM_PROMPT is left empty. */
#define DEFAULT_SYSTEM_PROMPT \
    "你是一个简洁的语音助手。回答控制在两句话以内，不要使用 Markdown。"

#define MAX_REQUEST_BYTES   (16 * 1024)
#define MAX_RESPONSE_BYTES  (256 * 1024)
#define READ_CHUNK          1024

/* ------------------------------------------------------------------ */
/* JSON string escaping                                                */
/* ------------------------------------------------------------------ */

static char *json_escape(const char *s)
{
    if (s == NULL) {
        s = "";
    }

    size_t n = strlen(s);
    char *out = malloc(n * 6 + 1);
    if (out == NULL) {
        return NULL;
    }

    char *p = out;
    for (const unsigned char *q = (const unsigned char *)s; *q != '\0'; q++) {
        switch (*q) {
        case '"':  *p++ = '\\'; *p++ = '"';  break;
        case '\\': *p++ = '\\'; *p++ = '\\'; break;
        case '\n': *p++ = '\\'; *p++ = 'n';  break;
        case '\r': *p++ = '\\'; *p++ = 'r';  break;
        case '\t': *p++ = '\\'; *p++ = 't';  break;
        case '\b': *p++ = '\\'; *p++ = 'b';  break;
        case '\f': *p++ = '\\'; *p++ = 'f';  break;
        default:
            if (*q < 0x20) {
                p += sprintf(p, "\\u%04x", *q);
            } else {
                *p++ = (char)*q;
            }
            break;
        }
    }
    *p = '\0';
    return out;
}

static char *build_request_body(const char *user_text)
{
    const char *system_prompt = (strlen(CONFIG_DEEPSEEK_SYSTEM_PROMPT) > 0)
                                ? CONFIG_DEEPSEEK_SYSTEM_PROMPT
                                : DEFAULT_SYSTEM_PROMPT;

    char *sys_e = json_escape(system_prompt);
    char *usr_e = json_escape(user_text);
    if (sys_e == NULL || usr_e == NULL) {
        free(sys_e);
        free(usr_e);
        return NULL;
    }

    static const char *fmt =
        "{\"model\":\"%s\","
        "\"messages\":["
        "{\"role\":\"system\",\"content\":\"%s\"},"
        "{\"role\":\"user\",\"content\":\"%s\"}"
        "],"
        "\"stream\":false,"
        "\"max_tokens\":%d}";

    int len = snprintf(NULL, 0, fmt, CONFIG_DEEPSEEK_MODEL, sys_e, usr_e,
                       CONFIG_DEEPSEEK_MAX_TOKENS);
    char *body = NULL;
    if (len > 0 && len < MAX_REQUEST_BYTES) {
        body = malloc((size_t)len + 1);
        if (body != NULL) {
            snprintf(body, (size_t)len + 1, fmt, CONFIG_DEEPSEEK_MODEL, sys_e, usr_e,
                     CONFIG_DEEPSEEK_MAX_TOKENS);
        }
    }

    free(sys_e);
    free(usr_e);
    return body;
}

/* ------------------------------------------------------------------ */
/* HTTP plumbing                                                       */
/* ------------------------------------------------------------------ */

static void make_auth_header(char *buf, size_t len)
{
    snprintf(buf, len, "Bearer %s", CONFIG_DEEPSEEK_API_KEY);
}

static esp_http_client_handle_t client_new(const char *url, esp_http_client_method_t method)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .method = method,
        .timeout_ms = CONFIG_DEEPSEEK_TIMEOUT_MS,
        .buffer_size = 2048,
        .buffer_size_tx = 2048,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .user_agent = "esp32s3-deepseek-proto/0.1",
    };

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == NULL) {
        return NULL;
    }

    char auth[256];
    make_auth_header(auth, sizeof(auth));
    esp_http_client_set_header(client, "Authorization", auth);
    esp_http_client_set_header(client, "Accept", "application/json");
    return client;
}

/* Grow-on-demand read of the whole body. */
static esp_err_t read_body(esp_http_client_handle_t client, char **out, size_t *out_len)
{
    size_t cap = 2048;
    size_t len = 0;
    char *buf = malloc(cap);
    if (buf == NULL) {
        return ESP_ERR_NO_MEM;
    }

    for (;;) {
        if (len + READ_CHUNK + 1 > cap) {
            if (cap >= MAX_RESPONSE_BYTES) {
                ESP_LOGW(TAG, "response larger than %d bytes, truncating", MAX_RESPONSE_BYTES);
                break;
            }
            size_t new_cap = cap * 2;
            char *grown = realloc(buf, new_cap);
            if (grown == NULL) {
                free(buf);
                return ESP_ERR_NO_MEM;
            }
            buf = grown;
            cap = new_cap;
        }

        int r = esp_http_client_read(client, buf + len, (int)(cap - len - 1));
        if (r < 0) {
            ESP_LOGE(TAG, "read failed");
            free(buf);
            return ESP_FAIL;
        }
        if (r == 0) {
            break;
        }
        len += (size_t)r;
    }

    buf[len] = '\0';
    *out = buf;
    *out_len = len;
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

int deepseek_preflight(void)
{
    esp_http_client_handle_t client = client_new(CONFIG_DEEPSEEK_MODELS_URL, HTTP_METHOD_GET);
    if (client == NULL) {
        return -1;
    }

    int status = -1;
    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "preflight: connect/TLS failed: %s", esp_err_to_name(err));
        goto out;
    }

    esp_http_client_fetch_headers(client);
    status = esp_http_client_get_status_code(client);

    char sink[128];
    for (int i = 0; i < 64; i++) {
        if (esp_http_client_read(client, sink, sizeof(sink)) <= 0) {
            break;
        }
    }

out:
    esp_http_client_cleanup(client);
    return status;
}

esp_err_t deepseek_chat(const char *prompt, char *reply, size_t reply_len)
{
    if (prompt == NULL || reply == NULL || reply_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    reply[0] = '\0';

    if (strlen(CONFIG_DEEPSEEK_API_KEY) == 0) {
        ESP_LOGE(TAG, "CONFIG_DEEPSEEK_API_KEY is empty (idf.py menuconfig -> DeepSeek prototype)");
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t ret = ESP_FAIL;
    char *body = build_request_body(prompt);
    if (body == NULL) {
        ESP_LOGE(TAG, "failed to build request body");
        return ESP_ERR_NO_MEM;
    }

    esp_http_client_handle_t client = client_new(CONFIG_DEEPSEEK_API_URL, HTTP_METHOD_POST);
    if (client == NULL) {
        free(body);
        return ESP_FAIL;
    }

    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_post_field(client, body, (int)strlen(body));

    const size_t body_len = strlen(body);
    esp_err_t err = esp_http_client_open(client, (int)body_len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "connect/TLS failed: %s", esp_err_to_name(err));
        ret = err;
        goto out;
    }

    size_t written = 0;
    while (written < body_len) {
        int w = esp_http_client_write(client, body + written, (int)(body_len - written));
        if (w <= 0) {
            ESP_LOGE(TAG, "write failed");
            ret = ESP_FAIL;
            goto out;
        }
        written += (size_t)w;
    }

    int64_t content_length = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    ESP_LOGI(TAG, "POST %s -> %d (content-length %lld)", CONFIG_DEEPSEEK_API_URL, status,
             content_length);

    char *resp = NULL;
    size_t resp_len = 0;
    err = read_body(client, &resp, &resp_len);
    if (err != ESP_OK) {
        ret = err;
        goto out;
    }

    ESP_LOGD(TAG, "raw response (%u bytes): %s", (unsigned)resp_len, resp);

    /* Error object? */
    const char *error_obj = json_find_key(resp, "error");
    if (error_obj != NULL) {
        const char *msg = json_find_key(error_obj, "message");
        char msg_buf[256] = {0};
        if (msg != NULL) {
            json_decode_string(msg, msg_buf, sizeof(msg_buf), NULL);
        }
        ESP_LOGE(TAG, "api error (http %d): %s", status, msg_buf);
        free(resp);
        ret = ESP_ERR_INVALID_RESPONSE;
        goto out;
    }

    if (status != 200) {
        ESP_LOGE(TAG, "unexpected http status %d, body: %.300s", status, resp);
        free(resp);
        ret = ESP_ERR_INVALID_RESPONSE;
        goto out;
    }

    const char *choices = json_find_key(resp, "choices");
    const char *content = NULL;
    if (choices != NULL && *choices == '[') {
        const char *message = json_find_key(choices + 1, "message");
        if (message != NULL) {
            content = json_find_key(message, "content");
        }
    }

    if (content == NULL) {
        ESP_LOGE(TAG, "no choices[0].message.content in response: %.300s", resp);
        free(resp);
        ret = ESP_ERR_INVALID_RESPONSE;
        goto out;
    }

    size_t out_len = 0;
    if (!json_decode_string(content, reply, reply_len, &out_len)) {
        ESP_LOGE(TAG, "failed to decode assistant content");
        free(resp);
        ret = ESP_ERR_INVALID_RESPONSE;
        goto out;
    }

    /* Token accounting, when present. */
    const char *usage = json_find_key(resp, "usage");
    if (usage != NULL) {
        long prompt_tokens = -1, completion_tokens = -1, total_tokens = -1;
        const char *v;
        if ((v = json_find_key(usage, "prompt_tokens")) != NULL) json_get_int(v, &prompt_tokens);
        if ((v = json_find_key(usage, "completion_tokens")) != NULL) json_get_int(v, &completion_tokens);
        if ((v = json_find_key(usage, "total_tokens")) != NULL) json_get_int(v, &total_tokens);
        ESP_LOGI(TAG, "tokens: prompt=%ld completion=%ld total=%ld",
                 prompt_tokens, completion_tokens, total_tokens);
    }

    ESP_LOGD(TAG, "decoded %u bytes", (unsigned)out_len);
    free(resp);
    ret = ESP_OK;

out:
    esp_http_client_cleanup(client);
    free(body);
    return ret;
}
