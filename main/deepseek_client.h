#pragma once

#include <stddef.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * One-shot chat completion against the DeepSeek API (OpenAI-compatible).
 *
 * @param prompt     UTF-8 user text
 * @param reply      output buffer for the assistant answer (UTF-8, NUL-terminated)
 * @param reply_len  size of `reply`
 * @return ESP_OK on a 200 response with a parsable answer; ESP_ERR_INVALID_RESPONSE
 *         on a non-200 or unparsable body (details are logged); other errors for
 *         transport/TLS/allocation failures.
 */
esp_err_t deepseek_chat(const char *prompt, char *reply, size_t reply_len);

/**
 * GET the models endpoint with the configured key. Proves DNS + TLS + auth
 * before spending tokens on a completion. Returns the HTTP status code, or -1
 * on transport failure.
 */
int deepseek_preflight(void);

#ifdef __cplusplus
}
#endif
