#include "wifi_sta.h"

#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "sdkconfig.h"

static const char *TAG = "wifi";

#define BIT_CONNECTED   BIT0
#define BIT_FAILED      BIT1

static EventGroupHandle_t s_events;
static volatile bool s_connected;
static int s_retry;

static const char *reason_str(uint8_t reason)
{
    switch (reason) {
    case WIFI_REASON_NO_AP_FOUND:
        return "NO_AP_FOUND - 扫不到该 SSID: 5GHz热点/隐藏热点/信道12-13/距离太远";
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
        return "NO_AP_FOUND_W_COMPATIBLE_SECURITY - AP 的加密方式不接受";
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
        return "NO_AP_FOUND_IN_AUTHMODE_THRESHOLD - AP 加密方式低于 threshold";
    case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
        return "NO_AP_FOUND_IN_RSSI_THRESHOLD - 信号低于阈值";
    case WIFI_REASON_AUTH_FAIL:
        return "AUTH_FAIL - 密码错误";
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
        return "4WAY_HANDSHAKE_TIMEOUT - 密码错误或 WPA3 不兼容";
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
        return "HANDSHAKE_TIMEOUT - 握手超时";
    case WIFI_REASON_ASSOC_FAIL:
        return "ASSOC_FAIL - 关联失败";
    case WIFI_REASON_BEACON_TIMEOUT:
        return "BEACON_TIMEOUT - 信号太弱/AP 挂了";
    case WIFI_REASON_CONNECTION_FAIL:
        return "CONNECTION_FAIL - 连接失败";
    default:
        return "未知原因";
    }
}

static const char *authmode_str(wifi_auth_mode_t mode)
{
    switch (mode) {
    case WIFI_AUTH_OPEN:          return "OPEN";
    case WIFI_AUTH_WEP:           return "WEP";
    case WIFI_AUTH_WPA_PSK:       return "WPA";
    case WIFI_AUTH_WPA2_PSK:      return "WPA2";
    case WIFI_AUTH_WPA_WPA2_PSK:  return "WPA/WPA2";
    case WIFI_AUTH_WPA3_PSK:      return "WPA3";
    case WIFI_AUTH_WPA2_WPA3_PSK: return "WPA2/WPA3";
    default:                      return "其他";
    }
}

/* Dump every AP the radio can actually see. This is the fastest way to tell
 * "hotspot is 5GHz / hidden / out of range" from "wrong password". */
static void wifi_scan_dump(void)
{
    wifi_scan_config_t scan_cfg = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = true,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
    };

    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "扫描失败: %s", esp_err_to_name(err));
        return;
    }

    uint16_t ap_num = 0;
    esp_wifi_scan_get_ap_num(&ap_num);
    ESP_LOGI(TAG, "扫描到 %u 个 AP:", ap_num);

    if (ap_num == 0) {
        ESP_LOGW(TAG, "一个都扫不到 → 手机热点很可能是 5GHz，或离得太远");
        return;
    }

    if (ap_num > 40) {
        ap_num = 40;
    }

    wifi_ap_record_t *records = calloc(ap_num, sizeof(wifi_ap_record_t));
    if (records == NULL) {
        return;
    }

    bool target_found = false;
    uint16_t got = ap_num;
    if (esp_wifi_scan_get_ap_records(&got, records) == ESP_OK) {
        for (int i = 0; i < got; i++) {
            if (strcmp((const char *)records[i].ssid, CONFIG_PROTOTYPE_WIFI_SSID) == 0) {
                target_found = true;
            }
            ESP_LOGI(TAG, "  ch%-3d %4d dBm  %-28s  %s",
                     records[i].primary, records[i].rssi,
                     records[i].ssid[0] ? (const char *)records[i].ssid : "(隐藏)",
                     authmode_str(records[i].authmode));
        }
    }
    free(records);

    if (!target_found) {
        ESP_LOGW(TAG, "扫描结果里没有 \"%s\"：热点未开启 / 只开了 5GHz / SSID 与手机显示不一致",
                 CONFIG_PROTOTYPE_WIFI_SSID);
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT) {
        switch (id) {
        case WIFI_EVENT_STA_START:
            ESP_LOGI(TAG, "sta started");
            break;

        case WIFI_EVENT_STA_DISCONNECTED: {
            wifi_event_sta_disconnected_t *d = (wifi_event_sta_disconnected_t *)data;
            s_connected = false;
            if (s_events) {
                xEventGroupClearBits(s_events, BIT_CONNECTED);
            }
            ESP_LOGW(TAG, "disconnected, reason=%d (%s)", d ? d->reason : -1,
                     reason_str(d ? d->reason : 0));
            s_retry = (s_retry < 5) ? s_retry + 1 : 5;
            uint32_t delay_ms = 1000u << s_retry;   /* 2s, 4s, 8s, 16s, 32s */
            ESP_LOGI(TAG, "%u 秒后重连（第 %d 次）", (unsigned)(delay_ms / 1000), s_retry);
            vTaskDelay(pdMS_TO_TICKS(delay_ms));
            esp_wifi_connect();
            break;
        }

        default:
            break;
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "got ip: " IPSTR "  mask: " IPSTR "  gw: " IPSTR,
                 IP2STR(&e->ip_info.ip), IP2STR(&e->ip_info.netmask), IP2STR(&e->ip_info.gw));
        s_retry = 0;
        s_connected = true;
        if (s_events) {
            xEventGroupSetBits(s_events, BIT_CONNECTED);
        }

        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            ESP_LOGI(TAG, "ap: %s  rssi: %d dBm  channel: %d", (const char *)ap.ssid, ap.rssi, ap.primary);
        }
    }
}

esp_err_t wifi_sta_init(void)
{
    if (s_events == NULL) {
        s_events = xEventGroupCreate();
        if (s_events == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));

    /* "01" (world safe mode) only allows channels 1-11. Chinese phone hotspots
     * may auto-select 12/13, which then shows up as NO_AP_FOUND. */
    ESP_ERROR_CHECK(esp_wifi_set_country_code("CN", true));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                        wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        wifi_event_handler, NULL, NULL));

    wifi_config_t cfg = {0};
    strlcpy((char *)cfg.sta.ssid, CONFIG_PROTOTYPE_WIFI_SSID, sizeof(cfg.sta.ssid));
    strlcpy((char *)cfg.sta.password, CONFIG_PROTOTYPE_WIFI_PASSWORD, sizeof(cfg.sta.password));
    /* Phone hotspots are normally WPA2. For a WPA3-only hotspot set this to
     * WIFI_AUTH_WPA3_PSK (or WIFI_AUTH_OPEN to accept anything). */
    cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    cfg.sta.pmf_cfg.capable = true;
    cfg.sta.pmf_cfg.required = false;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));
    /* Disable modem sleep: TLS handshakes are noticeably slower with it on. */
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_ERROR_CHECK(esp_wifi_start());

#if CONFIG_PROTOTYPE_WIFI_SCAN_ON_BOOT
    wifi_scan_dump();
#endif

    ESP_LOGI(TAG, "connecting to \"%s\"", CONFIG_PROTOTYPE_WIFI_SSID);
    ESP_ERROR_CHECK(esp_wifi_connect());

    return ESP_OK;
}

esp_err_t wifi_sta_connect(uint32_t timeout_ms)
{
    if (s_events == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    EventBits_t bits = xEventGroupWaitBits(s_events, BIT_CONNECTED | BIT_FAILED,
                                           pdFALSE, pdFALSE, pdMS_TO_TICKS(timeout_ms));
    if (bits & BIT_CONNECTED) {
        return ESP_OK;
    }
    if (bits & BIT_FAILED) {
        return ESP_FAIL;
    }
    return ESP_ERR_TIMEOUT;
}

bool wifi_sta_is_connected(void)
{
    return s_connected;
}
