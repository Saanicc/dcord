// SPDX-License-Identifier: AGPL-3.0-or-later
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <string>
#include <vector>
#define HAVE_FFMPEG
#define main btSessionUnusedMain
#include "bt_session.cpp"
#undef main

static AVCodecContext context{};
static int freed, opened;
extern "C" {
const AVCodec* avcodec_find_decoder(int) { static AVCodec codec{}; return &codec; }
AVCodecContext* avcodec_alloc_context3(const AVCodec*) { return &context; }
void avcodec_free_context(AVCodecContext** ctx) { ++freed; *ctx = nullptr; }
void* av_mallocz(size_t) { return nullptr; }
AVPacket* av_packet_alloc() { return nullptr; }
AVFrame* av_frame_alloc() { return nullptr; }
void av_packet_free(AVPacket**) {}
void av_frame_free(AVFrame**) {}
void av_channel_layout_default(AVChannelLayout*, int) {}
int avcodec_open2(AVCodecContext*, const AVCodec*, void*) { ++opened; return -1; }
int avcodec_send_packet(AVCodecContext*, const AVPacket*) { return -1; }
int avcodec_receive_frame(AVCodecContext*, AVFrame*) { return -1; }
}
int main()
{
    Fixture fixture;
    AacpMic mic(fixture.bt, [](const std::int16_t*, int) {});
    const std::uint8_t frame = 0;
    mic.decode(&frame, 1);
    assert(mic.m_ctx == nullptr && freed == 1 && opened == 0 && mic.errors() == 1);
    mic.decode(&frame, 1);
    assert(mic.m_ctx == nullptr && freed == 2 && opened == 0 && mic.errors() == 2);
    puts("PASS: first-frame AAC extradata OOM unwinds and retries safely");
}
