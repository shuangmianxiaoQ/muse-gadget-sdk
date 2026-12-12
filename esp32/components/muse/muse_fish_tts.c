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

#include "muse_fish_tts.h"

#include <inttypes.h>
#include <limits.h>
#include <stdatomic.h>
#include <string.h>
#include <strings.h>

#include "cJSON.h"
#include "esp_attr.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "network_proxy_tls.h"
#include "nvs.h"

#define FISH_URL "https://api.fish.audio/v1/tts"
#define FISH_MODEL "s2.1-pro-free"
#define FISH_VOICE "fe50cdf3040449298470d58ff0991e1d"
#define FISH_NS "fish_tts"
#define FISH_KEY "key"
#define KEY_MAX 128
#define AUTH_PREFIX "Bearer "
#define AUTH_PREFIX_LEN (sizeof(AUTH_PREFIX) - 1)
#define STREAM_BYTES (32 * 1024)
#define WORKER_STACK (16 * 1024)
#define IO_TIMEOUT_MS 3000
#define PROXY_TIMEOUT_MS 12000
#define REQUEST_US (90LL * 1000 * 1000)
#define POLL_MS 10
#define PSRAM_CAPS (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)

static const char *TAG = "muse_fish_tts";
static portMUX_TYPE s_control = portMUX_INITIALIZER_UNLOCKED;
static atomic_bool s_initialized;
static atomic_bool s_available;
static atomic_bool s_has_key;
static atomic_bool s_cancelled;
static atomic_int s_state = MUSE_FISH_IDLE;
/* The startup and console tasks access NVS on internal stacks. The HTTPS
 * worker only takes a copy of the key under this lock. */
static _Atomic(SemaphoreHandle_t) s_key_lock;
static DRAM_ATTR char s_key[KEY_MAX + 1];
static StreamBufferHandle_t s_stream;
static TaskHandle_t s_worker;
/* Only these handoff fields and s_busy need the short control critical section.
 * Never allocate, access NVS, copy PSRAM or operate on the stream inside it. */
static bool s_busy;
static char *s_text;
static size_t s_text_len;
static int64_t s_deadline;

typedef struct {
    int64_t deadline;
    uint64_t bytes;
    int status;
    esp_err_t error;
    bool type_seen;
    bool audio_type;
    bool headers_ok;
    bool prefix_sent;
    bool finished;
    bool closed;
    uint8_t prefix[3];
    size_t prefix_len;
} request_t;

static void wipe(void *p, size_t len)
{
    volatile uint8_t *out = p;
    while (len--) {
        *out++ = 0;
    }
}

static bool valid_key(const char *key, size_t len)
{
    if (len < 4 || len > KEY_MAX || memcmp(key, "sk-", 3) != 0) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        if ((unsigned char)key[i] < 0x21 || (unsigned char)key[i] > 0x7e) {
            return false;
        }
    }
    return true;
}

static esp_err_t stop_reason(const request_t *r)
{
    if (atomic_load(&s_cancelled)) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_timer_get_time() >= r->deadline ? ESP_ERR_TIMEOUT : ESP_OK;
}

static TickType_t poll_ticks(void)
{
    TickType_t ticks = pdMS_TO_TICKS(POLL_MS);
    return ticks ? ticks : 1;
}

static bool stream_write(request_t *r, const uint8_t *data, size_t len)
{
    while (len) {
        r->error = stop_reason(r);
        if (r->error != ESP_OK) {
            return false;
        }
        size_t n = xStreamBufferSend(s_stream, data, len, poll_ticks());
        data += n;
        len -= n;
    }
    return true;
}

static bool audio_mpeg(const char *value)
{
    while (*value == ' ' || *value == '\t') {
        ++value;
    }
    if (strncasecmp(value, "audio/mpeg", 10) != 0) {
        return false;
    }
    value += 10;
    while (*value == ' ' || *value == '\t') {
        ++value;
    }
    return !*value || *value == ';';
}

static bool mp3_prefix(const uint8_t *p)
{
    /* ID3v2 or a non-reserved MPEG audio frame header. In particular, never
     * pass an HTTP error JSON body to the decoder, even if it is mislabelled. */
    return memcmp(p, "ID3", 3) == 0 ||
           (p[0] == 0xff && (p[1] & 0xe0) == 0xe0 &&
            (p[1] & 0x18) != 0x08 && (p[1] & 0x06) != 0 &&
            (p[2] & 0xf0) != 0 && (p[2] & 0xf0) != 0xf0 &&
            (p[2] & 0x0c) != 0x0c);
}

static void abort_http(request_t *r, esp_http_client_handle_t client, esp_err_t err)
{
    if (r->error == ESP_OK) {
        r->error = err;
    }
    if (!r->closed) {
        r->closed = true;
        /* IDF ignores most event-handler return values. Close the transport
         * here, not cancel_request(), which reconnects the client in IDF 6. */
        esp_http_client_close(client);
    }
}

static esp_err_t on_http(esp_http_client_event_t *evt)
{
    request_t *r = evt->user_data;
    /* close/cleanup dispatch DISCONNECTED synchronously; never recurse. */
    if (evt->event_id == HTTP_EVENT_DISCONNECTED) {
        return ESP_OK;
    }
    if (r->error != ESP_OK) {
        return r->error;
    }
    esp_err_t stop = stop_reason(r);
    if (stop != ESP_OK) {
        abort_http(r, evt->client, stop);
        return stop;
    }

    switch (evt->event_id) {
    case HTTP_EVENT_ON_STATUS_CODE:
        r->status = esp_http_client_get_status_code(evt->client);
        break;
    case HTTP_EVENT_ON_HEADER:
        if (evt->header_key && evt->header_value && strcasecmp(evt->header_key, "Content-Type") == 0) {
            bool valid = audio_mpeg(evt->header_value);
            r->audio_type = valid && (!r->type_seen || r->audio_type);
            r->type_seen = true;
        }
        break;
    case HTTP_EVENT_ON_HEADERS_COMPLETE:
        r->status = esp_http_client_get_status_code(evt->client);
        r->headers_ok = r->status == 200 && r->type_seen && r->audio_type;
        if (!r->headers_ok) {
            abort_http(r, evt->client, ESP_ERR_INVALID_RESPONSE);
        }
        break;
    case HTTP_EVENT_ON_DATA: {
        if (!r->headers_ok || evt->data_len < 0) {
            abort_http(r, evt->client, ESP_ERR_INVALID_RESPONSE);
            break;
        }
        const uint8_t *data = evt->data;
        size_t len = (size_t)evt->data_len;
        r->bytes += len;
        while (r->prefix_len < sizeof(r->prefix) && len) {
            r->prefix[r->prefix_len++] = *data++;
            --len;
        }
        if (!r->prefix_sent && r->prefix_len == sizeof(r->prefix)) {
            if (!mp3_prefix(r->prefix)) {
                abort_http(r, evt->client, ESP_ERR_INVALID_RESPONSE);
                break;
            }
            if (!stream_write(r, r->prefix, sizeof(r->prefix))) {
                abort_http(r, evt->client, r->error);
                break;
            }
            r->prefix_sent = true;
        }
        if (len && !stream_write(r, data, len)) {
            abort_http(r, evt->client, r->error);
        }
        break;
    }
    case HTTP_EVENT_ON_FINISH:
        r->finished = true;
        break;
    default:
        break;
    }
    return r->error;
}

static esp_err_t copy_authorization(request_t *r, char *auth)
{
    SemaphoreHandle_t key_lock = atomic_load(&s_key_lock);
    while (xSemaphoreTake(key_lock, poll_ticks()) != pdTRUE) {
        esp_err_t err = stop_reason(r);
        if (err != ESP_OK) {
            return err;
        }
    }
    esp_err_t err = stop_reason(r);
    if (err == ESP_OK) {
        if (s_key[0]) {
            memcpy(auth, AUTH_PREFIX, AUTH_PREFIX_LEN);
            memcpy(auth + AUTH_PREFIX_LEN, s_key, sizeof(s_key));
        } else {
            err = ESP_ERR_NVS_NOT_FOUND;
        }
    }
    xSemaphoreGive(key_lock);
    return err;
}

static esp_err_t make_body(const char *text, size_t len, char **out, size_t *capacity, size_t *used)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return ESP_ERR_NO_MEM;
    }
    /* The handoff text already lives in PSRAM; don't duplicate it through
     * cJSON's process-global allocator (which can fall back to internal RAM). */
    cJSON *input = cJSON_CreateStringReference(text);
    if (!input || !cJSON_AddItemToObjectCS(root, "text", input)) {
        cJSON_Delete(input);
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }
    bool ok = cJSON_AddStringToObject(root, "reference_id", FISH_VOICE) &&
              cJSON_AddStringToObject(root, "format", "mp3") &&
              cJSON_AddNumberToObject(root, "sample_rate", 32000) &&
              cJSON_AddNumberToObject(root, "mp3_bitrate", 64);
    if (!ok) {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }
    /* Six bytes per input byte covers JSON control-character escaping. */
    *capacity = len * 6 + 256;
    *out = heap_caps_malloc(*capacity, PSRAM_CAPS);
    esp_err_t err = ESP_ERR_NO_MEM;
    if (*out) {
        err = cJSON_PrintPreallocated(root, *out, (int)*capacity, false) ? ESP_OK : ESP_FAIL;
        if (err == ESP_OK) {
            *used = strlen(*out);
        }
    }
    cJSON_Delete(root);
    return err;
}

static void limit_http_logging(void)
{
    /* IDF's DEBUG header dump includes Authorization. Preserve unrelated
     * INFO/WARN/ERROR diagnostics, and never raise an already quieter tag. */
    if (esp_log_level_get("HTTP_CLIENT") > ESP_LOG_INFO) {
        esp_log_level_set("HTTP_CLIENT", ESP_LOG_INFO);
    }
}

static bool run_request(char *text, size_t len, int64_t deadline)
{
    request_t r = { .deadline = deadline };
    /* This function runs only on the PSRAM worker stack. */
    char auth[AUTH_PREFIX_LEN + KEY_MAX + 1] = {0};
    char *body = NULL;
    size_t body_cap = 0, body_len = 0;
    esp_http_client_handle_t client = NULL;
    esp_transport_handle_t transport = NULL;
    esp_err_t err = copy_authorization(&r, auth);
    if (err == ESP_OK) {
        err = make_body(text, len, &body, &body_cap, &body_len);
    }
    wipe(text, len);
    heap_caps_free(text);
    if (err != ESP_OK) {
        goto cleanup;
    }
    err = stop_reason(&r);
    if (err != ESP_OK) {
        goto cleanup;
    }

    limit_http_logging();
    network_proxy_config_t proxy;
    network_proxy_get_active(&proxy);
    bool use_proxy = proxy.type != NETWORK_PROXY_OFF;
    network_proxy_wipe(&proxy, sizeof(proxy));
    esp_http_client_config_t cfg = {
        .url = FISH_URL,
        .method = HTTP_METHOD_POST,
        .timeout_ms = use_proxy ? PROXY_TIMEOUT_MS : IO_TIMEOUT_MS,
        .buffer_size = 1024,
        .buffer_size_tx = 512,
        .event_handler = on_http,
        .user_data = &r,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .skip_cert_common_name_check = false,
        .disable_auto_redirect = true,
        .max_authorization_retries = -1,
        .is_async = !use_proxy,
    };
    if (use_proxy) {
#if CONFIG_ESP_HTTP_CLIENT_ENABLE_CUSTOM_TRANSPORT
        transport = network_proxy_http_transport(true);
        if (!transport) {
            err = ESP_ERR_NO_MEM;
            goto cleanup;
        }
        cfg.transport = transport;
#else
        err = ESP_ERR_NOT_SUPPORTED;
        goto cleanup;
#endif
    }
    ESP_LOGI(TAG, "HTTPS via %s", use_proxy ? "Wi-Fi proxy" : "direct connection");
    client = esp_http_client_init(&cfg);
    if (!client) {
        err = ESP_ERR_NO_MEM;
        goto cleanup;
    }
    err = esp_http_client_set_header(client, "Authorization", auth);
    if (err == ESP_OK) {
        err = esp_http_client_set_header(client, "model", FISH_MODEL);
    }
    if (err == ESP_OK) {
        err = esp_http_client_set_header(client, "Content-Type", "application/json");
    }
    if (err == ESP_OK) {
        err = esp_http_client_set_header(client, "Accept", "audio/mpeg");
    }
    if (err == ESP_OK) {
        err = esp_http_client_set_post_field(client, body, (int)body_len);
    }
    if (err != ESP_OK) {
        goto cleanup;
    }
    do {
        err = stop_reason(&r);
        if (err != ESP_OK) {
            break;
        }
        /* EAGAIN continues this same request; it is not an HTTP retry. No
         * redirect, authorization retry or new request is ever attempted. */
        err = esp_http_client_perform(client);
        if (r.error != ESP_OK) {
            err = r.error;
            break;
        }
        if (err == ESP_ERR_HTTP_EAGAIN) {
            vTaskDelay(poll_ticks());
        }
    } while (err == ESP_ERR_HTTP_EAGAIN);
    if (err == ESP_OK) {
        err = stop_reason(&r);
    }
    if (err == ESP_OK && (!r.finished || !r.headers_ok || !r.prefix_sent || !r.bytes ||
                         !esp_http_client_is_complete_data_received(client))) {
        err = ESP_ERR_HTTP_INCOMPLETE_DATA;
    }

cleanup:
    if (client) {
        /* Wipe the SDK's accessible header copy too. Its opaque serialized TX
         * scratch is not exposed by the public API; IDF frees that itself. */
        char *stored = NULL;
        if (esp_http_client_get_header(client, "Authorization", &stored) == ESP_OK && stored) {
            wipe(stored, strlen(stored));
        }
        esp_http_client_cleanup(client);
    }
    if (transport) {
        esp_transport_destroy(transport);
    }
    wipe(auth, sizeof(auth));
    if (body) {
        wipe(body, body_cap);
        heap_caps_free(body);
    }
    ESP_LOGI(TAG, "HTTP %d bytes %" PRIu64 " error %d", r.status, r.bytes, (int)err);
    return err == ESP_OK;
}

static void worker(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        portENTER_CRITICAL(&s_control);
        char *text = s_text;
        size_t len = s_text_len;
        int64_t deadline = s_deadline;
        s_text = NULL;
        portEXIT_CRITICAL(&s_control);
        bool ok = run_request(text, len, deadline);
        /* This is the last operation on the old job. A newly accepted start
         * may reset the stream only after this publication releases s_busy. */
        portENTER_CRITICAL(&s_control);
        atomic_store(&s_state, ok && !atomic_load(&s_cancelled) ? MUSE_FISH_DONE : MUSE_FISH_FAILED);
        s_busy = false;
        portEXIT_CRITICAL(&s_control);
    }
}

void muse_fish_tts_init(void)
{
    if (atomic_exchange(&s_initialized, true)) {
        return;
    }
    uint8_t stack_marker;
    if (!esp_ptr_internal(&stack_marker)) {
        ESP_LOGE(TAG, "Fish TTS initialization needs an internal stack");
        atomic_store(&s_state, MUSE_FISH_FAILED);
        return;
    }
    SemaphoreHandle_t key_lock = xSemaphoreCreateMutex();
    if (!key_lock) {
        goto unavailable;
    }
    s_stream = xStreamBufferCreateWithCaps(STREAM_BYTES, 1, PSRAM_CAPS);
    if (!s_stream || xTaskCreatePinnedToCoreWithCaps(worker, "muse_fish_tts", WORKER_STACK, NULL, 4,
                                                     &s_worker, 0, PSRAM_CAPS) != pdPASS) {
        goto unavailable;
    }
    /* A flash read can disable the cache, even for an NVS size query. Load
     * the key here on the internal stack before enabling the PSRAM worker. */
    nvs_handle_t handle;
    if (nvs_open(FISH_NS, NVS_READONLY, &handle) == ESP_OK) {
        size_t size = sizeof(s_key);
        esp_err_t err = nvs_get_str(handle, FISH_KEY, s_key, &size);
        nvs_close(handle);
        if (err != ESP_OK || size < 1 || size > sizeof(s_key) || !valid_key(s_key, size - 1)) {
            wipe(s_key, sizeof(s_key));
        }
    }
    atomic_store(&s_has_key, s_key[0] != '\0');
    atomic_store(&s_key_lock, key_lock);
    atomic_store(&s_available, true);
    return;

unavailable:
    if (s_stream) {
        vStreamBufferDeleteWithCaps(s_stream);
        s_stream = NULL;
    }
    if (key_lock) {
        vSemaphoreDelete(key_lock);
    }
    atomic_store(&s_state, MUSE_FISH_FAILED);
    ESP_LOGE(TAG, "error %d", ESP_ERR_NO_MEM);
}

bool muse_fish_tts_configured(void)
{
    return atomic_load(&s_available) && atomic_load(&s_has_key);
}

bool muse_fish_tts_start(const char *text, size_t len)
{
    if (!text || !len || len > ((size_t)INT_MAX - 256) / 6 || memchr(text, 0, len)) {
        return false;
    }
    portENTER_CRITICAL(&s_control);
    if (s_busy || !muse_fish_tts_configured()) {
        portEXIT_CRITICAL(&s_control);
        return false;
    }
    s_busy = true;
    atomic_store(&s_cancelled, false);
    atomic_store(&s_state, MUSE_FISH_RUNNING);
    portEXIT_CRITICAL(&s_control);

    /* The previous producer is stopped, and this is the sole session-task
     * consumer. cancel and the NVS setter never touch/reset the byte stream. */
    esp_err_t err = ESP_OK;
    if (xStreamBufferReset(s_stream) != pdPASS) {
        err = ESP_ERR_INVALID_STATE;
    }
    char *copy = err == ESP_OK ? heap_caps_malloc(len + 1, PSRAM_CAPS) : NULL;
    if (err == ESP_OK && !copy) {
        err = ESP_ERR_NO_MEM;
    }
    if (err != ESP_OK) {
        /* Accepted terminal failure: a bool false is reserved for busy or
         * unconfigured, so the session won't retry an allocation failure. */
        portENTER_CRITICAL(&s_control);
        if (err == ESP_ERR_INVALID_STATE) {
            atomic_store(&s_available, false);
            atomic_store(&s_cancelled, true);
        }
        atomic_store(&s_state, MUSE_FISH_FAILED);
        s_busy = false;
        portEXIT_CRITICAL(&s_control);
        ESP_LOGW(TAG, "error %d", (int)err);
        return true;
    }
    memcpy(copy, text, len);
    copy[len] = 0;
    portENTER_CRITICAL(&s_control);
    s_text = copy;
    s_text_len = len;
    s_deadline = esp_timer_get_time() + REQUEST_US;
    portEXIT_CRITICAL(&s_control);
    xTaskNotifyGive(s_worker);
    return true;
}

size_t muse_fish_tts_read(uint8_t *dst, size_t cap)
{
    if (!dst || !cap || !atomic_load(&s_available) || atomic_load(&s_cancelled)) {
        return 0;
    }
    size_t n = xStreamBufferReceive(s_stream, dst, cap, 0);
    return atomic_load(&s_cancelled) ? 0 : n;
}

muse_fish_state_t muse_fish_tts_state(void)
{
    return (muse_fish_state_t)atomic_load(&s_state);
}

void muse_fish_tts_cancel(void)
{
    portENTER_CRITICAL(&s_control);
    atomic_store(&s_cancelled, true);
    portEXIT_CRITICAL(&s_control);
}

esp_err_t muse_fish_tts_set_key(const char *key)
{
    uint8_t stack_marker;
    SemaphoreHandle_t key_lock = atomic_load(&s_key_lock);
    if (!esp_ptr_internal(&stack_marker) || !key_lock) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!key) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t len = strnlen(key, KEY_MAX + 1);
    if (len && !valid_key(key, len)) {
        return ESP_ERR_INVALID_ARG;
    }
    /* NVS writes can disable the cache: both the call stack and the supplied
     * value are internal, even if the caller's original pointer wasn't. */
    char value[KEY_MAX + 1] = {0};
    memcpy(value, key, len);
    xSemaphoreTake(key_lock, portMAX_DELAY);
    nvs_handle_t handle;
    esp_err_t err = nvs_open(FISH_NS, NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = len ? nvs_set_str(handle, FISH_KEY, value) : nvs_erase_key(handle, FISH_KEY);
        if (!len && err == ESP_ERR_NVS_NOT_FOUND) {
            err = ESP_OK;
        }
        if (err == ESP_OK) {
            err = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    if (err == ESP_OK) {
        wipe(s_key, sizeof(s_key));
        memcpy(s_key, value, len + 1);
        atomic_store(&s_has_key, len != 0);
        muse_fish_tts_cancel();
    }
    xSemaphoreGive(key_lock);
    wipe(value, sizeof(value));
    return err;
}
