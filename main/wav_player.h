#pragma once

#include "esp_err.h"

/** Play a WAV response over the open HFP link. A null text selects GET.
 *  Otherwise send a JSON POST with the UTF-8 text. Blocks through playback. */
esp_err_t wav_player_play(const char *url, const char *text);
