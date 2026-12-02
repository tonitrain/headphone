idf_component_register(
    SRCS "main.c" "wifi_sta.c" "deepseek_client.c" "json_util.c" "bt_headset.c" "wav_player.c" "asr_client.c"
    INCLUDE_DIRS "."
    REQUIRES esp_http_client mbedtls esp_wifi esp_netif esp_event nvs_flash spi_flash esp_timer esp_driver_uart bt esp_ringbuf esp_coex
)
