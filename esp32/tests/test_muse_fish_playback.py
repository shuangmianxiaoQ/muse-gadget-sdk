# Copyright (c) Meta Platforms, Inc. and affiliates.
# SPDX-License-Identifier: Apache-2.0
"""Exercise Fish segmentation/backpressure with the real reply MP3 decoder."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / 'components/muse'


class FishPlayback(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        source = (MUSE / 'muse_chat_session.cpp').read_text()
        constants = source[source.index('#define MIC_RATE'):source.index('/* ---- Voice task')]
        types = source[source.index('enum phase_t'):source.index('/* 10 KB')]
        resample = source[source.index('static void resampler_init('):source.index('/* ---- Turn: dictation')]
        whole = source[source.index('static size_t whole_chars('):source.index('static void append_text(')]
        speech = source[source.index('/* ---- Turn: speech'):source.index('/* Ends the turn once the reply')]
        (out / 'esp_err.h').write_text('typedef int esp_err_t;\n')
        code = r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>
#include "muse_chat_priv.h"
#include "muse_fish_tts.h"
#include "minimp3.h"
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
''' + constants + types + r'''
static turn_t s_turn;
static std::atomic<uint32_t> s_gen{1};
static int16_t pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
static int16_t pcm16[MINIMP3_MAX_SAMPLES_PER_FRAME + 8];
static int16_t *s_pcm = pcm, *s_pcm16 = pcm16;
static std::vector<int16_t> output;
static size_t room = OUT_BYTES;
static int s_out;
static int64_t clock_us = 1000;
static int64_t now_us() { return clock_us; }
enum mark_t { M_TTS, M_MP3, M_AUDIO };
static void mark(mark_t) {}
static void show_reply_start(const msg_t &) {}
struct stream_t { int msg; };
static void close_stream(stream_t *) {}
static size_t xStreamBufferSpacesAvailable(int) { return room; }
static size_t xStreamBufferSend(int, const void *p, size_t n, int) {
    assert(n <= room && !(n % 2));
    const int16_t *samples = static_cast<const int16_t *>(p);
    output.insert(output.end(), samples, samples + n / 2);
    room -= n;
    return n;
}
static muse_fish_state_t state = MUSE_FISH_IDLE;
static bool configured = true, busy = false;
static std::vector<uint8_t> network;
static size_t network_pos;
static std::vector<std::string> requests;
extern "C" bool muse_fish_tts_configured() { return configured; }
extern "C" bool muse_fish_tts_start(const char *text, size_t len) {
    if (busy) return false;
    requests.emplace_back(text, len);
    network.clear(); network_pos = 0;
    state = MUSE_FISH_RUNNING;
    return true;
}
extern "C" void muse_fish_tts_cancel() { network.clear(); network_pos = 0; state = MUSE_FISH_IDLE; }
extern "C" muse_fish_state_t muse_fish_tts_state() { return state; }
extern "C" size_t muse_fish_tts_read(uint8_t *dst, size_t cap) {
    size_t n = std::min({cap, network.size() - network_pos, size_t(733)});
    if (n) memcpy(dst, network.data() + network_pos, n);
    network_pos += n;
    return n;
}
''' + resample + whole + speech + r'''
static std::vector<uint8_t> fixture;
static void begin_reply(const std::string &text) {
    static uint8_t compressed[MP3_BUF];
    static char texts[MAX_MSGS * TEXT_MAX];
    s_turn = turn_t{};
    s_turn.gen = 1; s_turn.tts_msg = -1;
    s_turn.mp3 = compressed; s_turn.texts = texts;
    assert(text.size() < TEXT_MAX);
    memcpy(texts, text.c_str(), text.size() + 1);
    s_turn.nmsgs = 1;
    s_turn.msgs[0].len = text.size();
    s_turn.msgs[0].tts = TTS_QUEUED;
    output.clear(); requests.clear(); room = OUT_BYTES;
    configured = true; busy = false; state = MUSE_FISH_IDLE;
}
static void deliver() { network = fixture; network_pos = 0; state = MUSE_FISH_DONE; }
static void tick() { poll_fish(); decode(); room = OUT_BYTES; clock_us += 2000; }
static void drain() {
    for (int i = 0; i < 20000 && s_turn.tts_msg >= 0; ++i) tick();
    assert(s_turn.tts_msg == -1);
}
static void real_decode() {
    begin_reply("你好，Muse。中文语音播放测试！");
    start_tts();
    assert(!s_turn.silent && requests.size() == 1);
    deliver();
    // Full PCM queue must leave every compressed byte intact.
    room = 0; poll_fish(); size_t kept = s_turn.mp3_len; decode();
    assert(s_turn.mp3_len == kept && output.empty());
    room = OUT_BYTES;
    drain();
    assert(!s_turn.fish_failed && !output.empty());
    assert(std::any_of(output.begin(), output.end(), [](int16_t s) { return s != 0; }));
    // A complete-file decode through the same production resampler is the oracle:
    // network framing/backpressure must not lose a single decoded sample.
    mp3dec_t decoder; mp3dec_init(&decoder);
    resampler_t down{};
    std::vector<int16_t> expected;
    size_t off = 0; int hz = 0;
    while (off < fixture.size()) {
        mp3dec_frame_info_t info{};
        int samples = mp3dec_decode_frame(&decoder, fixture.data() + off,
                                          fixture.size() - off, pcm, &info);
        if (!info.frame_bytes) break;
        off += info.frame_bytes;
        if (!samples) continue;
        if (info.channels == 2) for (int k = 0; k < samples; k++)
            pcm[k] = (pcm[2*k] + pcm[2*k+1]) / 2;
        if (hz != info.hz) { hz = info.hz; resampler_init(&down, hz, MIC_RATE); }
        size_t n = resample(&down, pcm, samples, pcm16);
        expected.insert(expected.end(), pcm16, pcm16 + n);
    }
    assert(output == expected);
    assert(s_turn.msgs[0].pcm_frames == expected.size());
    printf("decoded_frames=%zu\n", expected.size());
}
static void segmentation() {
    std::string text;
    for (int i = 0; i < 470; ++i) text += "中文。";
    begin_reply(text); start_tts();
    for (int i = 0; i < 100 && !s_turn.mp3_ended; ++i) {
        state = MUSE_FISH_DONE;
        poll_fish();
    }
    assert(s_turn.mp3_ended && requests.size() > 1);
    std::string joined;
    for (const auto &part : requests) {
        assert(!part.empty() && part.size() <= 600);
        assert((static_cast<unsigned char>(part[0]) & 0xc0) != 0x80);
        assert(whole_chars(part.data(), part.size()) == part.size());
        joined += part;
    }
    assert(joined == text);
    // Four-byte characters on the hard boundary, without punctuation.
    text.clear(); for (int i = 0; i < 200; ++i) text += "你好🙂";
    size_t at = 0;
    while (at < text.size()) {
        size_t n = fish_part(text.c_str() + at);
        assert(n && n <= 600 && whole_chars(text.c_str() + at, n) == n);
        at += n;
    }
}
static void failures() {
    begin_reply("回复文字仍然保留。");
    busy = true; start_tts();
    assert(s_turn.tts_msg == -1 && requests.empty());
    busy = false; start_tts();
    state = MUSE_FISH_FAILED;
    poll_fish();
    assert(s_turn.fish_failed && s_turn.silent && s_turn.mp3_len == 0);
    assert(!strcmp(s_turn.texts, "回复文字仍然保留。"));
    drain();
    assert(std::all_of(output.begin(), output.end(), [](int16_t v) { return v == 0; }));
    begin_reply("不能将错误正文当成语音。"); start_tts();
    network.assign(600, 'x'); network_pos = 0; state = MUSE_FISH_DONE;
    drain();
    assert(s_turn.fish_failed);
    begin_reply("尚未配置。"); configured = false; start_tts();
    assert(s_turn.silent && s_turn.fish_failed && requests.empty());
}
static void cancellation() {
    begin_reply("旧回复。"); start_tts(); deliver();
    s_gen = 2; drain();
    assert(output.empty()); // decoder's generation gate discards late PCM
    s_gen = 1;
    begin_reply("新回复。"); start_tts(); deliver(); drain();
    assert(!output.empty() && requests.size() == 1 && requests[0] == "新回复。");
}
int main(int argc, char **argv) {
    assert(argc == 3);
    std::ifstream input(argv[2], std::ios::binary);
    fixture.assign(std::istreambuf_iterator<char>(input), {});
    assert(!fixture.empty());
    switch (atoi(argv[1])) {
        case 1: real_decode(); break;
        case 2: segmentation(); break;
        case 3: failures(); break;
        case 4: cancellation(); break;
        default: return 2;
    }
}
'''
        (out / 'playback.cpp').write_text(code)
        flags = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                 '-DCONFIG_MUSE_FISH_TTS=1', '-I', str(out), '-I', str(MUSE),
                 '-I', str(ROOT / 'components/minimp3/include')]
        commands = [
            [*shlex.split(os.environ.get('CC', 'cc')), '-std=c11', *flags,
             '-c', str(ROOT / 'components/minimp3/src/minimp3.c'), '-o', str(out / 'mp3.o')],
            [*shlex.split(os.environ.get('CXX', 'c++')), '-std=c++17', *flags,
             str(out / 'playback.cpp'), str(out / 'mp3.o'), '-o', str(out / 'playback')],
        ]
        for command in commands:
            result = subprocess.run(command, capture_output=True, text=True)
            if result.returncode:
                raise AssertionError(result.stdout + result.stderr)
        cls.binary = out / 'playback'

    def run_case(self, case):
        result = subprocess.run([str(self.binary), str(case), str(MUSE / 'test_reply.mp3')],
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_streamed_audio_matches_full_decode(self):
        self.run_case(1)

    def test_chinese_segments_are_complete_and_lossless(self):
        self.run_case(2)

    def test_failure_keeps_text_and_is_not_speech_success(self):
        self.run_case(3)

    def test_cancelled_generation_cannot_play_old_audio(self):
        self.run_case(4)
