#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Classic Bluetooth audio gateway (HFP AG) for a normal Bluetooth headset.
 *
 * The ESP32 plays the role of the phone: the headset is the hands-free unit.
 * Audio is carried over HCI (no PCM/I2S codec needed), so the headset mic
 * arrives as PCM in a callback and PCM can be pushed out for playback.
 *
 * Requires an ESP32 (classic BT). Not usable on ESP32-S3/C3/C6.
 */

/** Controller + Bluedroid + HFP AG. Safe to call once; idempotent on repeat. */
esp_err_t bt_headset_init(void);

/** Inquiry scan for `seconds` (blocking). Results land in the device list. */
esp_err_t bt_headset_scan(uint32_t seconds);

int bt_headset_device_count(void);
/** Fill in one scan result. Returns false if `index` is out of range. */
bool bt_headset_device_info(int index, char *name, size_t name_len,
                            char *bda, size_t bda_len, int8_t *rssi);

/** Pair with a scan result (ACL up + auth). On success the SLC connect is
 *  started automatically from the GAP callback. */
esp_err_t bt_headset_pair(int index);

/** Pair only, do not drive the SLC. Power-cycle the headset afterwards so it
 *  connects back on its own (the flow the official example uses). */
esp_err_t bt_headset_bond(int index);

/** Try the first bonded device from NVS. Returns ESP_ERR_NOT_FOUND if none. */
esp_err_t bt_headset_connect_bonded(void);

/** Open / close the (e)SCO voice link with the connected headset. */
esp_err_t bt_headset_audio_open(void);
esp_err_t bt_headset_audio_close(void);

/** One foreground mic consumer. Check the rate before opening HTTP, then
 *  begin at that same rate after connect. read() never blocks. Set finish
 *  to freeze capture and drain until n == 0. End releases the buffer. */
unsigned bt_headset_mic_rate(void);
esp_err_t bt_headset_mic_begin(unsigned rate);
esp_err_t bt_headset_mic_read(uint8_t *buf, size_t capacity, size_t *n, bool finish);
void bt_headset_mic_end(void);

/** Queue mono int16 PCM for playback. Returns samples accepted. */
size_t bt_headset_play_pcm(const int16_t *pcm, size_t samples);

/** Exclusive playback from the REPL task. Begin returns the SCO sample rate
 *  (0 if unavailable). Write waits for queue space. End drains on success,
 *  or discards pending samples on error. A disconnect invalidates the stream. */
unsigned bt_headset_stream_begin(void);
esp_err_t bt_headset_stream_write(const int16_t *pcm, size_t samples);
esp_err_t bt_headset_stream_end(bool drain);

/** Feed the headset microphone straight back to its speaker, so both
 *  directions can be checked by ear without any other audio source. */
void bt_headset_set_loopback(bool on);

/** Queue a short 440 Hz test tone. Requires an open audio link. */
void bt_headset_play_tone(uint32_t ms);

bool bt_headset_slc_connected(void);
bool bt_headset_audio_connected(void);
/** Peer address as "aa:bb:cc:dd:ee:ff", or "-" when not connected. */
const char *bt_headset_peer(void);

/** Bytes received from the headset mic / sent to it since boot. */
void bt_headset_get_stats(uint32_t *rx_bytes, uint32_t *tx_bytes);

/** Link counters straight from the stack (-1 if the query failed). */
void bt_headset_profile_status(int *slc_conn, int *sync_conn);

#ifdef __cplusplus
}
#endif
