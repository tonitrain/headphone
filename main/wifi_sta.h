#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Initialize Wi-Fi station (netif, event loop, driver) and start it. */
esp_err_t wifi_sta_init(void);

/** Block until an IP is obtained or timeout_ms expires. */
esp_err_t wifi_sta_connect(uint32_t timeout_ms);

/** True when currently associated with an AP and holding an IP. */
bool wifi_sta_is_connected(void);

#ifdef __cplusplus
}
#endif
