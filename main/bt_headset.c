#include "bt_headset.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/ringbuf.h"
#include "freertos/semphr.h"

#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_coexist.h"
#include "esp_gap_bt_api.h"
#include "esp_hf_ag_api.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"

static const char *TAG = "bt";

#define MAX_DEV       12
#define NAME_LEN      64
#define TX_RB_SIZE    4096
#define TX_TICK_US    4000   /* pump period, like the official example's 4 ms */
#define TX_FRAME_MAX  240    /* mSBC is 240 bytes per 7.5 ms frame */
#define TX_STALL_TIMEOUT_US 2000000
#define MIC_BUFFER_BYTES 8192

typedef struct {
    esp_bd_addr_t bda;
    char name[NAME_LEN];
    int8_t rssi;
} bt_dev_t;

static bt_dev_t s_devs[MAX_DEV];
static int s_dev_count;
static SemaphoreHandle_t s_lock;

static esp_bd_addr_t s_peer;
static volatile bool s_peer_valid;
static volatile bool s_slc;
static volatile bool s_audio;

static volatile uint32_t s_rx_bytes;
static volatile uint32_t s_tx_bytes;
static volatile int64_t s_last_stat_us;

static RingbufHandle_t s_tx_rb;
static EventGroupHandle_t s_events;
static bool s_inited;

/* Outgoing path. The stack never pulls audio on its own: the app has to
 * call esp_hf_ag_outgoing_data_ready() when a frame is queued, then the
 * registered outgoing callback is invoked. */
static volatile bool s_loopback;
static volatile bool s_tx_active;   /* pump timer running */
static volatile uint32_t s_tone_frames;
static uint32_t s_tone_phase;
static uint16_t s_frame_bytes;      /* preferred_frame_size from the stack */
static unsigned s_sample_rate;
static bool s_stream_active;
static int64_t s_next_frame_us;
static esp_timer_handle_t s_tx_timer;
static SemaphoreHandle_t s_tx_sem;
static TaskHandle_t s_tx_task;

/* Single producer (HFP callback), single consumer (ASR request). The lock
 * only covers pointer/index updates and short copies, never Wi-Fi or malloc. */
typedef struct {
    uint8_t data[MIC_BUFFER_BYTES];
    size_t head;
    size_t used;
    bool recording;
    esp_err_t error;
} mic_buffer_t;
static portMUX_TYPE s_mic_mux = portMUX_INITIALIZER_UNLOCKED;
static mic_buffer_t *s_mic;

#define BIT_DISC_DONE BIT0

/* ------------------------------------------------------------------ */
/* helpers                                                             */
/* ------------------------------------------------------------------ */

static const char *bda_to_str(const uint8_t *bda, char *out, size_t n)
{
    if (bda == NULL || out == NULL || n < 18) {
        return "-";
    }
    snprintf(out, n, "%02x:%02x:%02x:%02x:%02x:%02x",
             bda[0], bda[1], bda[2], bda[3], bda[4], bda[5]);
    return out;
}

static bt_dev_t *find_dev(const uint8_t *bda)
{
    for (int i = 0; i < s_dev_count; i++) {
        if (memcmp(s_devs[i].bda, bda, 6) == 0) {
            return &s_devs[i];
        }
    }
    return NULL;
}

static void dev_add(const uint8_t *bda)
{
    if (find_dev(bda) != NULL || s_dev_count >= MAX_DEV) {
        return;
    }
    bt_dev_t *d = &s_devs[s_dev_count++];
    memset(d, 0, sizeof(*d));
    memcpy(d->bda, bda, 6);
    d->rssi = -128;
}

/* ------------------------------------------------------------------ */
/* audio data path (VOICE OVER HCI)                                    */
/* ------------------------------------------------------------------ */

/* Headset mic -> application. 8 kHz CVSD or 16 kHz mSBC, mono s16. */
static void audio_in_cb(const uint8_t *buf, uint32_t len)
{
    s_rx_bytes += len;

    portENTER_CRITICAL(&s_mic_mux);
    if (s_mic && s_mic->recording) {
        if (len > MIC_BUFFER_BYTES - s_mic->used || (len & 1)) {
            s_mic->error = ESP_ERR_INVALID_SIZE;
            s_mic->recording = false;
        } else if (len) {
            size_t tail = (s_mic->head + s_mic->used) % MIC_BUFFER_BYTES;
            size_t first = MIN(len, MIC_BUFFER_BYTES - tail);
            memcpy(s_mic->data + tail, buf, first);
            memcpy(s_mic->data, buf + first, len - first);
            s_mic->used += len;
        }
    }
    portEXIT_CRITICAL(&s_mic_mux);

    int64_t now = esp_timer_get_time();
    if (now - s_last_stat_us > 3000000) {
        s_last_stat_us = now;
        ESP_LOGI(TAG, "麦克风累计 %" PRIu32 " 字节", s_rx_bytes);
    }

    /* Optional loopback so the speaker can be checked without any other
     * audio source: whatever the headset mic captures goes straight back. */
    if (s_loopback && s_audio && len > 0) {
        bt_headset_play_pcm((const int16_t *)buf, len / sizeof(int16_t));
    }
}

/* Bluedroid keeps pulling until we return 0. Pace by the actual PCM size
 * requested, which can differ from the preferred frame size. */
static uint32_t audio_out_cb(uint8_t *buf, uint32_t len)
{
    if (xSemaphoreTake(s_lock, 0) != pdTRUE) {
        return 0;   /* Bluetooth callback, retry on the next pump tick */
    }
    int64_t now = esp_timer_get_time();
    if (!s_audio || now < s_next_frame_us) {
        xSemaphoreGive(s_lock);
        return 0;
    }

    size_t got = 0;
    while (got < len) {
        size_t count;
        uint8_t *item = xRingbufferReceiveUpTo(s_tx_rb, &count, 0, len - got);
        if (!item) {
            break;
        }
        memcpy(buf + got, item, count);
        got += count;
        vRingbufferReturnItem(s_tx_rb, item);
    }
    if (got) {
        memset(buf + got, 0, len - got);
        if (s_next_frame_us < now - 2 * TX_TICK_US) {
            s_next_frame_us = now;
        }
        s_next_frame_us += (int64_t)len * 500000 / s_sample_rate;
        s_tx_bytes += len;
    }
    xSemaphoreGive(s_lock);
    return got ? len : 0;
}

/* ------------------------------------------------------------------ */
/* outgoing pump                                                       */
/* ------------------------------------------------------------------ */

static void tx_timer_cb(void *arg)
{
    (void)arg;
    xSemaphoreGive(s_tx_sem);
}

/* Single long-lived task: it is created once and stays blocked on the
 * semaphore while the audio link is down, so a quick disconnect/reconnect
 * can never leave two pumps running. */
static void tx_task(void *arg)
{
    (void)arg;

    for (;;) {
        if (xSemaphoreTake(s_tx_sem, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (!s_audio || s_frame_bytes == 0) {
            xSemaphoreGive(s_lock);
            continue;
        }

        size_t queued = 0;
        vRingbufferGetInfo(s_tx_rb, NULL, NULL, NULL, NULL, &queued);

        /* Generate one test-tone frame at a time at the negotiated rate. */
        if (!s_stream_active && s_tone_frames > 0 && queued < s_frame_bytes) {
            int16_t frame[TX_FRAME_MAX / sizeof(int16_t)];
            size_t bytes = s_frame_bytes;
            if (bytes > sizeof(frame)) {
                bytes = sizeof(frame);
            }
            bytes &= ~(size_t)1;
            uint32_t phase_step = (440U * 65536) / s_sample_rate;
            for (size_t i = 0; i < bytes / 2; i++) {
                frame[i] = (s_tone_phase & 0x8000) ? 8000 : -8000;
                s_tone_phase += phase_step;
            }
            if (xRingbufferSend(s_tx_rb, frame, bytes, 0) == pdTRUE) {
                queued += bytes;
                s_tone_frames--;
            }
        }

        xSemaphoreGive(s_lock);
        if (queued > 0) {
            esp_hf_ag_outgoing_data_ready();
        }
    }
}

static void tx_start(void)
{
    if (s_tx_sem == NULL) {
        s_tx_sem = xSemaphoreCreateBinary();
    }
    if (s_tx_sem == NULL) {
        return;
    }

    if (s_tx_task == NULL &&
        xTaskCreate(tx_task, "bt_audio_tx", 3072, NULL, 8, &s_tx_task) != pdPASS) {
        s_tx_task = NULL;
        ESP_LOGE(TAG, "发送任务创建失败");
        return;
    }

    const esp_timer_create_args_t args = {
        .callback = tx_timer_cb,
        .name = "bt_audio_tx",
    };
    if (s_tx_timer == NULL && esp_timer_create(&args, &s_tx_timer) != ESP_OK) {
        s_tx_timer = NULL;
        ESP_LOGE(TAG, "发送定时器创建失败");
        return;
    }
    if (!s_tx_active) {
        if (esp_timer_start_periodic(s_tx_timer, TX_TICK_US) == ESP_OK) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_tx_active = true;
            xSemaphoreGive(s_lock);
        }
    }
}

/* Caller holds s_lock, including across wraparound of the byte buffer. */
static void discard_queued_pcm(void)
{
    size_t count;
    void *item;
    while ((item = xRingbufferReceive(s_tx_rb, &count, 0)) != NULL) {
        vRingbufferReturnItem(s_tx_rb, item);
    }
}

static void tx_stop(void)
{
    if (s_tx_timer != NULL && s_tx_active) {
        esp_timer_stop(s_tx_timer);
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_tx_active = false;
    s_audio = false;
    portENTER_CRITICAL(&s_mic_mux);
    if (s_mic && s_mic->recording) {
        s_mic->recording = false;
        s_mic->error = ESP_ERR_INVALID_STATE;
    }
    portEXIT_CRITICAL(&s_mic_mux);
    s_stream_active = false;
    s_tone_frames = 0;
    discard_queued_pcm();
    xSemaphoreGive(s_lock);
}

/* ------------------------------------------------------------------ */
/* GAP                                                                 */
/* ------------------------------------------------------------------ */

static void gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param)
{
    char bda[18];

    switch (event) {
    case ESP_BT_GAP_DISC_RES_EVT: {
        dev_add(param->disc_res.bda);
        bt_dev_t *d = find_dev(param->disc_res.bda);
        if (d == NULL) {
            break;
        }

        for (int i = 0; i < param->disc_res.num_prop; i++) {
            esp_bt_gap_dev_prop_t *p = &param->disc_res.prop[i];
            if (p->type == ESP_BT_GAP_DEV_PROP_BDNAME && p->val != NULL && p->len > 0) {
                int n = p->len < (int)sizeof(d->name) - 1 ? p->len : (int)sizeof(d->name) - 1;
                memcpy(d->name, p->val, n);
                d->name[n] = '\0';
            } else if (p->type == ESP_BT_GAP_DEV_PROP_RSSI && p->val != NULL) {
                d->rssi = *(int8_t *)p->val;
            }
        }

        if (d->name[0] == '\0') {
            esp_bt_gap_read_remote_name(d->bda);
        }

        ESP_LOGI(TAG, "发现 %s  %s  %d dBm",
                 bda_to_str(d->bda, bda, sizeof(bda)),
                 d->name[0] ? d->name : "(名称待取)", d->rssi);
        break;
    }

    case ESP_BT_GAP_READ_REMOTE_NAME_EVT: {
        if (param->read_rmt_name.stat == ESP_BT_STATUS_SUCCESS) {
            bt_dev_t *d = find_dev(param->read_rmt_name.bda);
            if (d != NULL) {
                strlcpy(d->name, (const char *)param->read_rmt_name.rmt_name, sizeof(d->name));
                ESP_LOGI(TAG, "名称: %s (%s)", d->name,
                         bda_to_str(d->bda, bda, sizeof(bda)));
            }
        }
        break;
    }

    case ESP_BT_GAP_DISC_STATE_CHANGED_EVT:
        if (param->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STOPPED) {
            ESP_LOGI(TAG, "扫描结束，共 %d 个设备", s_dev_count);
            if (s_events != NULL) {
                xEventGroupSetBits(s_events, BIT_DISC_DONE);
            }
        }
        break;

    case ESP_BT_GAP_ACL_CONN_CMPL_STAT_EVT:
        ESP_LOGI(TAG, "ACL 已建立 (%s)",
                 bda_to_str(param->acl_conn_cmpl_stat.bda, bda, sizeof(bda)));
        /* No explicit connect here. If the headset opened the link, it will
         * drive the SLC itself; if we opened it, esp_hf_ag_slc_connect()
         * already did its own SDP and RFCOMM work. */
        break;

    case ESP_BT_GAP_RMT_SRVCS_EVT: {
        ESP_LOGI(TAG, "对端 SDP 服务 %d 个:", param->rmt_srvcs.num_uuids);
        for (int i = 0; i < param->rmt_srvcs.num_uuids; i++) {
            const esp_bt_uuid_t *u = &param->rmt_srvcs.uuid_list[i];
            if (u->len == ESP_UUID_LEN_16) {
                ESP_LOGI(TAG, "  uuid16 0x%04x", u->uuid.uuid16);
            } else if (u->len == ESP_UUID_LEN_32) {
                ESP_LOGI(TAG, "  uuid32 0x%08" PRIx32, (uint32_t)u->uuid.uuid32);
            } else {
                ESP_LOGI(TAG, "  uuid128 ...");
            }
        }
        break;
    }

    case ESP_BT_GAP_AUTH_CMPL_EVT:
        if (param->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS) {
            memcpy(s_peer, param->auth_cmpl.bda, 6);
            s_peer_valid = true;
            ESP_LOGI(TAG, "配对成功: %s  \"%s\"",
                     bda_to_str(param->auth_cmpl.bda, bda, sizeof(bda)),
                     (const char *)param->auth_cmpl.device_name);
        } else {
            ESP_LOGE(TAG, "配对失败: status=%d", param->auth_cmpl.stat);
        }
        break;

    case ESP_BT_GAP_PIN_REQ_EVT: {
        esp_bt_pin_code_t pin = {'0', '0', '0', '0'};
        ESP_LOGI(TAG, "旧式配对请求，回复 PIN 0000");
        esp_bt_gap_pin_reply(param->pin_req.bda, true, 4, pin);
        break;
    }

    case ESP_BT_GAP_CFM_REQ_EVT:
        ESP_LOGI(TAG, "SSP 数字比对 %06" PRIu32 "，自动接受", param->cfm_req.num_val);
        esp_bt_gap_ssp_confirm_reply(param->cfm_req.bda, true);
        break;

    case ESP_BT_GAP_KEY_NOTIF_EVT:
        ESP_LOGI(TAG, "SSP 配对码 %06" PRIu32, param->key_notif.passkey);
        break;

    case ESP_BT_GAP_KEY_REQ_EVT:
        ESP_LOGW(TAG, "耳机要求输入配对码，自动回复 000000");
        esp_bt_gap_ssp_passkey_reply(param->key_req.bda, true, 0);
        break;

    case ESP_BT_GAP_MODE_CHG_EVT:
        ESP_LOGD(TAG, "链路模式 %d, interval %u", param->mode_chg.mode, param->mode_chg.interval);
        break;

    default:
        ESP_LOGD(TAG, "GAP 事件 %d", event);
        break;
    }
}

/* ------------------------------------------------------------------ */
/* HFP AG                                                              */
/* ------------------------------------------------------------------ */

static void hf_cb(esp_hf_cb_event_t event, esp_hf_cb_param_t *param)
{
    char bda[18];

    switch (event) {
    case ESP_HF_CONNECTION_STATE_EVT:
        ESP_LOGI(TAG, "HFP 状态 %d (%s)", param->conn_stat.state,
                 bda_to_str(param->conn_stat.remote_bda, bda, sizeof(bda)));

        if (param->conn_stat.state == ESP_HF_CONNECTION_STATE_SLC_CONNECTED) {
            memcpy(s_peer, param->conn_stat.remote_bda, 6);
            s_peer_valid = true;
            s_slc = true;
            ESP_LOGI(TAG, "服务级连接已建立，可以 /bt audio on");
#if CONFIG_BT_AUTO_AUDIO
            bt_headset_audio_open();
#endif
        } else if (param->conn_stat.state == ESP_HF_CONNECTION_STATE_DISCONNECTED) {
            tx_stop();
            s_slc = false;
        }
        break;

    case ESP_HF_AUDIO_STATE_EVT:
        if (param->audio_stat.state == ESP_HF_AUDIO_STATE_CONNECTED ||
            param->audio_stat.state == ESP_HF_AUDIO_STATE_CONNECTED_MSBC) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_sample_rate = param->audio_stat.state == ESP_HF_AUDIO_STATE_CONNECTED_MSBC
                                ? 16000 : 8000;
            s_next_frame_us = 0;
            s_audio = true;
            /* Frame size the stack expects per pull (120 bytes CVSD). */
            s_frame_bytes = param->audio_stat.preferred_frame_size;
            if (s_frame_bytes == 0) {
                s_frame_bytes = param->audio_stat.state == ESP_HF_AUDIO_STATE_CONNECTED_MSBC
                                    ? 240 : 120;
            }
            xSemaphoreGive(s_lock);
            /* Audio data may only be pushed once the link is up. */
            esp_hf_ag_register_data_callback(audio_in_cb, audio_out_cb);
            esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
            tx_start();
            ESP_LOGI(TAG, "语音链路已建立 (%s, 帧 %u 字节)",
                     param->audio_stat.state == ESP_HF_AUDIO_STATE_CONNECTED_MSBC
                         ? "mSBC 16 kHz" : "CVSD 8 kHz",
                     s_frame_bytes);
        } else if (param->audio_stat.state == ESP_HF_AUDIO_STATE_DISCONNECTED) {
            tx_stop();
            esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
            ESP_LOGI(TAG, "语音链路已断开");
        }
        break;

    case ESP_HF_VOLUME_CONTROL_EVT:
        ESP_LOGI(TAG, "音量 %s = %d",
                 (int)param->volume_control.type == (int)ESP_HF_VOLUME_CONTROL_TARGET_SPK
                     ? "扬声器" : "麦克风",
                 param->volume_control.volume);
        break;

    /* The AT commands below are not answered by the stack: it forwards them
     * to the application and waits for us to reply. Leaving any of them
     * unanswered stalls the SLC and the headset drops the link after a few
     * seconds. */
    case ESP_HF_CIND_RESPONSE_EVT:
        ESP_LOGI(TAG, "AT+CIND? -> 上报指标");
        esp_hf_ag_cind_response(param->cind_rep.remote_addr,
                                (esp_hf_call_status_t)0,          /* no call */
                                (esp_hf_call_setup_status_t)0,    /* idle */
                                (esp_hf_network_state_t)1,        /* service ok */
                                4,                                /* signal 0-5 */
                                (esp_hf_roaming_status_t)0,       /* not roaming */
                                3,                                /* battery 0-5 */
                                (esp_hf_call_held_status_t)0);    /* none held */
        break;

    case ESP_HF_COPS_RESPONSE_EVT:
        ESP_LOGI(TAG, "AT+COPS? -> 上报运营商");
        esp_hf_ag_cops_response(param->cops_rep.remote_addr, "ESP32");
        break;

    case ESP_HF_CLCC_RESPONSE_EVT:
        /* No active calls; index 0 terminates the list with OK. */
        ESP_LOGI(TAG, "AT+CLCC -> 无通话");
        esp_hf_ag_clcc_response(param->clcc_rep.remote_addr, 0,
                                (esp_hf_current_call_direction_t)0,
                                (esp_hf_current_call_status_t)0,
                                (esp_hf_current_call_mode_t)0,
                                (esp_hf_current_call_mpty_type_t)0,
                                "", (esp_hf_call_addr_type_t)0);
        break;

    case ESP_HF_CNUM_RESPONSE_EVT:
        esp_hf_ag_cnum_response(param->cnum_rep.remote_addr, "0000", 129,
                                ESP_HF_SUBSCRIBER_SERVICE_TYPE_VOICE);
        break;

    case ESP_HF_IND_UPDATE_EVT:
        esp_hf_ag_ciev_report(param->ind_upd.remote_addr, ESP_HF_IND_TYPE_CALL, 0);
        esp_hf_ag_ciev_report(param->ind_upd.remote_addr, ESP_HF_IND_TYPE_CALLSETUP, 0);
        esp_hf_ag_ciev_report(param->ind_upd.remote_addr, ESP_HF_IND_TYPE_SERVICE, 1);
        esp_hf_ag_ciev_report(param->ind_upd.remote_addr, ESP_HF_IND_TYPE_SIGNAL, 4);
        esp_hf_ag_ciev_report(param->ind_upd.remote_addr, ESP_HF_IND_TYPE_BATTCHG, 3);
        break;

    case ESP_HF_UNAT_RESPONSE_EVT:
        ESP_LOGW(TAG, "未知 AT: %s", param->unat_rep.unat ? param->unat_rep.unat : "?");
        esp_hf_ag_unknown_at_send(param->unat_rep.remote_addr, NULL);
        break;

    default:
        ESP_LOGD(TAG, "HFP 事件 %d", event);
        break;
    }
}

/* ------------------------------------------------------------------ */
/* public API                                                          */
/* ------------------------------------------------------------------ */

esp_err_t bt_headset_init(void)
{
    if (s_inited) {
        return ESP_OK;
    }

    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
    }
    if (s_events == NULL) {
        s_events = xEventGroupCreate();
    }
    if (s_tx_rb == NULL) {
        s_tx_rb = xRingbufferCreate(TX_RB_SIZE, RINGBUF_TYPE_BYTEBUF);
    }
    if (s_lock == NULL || s_events == NULL || s_tx_rb == NULL) {
        return ESP_ERR_NO_MEM;
    }

    /* BR/EDR only: free the BLE half of the controller memory. */
    esp_bt_controller_mem_release(ESP_BT_MODE_BLE);

    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    esp_err_t err = esp_bt_controller_init(&bt_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "controller init: %s", esp_err_to_name(err));
        return err;
    }

    err = esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "controller enable: %s", esp_err_to_name(err));
        return err;
    }

    /* Wi-Fi and classic BT share the radio. SCO is the most timing-critical
     * link, so give BT priority when both are active. */
    if (esp_coex_preference_set(ESP_COEX_PREFER_BT) == ESP_OK) {
        ESP_LOGI(TAG, "共存策略：蓝牙优先");
    }

    esp_bluedroid_config_t bd_cfg = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    err = esp_bluedroid_init_with_cfg(&bd_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "bluedroid init: %s", esp_err_to_name(err));
        return err;
    }

    err = esp_bluedroid_enable();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "bluedroid enable: %s", esp_err_to_name(err));
        return err;
    }

    esp_bt_gap_register_callback(gap_cb);
    esp_hf_ag_register_callback(hf_cb);

    /* The stack logs every AT read/write at info level; that is pure noise
     * once the SLC works. Keep warnings and errors. */
    esp_log_level_set("BT_RFCOMM", ESP_LOG_WARN);

    err = esp_hf_ag_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "hfp ag init: %s", esp_err_to_name(err));
        return err;
    }

    esp_bt_gap_set_device_name(CONFIG_BT_DEVICE_NAME);

    /* Look like a phone to the headset: some headsets behave differently
     * (or refuse HFP) when the peer's Class of Device is a computer. */
    esp_bt_cod_t cod = {0};
    cod.major = 0x02;       /* Phone */
    cod.minor = 0x00;       /* Uncategorized */
    cod.service = 0x300;    /* Telephony | Audio */
    esp_bt_gap_set_cod(cod, ESP_BT_SET_COD_ALL);

    /* Just Works: no keyboard/display on this side. */
    esp_bt_io_cap_t iocap = ESP_BT_IO_CAP_NONE;
    esp_bt_gap_set_security_param(ESP_BT_SP_IOCAP_MODE, &iocap, sizeof(iocap));

    /* Fallback for headsets still doing legacy pairing. */
    esp_bt_pin_code_t pin = {'0', '0', '0', '0'};
    esp_bt_gap_set_pin(ESP_BT_PIN_TYPE_VARIABLE, 4, pin);

    esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);

    s_inited = true;
    ESP_LOGI(TAG, "蓝牙已启动，名称 \"%s\"", CONFIG_BT_DEVICE_NAME);
    return ESP_OK;
}

esp_err_t bt_headset_scan(uint32_t seconds)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    if (seconds < 3) {
        seconds = 3;
    }
    if (seconds > 60) {
        seconds = 60;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_dev_count = 0;
    memset(s_devs, 0, sizeof(s_devs));
    xSemaphoreGive(s_lock);

    xEventGroupClearBits(s_events, BIT_DISC_DONE);

    uint8_t inq_len = (uint8_t)((seconds + 1) / 1.28f);
    esp_err_t err = esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, inq_len, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "启动扫描失败: %s", esp_err_to_name(err));
        return err;
    }

    xEventGroupWaitBits(s_events, BIT_DISC_DONE, pdTRUE, pdFALSE,
                        pdMS_TO_TICKS(seconds * 1000 + 10000));
    return ESP_OK;
}

int bt_headset_device_count(void)
{
    return s_dev_count;
}

bool bt_headset_device_info(int index, char *name, size_t name_len,
                            char *bda, size_t bda_len, int8_t *rssi)
{
    if (index < 0 || index >= s_dev_count) {
        return false;
    }
    const bt_dev_t *d = &s_devs[index];
    if (name != NULL && name_len > 0) {
        strlcpy(name, d->name[0] ? d->name : "(未知)", name_len);
    }
    if (bda != NULL && bda_len > 0) {
        bda_to_str(d->bda, bda, bda_len);
    }
    if (rssi != NULL) {
        *rssi = d->rssi;
    }
    return true;
}

esp_err_t bt_headset_pair(int index)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    if (index < 0 || index >= s_dev_count) {
        return ESP_ERR_INVALID_ARG;
    }

    const bt_dev_t *d = &s_devs[index];
    char bda[18];
    ESP_LOGI(TAG, "正在连接 \"%s\" (%s)…", d->name[0] ? d->name : "?",
             bda_to_str(d->bda, bda, sizeof(bda)));

    memcpy(s_peer, d->bda, 6);
    s_peer_valid = true;

    /* One connect path only. esp_hf_ag_slc_connect() pages the device, runs
     * its own SDP lookup for the HF channel and opens RFCOMM. Doing our own
     * esp_bt_gap_get_remote_services() first raced with that lookup and the
     * AG ended up on a channel the headset would not talk AT on. */
    return esp_hf_ag_slc_connect(s_peer);
}

esp_err_t bt_headset_bond(int index)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    if (index < 0 || index >= s_dev_count) {
        return ESP_ERR_INVALID_ARG;
    }

    const bt_dev_t *d = &s_devs[index];
    char bda[18];
    memcpy(s_peer, d->bda, 6);
    s_peer_valid = true;
    ESP_LOGI(TAG, "配对 \"%s\" (%s)。完成后请重启耳机，让它主动连回来",
             d->name[0] ? d->name : "?", bda_to_str(d->bda, bda, sizeof(bda)));

    /* Bring the ACL up and let pairing run, but do not request an SLC.
     * The headset will open RFCOMM to our SDP-advertised AG server by
     * itself, which is the flow the official example relies on. */
    return esp_bt_gap_get_remote_services((uint8_t *)d->bda);
}

esp_err_t bt_headset_connect_bonded(void)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_bd_addr_t list[4];
    int num = 4;
    esp_err_t err = esp_bt_gap_get_bond_device_list(&num, list);
    if (err != ESP_OK) {
        return err;
    }
    if (num <= 0) {
        return ESP_ERR_NOT_FOUND;
    }

    char bda[18];
    memcpy(s_peer, list[0], 6);
    s_peer_valid = true;
    ESP_LOGI(TAG, "连接已配对设备 %s", bda_to_str(s_peer, bda, sizeof(bda)));
    return esp_hf_ag_slc_connect(s_peer);
}

esp_err_t bt_headset_audio_open(void)
{
    if (!s_peer_valid || !s_slc) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_hf_ag_audio_connect(s_peer);
}

esp_err_t bt_headset_audio_close(void)
{
    if (!s_peer_valid) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_hf_ag_audio_disconnect(s_peer);
}

unsigned bt_headset_mic_rate(void)
{
    if (!s_inited) {
        return 0;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    unsigned rate = s_audio ? s_sample_rate : 0;
    xSemaphoreGive(s_lock);
    return rate;
}

esp_err_t bt_headset_mic_begin(unsigned rate)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    mic_buffer_t *mic = calloc(1, sizeof(*mic));
    if (!mic) {
        return ESP_ERR_NO_MEM;
    }
    mic->recording = true;
    /* Serialize with tx_stop and codec negotiation while attaching. */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    portENTER_CRITICAL(&s_mic_mux);
    bool ready = s_audio && rate == s_sample_rate && !s_mic;
    if (ready) {
        s_mic = mic;
    }
    portEXIT_CRITICAL(&s_mic_mux);
    xSemaphoreGive(s_lock);
    if (!ready) {
        free(mic);
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

esp_err_t bt_headset_mic_read(uint8_t *buf, size_t capacity, size_t *n, bool finish)
{
    *n = 0;
    portENTER_CRITICAL(&s_mic_mux);
    esp_err_t err = s_mic ? s_mic->error : ESP_ERR_INVALID_STATE;
    if (err == ESP_OK) {
        if (finish) {
            s_mic->recording = false;
        }
        *n = MIN(capacity, s_mic->used);
        size_t first = MIN(*n, MIC_BUFFER_BYTES - s_mic->head);
        memcpy(buf, s_mic->data + s_mic->head, first);
        memcpy(buf + first, s_mic->data, *n - first);
        s_mic->head = (s_mic->head + *n) % MIC_BUFFER_BYTES;
        s_mic->used -= *n;
    }
    portEXIT_CRITICAL(&s_mic_mux);
    return err;
}

void bt_headset_mic_end(void)
{
    portENTER_CRITICAL(&s_mic_mux);
    mic_buffer_t *mic = s_mic;
    s_mic = NULL;
    portEXIT_CRITICAL(&s_mic_mux);
    free(mic);
}

size_t bt_headset_play_pcm(const int16_t *pcm, size_t samples)
{
    if (s_tx_rb == NULL || pcm == NULL || samples == 0) {
        return 0;
    }

    if (xSemaphoreTake(s_lock, 0) != pdTRUE) {
        return 0;
    }
    size_t accepted = 0;
    if (s_audio && !s_stream_active) {
        size_t space = xRingbufferGetCurFreeSize(s_tx_rb) / sizeof(*pcm);
        if (samples > space) {
            samples = space;
        }
        if (samples && xRingbufferSend(s_tx_rb, pcm, samples * sizeof(*pcm), 0) == pdTRUE) {
            accepted = samples;
        }
    }
    xSemaphoreGive(s_lock);
    return accepted;
}

unsigned bt_headset_stream_begin(void)
{
    if (!s_inited) {
        return 0;
    }
    unsigned rate = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_audio && s_tx_active && !s_stream_active) {
        s_stream_active = true;
        s_tone_frames = 0;
        discard_queued_pcm();
        rate = s_sample_rate;
    }
    xSemaphoreGive(s_lock);
    return rate;
}

esp_err_t bt_headset_stream_write(const int16_t *pcm, size_t samples)
{
    if (!pcm || samples == 0 || samples > TX_RB_SIZE / sizeof(*pcm)) {
        return ESP_ERR_INVALID_ARG;
    }
    int64_t deadline = esp_timer_get_time() + TX_STALL_TIMEOUT_US;
    do {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool active = s_stream_active;
        bool sent = active && xRingbufferSend(s_tx_rb, pcm, samples * sizeof(*pcm), 0) == pdTRUE;
        xSemaphoreGive(s_lock);
        if (!active) {
            return ESP_ERR_INVALID_STATE;
        }
        if (sent) {
            return ESP_OK;
        }
        vTaskDelay(1);
    } while (esp_timer_get_time() < deadline);
    return ESP_ERR_TIMEOUT;
}

esp_err_t bt_headset_stream_end(bool drain)
{
    int64_t deadline = esp_timer_get_time() + TX_STALL_TIMEOUT_US;
    for (;;) {
        size_t queued;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (!s_stream_active) {
            xSemaphoreGive(s_lock);
            return ESP_ERR_INVALID_STATE;
        }
        vRingbufferGetInfo(s_tx_rb, NULL, NULL, NULL, NULL, &queued);
        if (!drain || !queued || esp_timer_get_time() >= deadline) {
            discard_queued_pcm();
            s_stream_active = false;
            xSemaphoreGive(s_lock);
            return drain && queued ? ESP_ERR_TIMEOUT : ESP_OK;
        }
        xSemaphoreGive(s_lock);
        vTaskDelay(1);
    }
}

void bt_headset_set_loopback(bool on)
{
    s_loopback = on;
    ESP_LOGI(TAG, "回环%s", on ? "开启：对着耳机说话会从耳机里听到自己" : "关闭");
}

void bt_headset_play_tone(uint32_t ms)
{
    if (!s_inited) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_audio || s_frame_bytes < sizeof(int16_t)) {
        xSemaphoreGive(s_lock);
        ESP_LOGW(TAG, "语音链路未建立，先执行 /bt audio on");
        return;
    }
    uint32_t samples_per_frame = s_frame_bytes / 2;
    uint32_t frames = (ms * (s_sample_rate / 1000)) / samples_per_frame;
    if (frames == 0) {
        frames = 1;
    }
    s_tone_phase = 0;
    s_tone_frames = frames;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "测试音 %" PRIu32 " ms", ms);
}

bool bt_headset_slc_connected(void)
{
    return s_slc;
}

bool bt_headset_audio_connected(void)
{
    return s_audio;
}

const char *bt_headset_peer(void)
{
    static char buf[18];
    if (!s_peer_valid) {
        return "-";
    }
    return bda_to_str(s_peer, buf, sizeof(buf));
}

void bt_headset_get_stats(uint32_t *rx_bytes, uint32_t *tx_bytes)
{
    if (rx_bytes) {
        *rx_bytes = s_rx_bytes;
    }
    if (tx_bytes) {
        *tx_bytes = s_tx_bytes;
    }
}

void bt_headset_profile_status(int *slc_conn, int *sync_conn)
{
    esp_hf_profile_status_t st = {0};
    esp_err_t err = esp_hf_ag_get_profile_status(&st);
    if (slc_conn) {
        *slc_conn = (err == ESP_OK) ? st.slc_conn_num : -1;
    }
    if (sync_conn) {
        *sync_conn = (err == ESP_OK) ? st.sync_conn_num : -1;
    }
}
