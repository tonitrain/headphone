#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Minimal, read-only JSON helpers. Just enough for the DeepSeek response
 * shape: {"choices":[{"message":{"content":"..."}}],"usage":{...}}
 *
 * Not a general-purpose parser: no escaped keys, no duplicate-key handling.
 */

/** Find "key" among the direct members of the object at `obj` ('{').
 *  Returns a pointer to the first byte of that member's value, or NULL. */
const char *json_find_key(const char *obj, const char *key);

/** Decode the JSON string starting at `p` (must point at the opening quote)
 *  into a NUL-terminated UTF-8 buffer. Handles \\", \\\\, \\n, \\t, \\uXXXX and
 *  surrogate pairs. Returns false if `p` is not a string. Output is truncated
 *  if it does not fit; `written` (optional) receives the decoded byte count. */
bool json_decode_string(const char *p, char *out, size_t out_len, size_t *written);

/** Parse an integer value at `p`. Returns false if it is not a number. */
bool json_get_int(const char *p, long *out);

#ifdef __cplusplus
}
#endif
