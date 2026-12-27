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

/*
 * Speaks replies with Google Cloud Text-to-Speech (muse_tts.h's provider),
 * over HTTPS with an API key kept in NVS. Without a key replies stay text.
 */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Reads the key and registers the provider. Once at startup, with NVS ready,
 * before the Muse session starts. */
void muse_tts_google_start(void);

/* The console's google_tts_key=KEY (stored; empty removes it) and
 * google_tts_say=TEXT (fetched and thrown away, to check the key and the
 * time it takes). True if the line was one of them. Never prints the key. */
bool muse_tts_google_console(const char *line);

#ifdef __cplusplus
}
#endif
