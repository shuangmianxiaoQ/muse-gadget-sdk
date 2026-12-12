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
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MUSE_FISH_IDLE,
    MUSE_FISH_RUNNING,
    MUSE_FISH_DONE,
    MUSE_FISH_FAILED,
} muse_fish_state_t;

/* CONFIG_MUSE_FISH_TTS only. Call once on an internal stack, before starting
 * the session task. The runtime key is loaded from NVS into internal RAM.
 * Allocates a persistent 16 KiB PSRAM worker stack and 32 KiB PSRAM byte
 * stream; neither falls back to internal RAM. No network work until start().
 * NVS must already be initialized. Resource failure leaves configured false. */
void muse_fish_tts_init(void);

/* Cached, nonblocking: both a runtime NVS key and initialized transport exist. */
bool muse_fish_tts_configured(void);

/* Only the session task calls start/read; they must not overlap each other.
 * Copies exactly len bytes of nonempty, NUL-free UTF-8 text into PSRAM.
 * False means unconfigured, invalid input, or the previous producer still
 * owns its request (including cancellation cleanup). True accepts one job;
 * an allocation failure is an accepted, immediately FAILED empty job.
 * An accepted start discards the previous job's residual stream, but only
 * after that producer has stopped. Drain a completed job before starting
 * the next segment. There is no automatic retry, cache or whole-audio copy. */
bool muse_fish_tts_start(const char *text, size_t len);

/* Nonblocking, single session-task consumer. A short read, including zero,
 * while RUNNING is not EOF. After DONE/FAILED, drain until read returns zero
 * before finalizing. Cancellation makes unread old bytes inaccessible. */
size_t muse_fish_tts_read(uint8_t *dst, size_t cap);

/* DONE means complete HTTP 200, audio/mpeg and a nonempty MP3-looking body.
 * Terminal states are published only after producer writes and cleanup end;
 * residual stream data can still remain. A cancelled worker ends FAILED. */
muse_fish_state_t muse_fish_tts_state(void);

/* Nonblocking, callable from another task. Invalidates the current job but
 * never resets a live producer's stream. start refuses until cleanup finishes.
 * Network waits are bounded; cancellation does not forcibly delete the task. */
void muse_fish_tts_cancel(void);

/* Call on the console's INTERNAL-RAM stack, never the PSRAM session/worker.
 * Accepts 4..128 printable, nonspace ASCII bytes starting with sk-; empty
 * clears only fish_tts/key. Synchronously validates and commits that namespace
 * without touching other settings. A successful change cancels an old job.
 * No key value, prefix, request/response body or headers are logged. */
esp_err_t muse_fish_tts_set_key(const char *key);

#ifdef __cplusplus
}
#endif
