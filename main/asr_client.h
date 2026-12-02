#pragma once

#include <stdbool.h>
#include "esp_err.h"

/** Record one utterance, upload PCM while recording, and print the transcript.
 *  The caller supplies a nonblocking check for the user's stop key. */
esp_err_t asr_transcribe(const char *url, bool (*stop_requested)(void));
