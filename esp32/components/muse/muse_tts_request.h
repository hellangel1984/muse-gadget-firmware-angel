/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "cJSON.h"
#include "muse_tts_speed.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Adds only {"voice_settings":{"speed":...}} to an ElevenLabs request
 * object. The caller keeps ownership of root; false leaves the request
 * unbuilt rather than sending an out-of-range or partial speed. */
static inline bool muse_tts_add_eleven_voice_settings(cJSON *root, uint16_t speed_x100)
{
    if (!root || !muse_tts_speed_valid_x100(speed_x100)) {
        return false;
    }
    cJSON *settings = cJSON_AddObjectToObject(root, "voice_settings");
    return settings && cJSON_AddNumberToObject(settings, "speed", speed_x100 / 100.0) != NULL;
}

#ifdef __cplusplus
}
#endif
