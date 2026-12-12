# Copyright (c) Meta Platforms, Inc. and affiliates.
# SPDX-License-Identifier: Apache-2.0
"""No-device checks for private-file and old-firmware provisioning safety."""
import contextlib
import importlib.util
import io
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import types
import unittest
from unittest import mock

SCRIPT = Path(__file__).resolve().parents[1] / 'tools/muse/fish_key.py'
spec = importlib.util.spec_from_file_location('fish_key', SCRIPT)
fish_key = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fish_key)


class FishKey(unittest.TestCase):
    def test_private_file_validation(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'key'
            path.write_bytes(b'sk-local-test-only\n')
            os.chmod(path, 0o600)
            self.assertEqual(fish_key.read_key(path), b'sk-local-test-only')
            os.chmod(path, 0o644)
            with self.assertRaises(fish_key.ProvisionError):
                fish_key.read_key(path)
            os.chmod(path, 0o600)
            link = Path(directory) / 'link'
            link.symlink_to(path)
            with self.assertRaises(fish_key.ProvisionError):
                fish_key.read_key(link)
            path.write_bytes(b'sk-value\nInjected-header: bad')
            with self.assertRaises(fish_key.ProvisionError):
                fish_key.read_key(path)
            path.write_bytes(b'sk-')
            with self.assertRaises(fish_key.ProvisionError):
                fish_key.read_key(path)

    def run_serial(self, supported=True, accepted=True):
        sent = []
        class Serial:
            def __init__(self, *args, **kwargs):
                self.rx = bytearray()
                self._update_dtr_state()
                self._update_rts_state()
            def _update_dtr_state(self):
                raise AssertionError('DTR must not be changed')
            def _update_rts_state(self):
                raise AssertionError('RTS must not be changed')
            def __enter__(self):
                return self
            def __exit__(self, *args):
                pass
            def fileno(self):
                return 42
            def reset_input_buffer(self):
                self.rx.clear()
            def write(self, data):
                sent.append(data)
                if data == b'>fish_key?\n':
                    self.rx.extend(b'@fish_key error\n' if supported else b'unknown command\n')
                else:
                    self.rx.extend(b'private startup log not to print\n')
                    self.rx.extend(b'@fish_key ok\n' if accepted else b'@fish_key error\n')
                return len(data)
            def read(self, count):
                chunk = bytes(self.rx[:count])
                del self.rx[:count]
                return chunk
        serial = types.SimpleNamespace(Serial=Serial, SerialException=OSError)
        termios = types.SimpleNamespace(
            tcgetattr=lambda fd: [0, 0, 0, 0, 0, 0, []],
            tcsetattr=lambda *args: None, HUPCL=1, TCSANOW=0, error=OSError)
        # Enough polls for acknowledgements, deterministic immediate timeout
        # on unsupported firmware without sleeping or opening a serial port.
        clock = iter(i / 10 for i in range(10000))
        stdout, stderr = io.StringIO(), io.StringIO()
        error = None
        with mock.patch.dict('sys.modules', serial=serial, termios=termios), \
                mock.patch.object(fish_key.time, 'monotonic', side_effect=lambda: next(clock)), \
                contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
            try:
                fish_key.provision('/dev/not-a-real-device', b'sk-local-test-only')
            except fish_key.ProvisionError as caught:
                error = caught
        self.assertEqual(stdout.getvalue() + stderr.getvalue(), '')
        if error:
            self.assertNotIn('sk-local-test-only', str(error))
        return sent, error

    def test_legacy_firmware_never_receives_key(self):
        sent, error = self.run_serial(supported=False)
        self.assertIsNotNone(error)
        self.assertEqual(sent, [b'>fish_key?\n'])

    def test_key_sent_once_after_safe_probe(self):
        sent, error = self.run_serial()
        self.assertIsNone(error)
        self.assertEqual(sent, [b'>fish_key?\n', b'>fish_key=sk-local-test-only\n'])

    def test_rejection_is_not_retried_or_logged(self):
        sent, error = self.run_serial(accepted=False)
        self.assertIsNotNone(error)
        self.assertEqual(len(sent), 2)

    def test_firmware_reads_flash_only_on_internal_stack(self):
        source = (SCRIPT.parents[2] / 'components/muse/muse_fish_tts.c').read_text()

        def section(start, end):
            first = source.index(start)
            return source[first:source.index(end, first)]

        # Keep NVS strict: even opening a handle on the worker's PSRAM stack
        # fails the test. Compile the actual key paths with a fake scheduler.
        harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>
#include <string.h>

#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
#define DRAM_ATTR
#define ESP_LOGE(...) ((void)0)
#define pdPASS 1
#define pdTRUE 1
#define portMAX_DELAY 0
#define ESP_OK 0
#define ESP_ERR_NO_MEM 1
#define ESP_ERR_INVALID_STATE 2
#define ESP_ERR_INVALID_ARG 3
#define ESP_ERR_NVS_NOT_FOUND 4
#define NVS_READONLY 0
#define NVS_READWRITE 1
#define MUSE_FISH_FAILED 3

typedef int esp_err_t, nvs_handle_t, SemaphoreHandle_t;
typedef struct { int unused; } request_t;
static bool internal_stack = true, fail_write;
static int nvs_reads, s_worker;
static void *s_stream;
static atomic_bool s_initialized, s_available, s_has_key, s_cancelled;
static atomic_int s_state;
static char saved[129] = "sk-boot-test";

static bool esp_ptr_internal(const void *address) { return internal_stack; }
static int xSemaphoreCreateMutex(void) { return 1; }
static int xSemaphoreTake(int lock, int timeout) { assert(lock); return pdTRUE; }
static void xSemaphoreGive(int lock) { assert(lock); }
static void vSemaphoreDelete(int lock) {}
static void vStreamBufferDeleteWithCaps(void *stream) {}
static void *xStreamBufferCreateWithCaps(int bytes, int trigger, int caps) { return &s_worker; }
static void worker(void *arg) {}
static int xTaskCreatePinnedToCoreWithCaps(void (*entry)(void *), const char *name,
                                         int stack, void *arg, int priority, int *task,
                                         int core, int caps) { return pdPASS; }
static int poll_ticks(void) { return 1; }
static esp_err_t stop_reason(request_t *r) { return s_cancelled ? ESP_ERR_INVALID_STATE : ESP_OK; }
static void muse_fish_tts_cancel(void) { s_cancelled = true; }

static esp_err_t nvs_open(const char *ns, int mode, nvs_handle_t *handle) {
    assert(internal_stack);
    *handle = 1;
    return ESP_OK;
}
static esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *size) {
    assert(internal_stack && *size >= strlen(saved) + 1);
    ++nvs_reads;
    *size = strlen(saved) + 1;
    memcpy(out, saved, *size);
    return ESP_OK;
}
static esp_err_t nvs_set_str(nvs_handle_t h, const char *key, const char *value) {
    if (fail_write) return ESP_ERR_NO_MEM;
    strcpy(saved, value);
    return ESP_OK;
}
static esp_err_t nvs_erase_key(nvs_handle_t h, const char *key) { saved[0] = 0; return ESP_OK; }
static esp_err_t nvs_commit(nvs_handle_t h) { return ESP_OK; }
static void nvs_close(nvs_handle_t h) {}
''' + section('#define FISH_NS', 'static const char *TAG') + section(
            'static _Atomic(SemaphoreHandle_t)', 'static StreamBufferHandle_t'
        ) + section('static void wipe(', 'static esp_err_t stop_reason(') + section(
            'static esp_err_t copy_authorization(', 'static esp_err_t make_body('
        ) + section('void muse_fish_tts_init(', 'bool muse_fish_tts_start(') + source[
            source.index('esp_err_t muse_fish_tts_set_key('):
        ] + r'''

static void check_worker(const char *expected) {
    char auth[AUTH_PREFIX_LEN + KEY_MAX + 1] = {0};
    request_t request = {0};
    s_cancelled = false;
    internal_stack = false;
    assert(copy_authorization(&request, auth) == ESP_OK);
    assert(strcmp(auth, expected) == 0);
    internal_stack = true;
    assert(nvs_reads == 1);
}

int main(void) {
    muse_fish_tts_init();
    assert(muse_fish_tts_configured());
    check_worker("Bearer sk-boot-test");
    assert(muse_fish_tts_set_key("sk-new-test") == ESP_OK && s_cancelled);
    check_worker("Bearer sk-new-test");
    fail_write = true;
    assert(muse_fish_tts_set_key("sk-rejected-test") == ESP_ERR_NO_MEM && !s_cancelled);
    check_worker("Bearer sk-new-test");
    assert(muse_fish_tts_set_key("") == ESP_OK && s_cancelled);
    assert(!muse_fish_tts_configured());
    for (size_t i = 0; i < sizeof(s_key); ++i) assert(s_key[i] == 0);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as directory:
            out = Path(directory) / 'fish-key-check'
            subprocess.run(shlex.split(os.environ.get('CC', 'cc')) +
                           ['-std=gnu11', '-x', 'c', '-o', str(out), '-'],
                           input=harness, text=True, check=True)
            subprocess.run([str(out)], check=True)
